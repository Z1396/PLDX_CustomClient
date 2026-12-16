// client.cpp：RM2027 SDK 客户端实现（pimpl）。
//
// 异步模型与仓库主程序一致：Boost.Asio 协程 + async_mqtt，一轮「握手→连接→订阅→收包」，
// 失败后按 100ms→5s 指数退避重连并重新订阅。所有回调均在 IO 线程执行。
//
// 所有权：Impl 独占 MQTT 会话对象；除 running/connected/received 三个原子量外，
// 跨线程共享的状态一律由 mutex 保护，调用方拿到的都是字符串副本。
#include "rm2027_sdk/client.hpp"
#include "message_codec.hpp"
#include "protocol/message_metadata.hpp"
#include <async_mqtt/all.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace rm2027 {
// 本文件内部辅助函数与类型。
namespace {

// 固定 MQTT v3.1.1 + 明文 TCP：裁判系统 broker 不提供 TLS，协议版本也不做协商。
using MqttAsyncClient =
        // 别名跨两行：固定 async_mqtt 客户端类型，不引入 TLS 或其他传输协议。
        async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>;

// 重连退避参数：100ms 起翻倍、上限 5s；kBackoffMaxShift 截断移位次数，
// 防止长时间断线后 1u << exponent 溢出。
constexpr std::chrono::milliseconds kBackoffInitial{100};
// 退避上限 5s，避免长时间断线后等待无限增长。
constexpr std::chrono::milliseconds kBackoffMax{5000};
// 指数位移最多 6 位，与失败次数解耦并防止移位溢出。
constexpr std::uint32_t kBackoffMaxShift = 6;

/**
 * @brief 按连续失败次数计算下一次重连前的等待时长。
 * @param failures 连续失败次数，从 1 开始（调用方在每轮失败后自增）。
 * @return 指数退避后的等待时长：首个失败 100ms，之后翻倍，封顶 5s。
 * @note 指数项最多取 2^6（原始值 6.4s），会被 kBackoffMax 压回 5s，从而避免移位溢出。
 */
[[nodiscard]] std::chrono::milliseconds ComputeBackoff(const std::uint32_t failures) {
    // 首次失败用指数 0；之后取 failures-1，并截断到最大位移。
    const std::uint32_t exponent = failures <= 1 ? 0 : std::min(failures - 1, kBackoffMaxShift);
    // 100ms 乘以 2^exponent；位移已限幅，整数计算不会因失败次数无限增长而溢出。
    const auto delay = kBackoffInitial * (1u << exponent);
    // 超过上限时返回 5s。
    return delay > kBackoffMax ? kBackoffMax
                               // 未超上限时统一转换为毫秒返回；duration_cast 不改变已为毫秒的数值。
                               : std::chrono::duration_cast<std::chrono::milliseconds>(delay);
}

/**
 * @brief 在一个分离的 IO 协程里发布一条 QoS1 上行消息。
 * @param client 目标会话；按值持有 shared_ptr，保证协程存活期间会话不被 stop() 释放。
 * @param topic proto 消息名（由 TopicOf 得到），按值传入以便协程独占。
 * @param payload 已序列化的 protobuf 负载，按值传入同上。
 * @note 无返回值：这是"尽力投递"语义，发布失败只记日志，不反馈给 send() 的调用方。
 * @note packet id 取不到说明会话已断开，直接跳过而非排队，避免断链期间堆积过期指令。
 * @note 所有异常在此吞掉：协程以 detached 运行，异常逃逸会终止进程。
 */
[[nodiscard]] boost::asio::awaitable<void> PublishMessage(std::shared_ptr<MqttAsyncClient> client,
                                                          // 参数续行：订阅回调接收 topic 与 payload。
                                                          std::string topic, std::string payload) {
    // 协程体内捕获全部异常；detached 协程不能让异常逃逸到 io_context。
    try {
        // 从当前会话申请 QoS 发布所需的唯一 packet id；无值表示会话不可用。
        const auto packet_id = client->acquire_unique_packet_id();
        // 未取得 packet id 时不构造发布包，避免在断链状态下排队过期控制指令。
        if (!packet_id.has_value()) {
            // 记录跳过原因、topic 和负载字节数，不打印可能含控制信息的 payload。
            SPDLOG_WARN("RM2027 SDK 发送跳过：会话未就绪 topic={} bytes={}", topic, payload.size());
            // 结束协程；client/payload/topic 随协程帧销毁，shared_ptr 释放会话引用。
            co_return;
        }
        // 异步发布 QoS1 PUBLISH；as_tuple 将错误码与结果作为协程返回值，而不是抛异常。
        const auto [error_code, result] = co_await client->async_publish(
                // 使用已申请的 packet id、topic 和序列化 payload 构造 MQTT 发布包。
                async_mqtt::v3_1_1::publish_packet{*packet_id, topic, payload,
                                                   // 固定请求 QoS1；最后两个参数分别为 as_tuple 与 use_awaitable。
                                                   async_mqtt::qos::at_least_once},
                // as_tuple 适配 awaitable：把错误码放进 tuple。
                boost::asio::as_tuple(boost::asio::use_awaitable));
        // 只记录发布失败；该异步任务没有向 send() 回传结果的通道。
        if (error_code) {
            // 记录 MQTT 错误码和消息，便于诊断断链或协议错误。
            SPDLOG_DEBUG("RM2027 SDK 发送失败 topic={} code={} message={}", topic,
                         // 日志参数：错误码值与错误文本。
                         static_cast<long long>(error_code.value()), error_code.message());
        }
    // 捕获标准异常，包括 packet id 分配或发布过程中的失败。
    } catch (const std::exception &error) {
        // 记录异常摘要；协程随后正常结束。
        SPDLOG_WARN("RM2027 SDK 发送异常 topic={} message={}", topic, error.what());
    // 捕获未知异常，防止 detached 协程异常终止进程。
    } catch (...) {
        // 记录不含异常类型的通用警告。
        SPDLOG_WARN("RM2027 SDK 发送未知异常 topic={}", topic);
    }
    // 结束协程；client/payload/topic 随协程帧销毁，shared_ptr 释放会话引用。
    co_return;
}

}  // namespace

// Client 的实际实现：持有连接参数、回调表与当前 MQTT 会话。
// 线程模型：只有 IO 线程执行 Run()；其余成员函数允许从任意线程调用。
// 并发约定：handlers/any_handler/subscription_status/last_error_text/active 由 mutex 保护，
// running/connected/received 使用原子量，failures 仅 IO 线程读写。
struct Client::Impl {
    // 补齐空参数默认值，与 client.hpp 中 Options 的默认值保持一致。
    explicit Impl(Options options_in) : options(std::move(options_in)) {
        // 未提供 client_id 时使用稳定的 SDK 默认标识。
        if (options.client_id.empty()) {
            // 写入默认 MQTT client id。
            options.client_id = "rm2027_sdk";
        }
        // 空 host 按本机 broker 处理，与 Options 的默认值保持一致。
        if (options.host.empty()) {
            // 回环地址作为默认 broker。
            options.host = "127.0.0.1";
        }
        // 端口为空时使用裁判系统常用的明文 MQTT 端口。
        if (options.port.empty()) {
            // 写入默认端口字符串；async_mqtt 的握手接口直接接受服务名/端口文本。
            options.port = "3333";
        }
    }

    // 覆盖式记录最近一次错误：只保留最新一条，不做历史累积。
    void SetError(std::string text) {
        // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
        std::lock_guard<std::mutex> lock(mutex);
        // 覆盖最近一次错误，不保留历史错误链。
        last_error_text = std::move(text);
    }

    /**
     * @brief 分发一条下行报文：先按类型解码并交给注册的回调，再把原始负载交给 on_any。
     * @param topic MQTT topic，即 proto 消息名。
     * @param payload 原始 protobuf 负载，仅在本次分发期间有效。
     * @note 未识别的 topic 也计入 received 计数，只是不解码。
     * @note 两次取回调都在锁内复制、在锁外调用，避免用户回调里再注册 handler 造成自锁。
     */
    void Dispatch(const std::string &topic, const std::string &payload) {
        // 每收到一个 PUBLISH 就累加，包含未知 topic 与未注册解码的消息。
        received.fetch_add(1, std::memory_order_relaxed);

        // 为类型输出参数提供确定初值；只有查表成功才使用。
        MessageType type = MessageType::GameStatus;
        // 把 MQTT topic（proto 消息名）映射为内部类型；未知 topic 不进入类型回调。
        const bool known = internal::TypeFromTopic(topic, type);

        // 本地回调副本；空 function 表示该类型没有注册处理器。
        std::function<void(std::unique_ptr<Message>)> handler;
        // 只有已登记类型才查 handlers，避免使用未初始化/无意义的 type。
        if (known) {
            // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
            std::lock_guard<std::mutex> lock(mutex);
            // 在类型回调表中查找当前消息。
            const auto it = handlers.find(type);
            // 找到注册项才复制回调。
            if (it != handlers.end()) {
                // 复制 std::function 到局部变量，随后释放 mutex 再执行用户代码。
                handler = it->second;
            }
        }
        // 没有为该类型注册回调时跳过解码，省掉一次无用的 protobuf 解析。
        if (handler) {
            // 接收解码失败原因；成功路径不使用。
            std::string error;
            // 按 topic 对应类型同步解析 protobuf；payload 视图只在本次调用期间有效。
            auto message = internal::DecodeMessage(type, payload, error);
            // 仅在解析成功且类型受支持时调用用户回调。
            if (message) {
                // 把消息独占所有权交给类型回调；回调返回后局部 unique_ptr 为空。
                handler(std::move(message));
            // 解码失败（message 为空）：进入日志分支。
            } else {
                // message 为空：进入解码失败日志分支。
                // 解码失败只记日志，不中断 IO 收包循环，后续消息仍可处理。
                SPDLOG_DEBUG("RM2027 SDK 下行解析失败 topic={} error={}", topic, error);
            }
        }

        // on_any 拿到的是未解码的原始负载，与类型回调互相独立；单独加锁区间避免与上面的用户回调嵌套。
        std::function<void(std::string_view, std::string_view)> any;
        {
            // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
            std::lock_guard<std::mutex> lock(mutex);
            // 在独立锁区间复制 on_any 回调，避免与类型回调的用户代码嵌套持锁。
            any = any_handler;
        }
        // 仅在注册了原始回调时调用。
        if (any) {
            // 传递仅本次调用有效的字符串视图；用户若需保存必须自行复制。
            any(topic, payload);
        }
    }

    /**
     * @brief IO 线程主循环：反复执行「握手→连接→订阅→收包」，失败后退避重连。
     * @note running 为 false 时在下一轮检查点退出；收包循环结束或整体退出时都会复位 connected 与 active。
     * @note 所有异常就地捕获并写入 last_error，绝不让异常逃出 IO 线程（协程是 detached 的）。
     */
    boost::asio::awaitable<void> Run() {
        // 取得当前 IO 线程的 executor，用于创建 MQTT 会话和重连定时器。
        const auto executor = co_await boost::asio::this_coro::executor;
        // 生命周期主循环：running 为 true 时不断尝试连接、订阅和收包。
        while (running.load(std::memory_order_relaxed)) {
            // 协程体内捕获全部异常；detached 协程不能让异常逃逸到 io_context。
            try {
                // 每轮重连都重建会话对象：旧对象可能残留半关闭的传输层状态，复用风险高于重建成本。
                auto client = std::make_shared<MqttAsyncClient>(executor);
                // PINGRESP 5s 超时与 keep_alive_seconds 同量级，用于较快发现半开连接。
                client->set_pingresp_recv_timeout(std::chrono::seconds(5));

                // 先完成传输层握手（明文 TCP 下即建立连接），再发 MQTT CONNECT。
                const auto [handshake_ec] = co_await client->async_underlying_handshake(
                        // 传入 broker 主机与端口，以及 as_tuple/use_awaitable 完成方式。
                        options.host, options.port,
                        // as_tuple 适配握手读取。
                        boost::asio::as_tuple(boost::asio::use_awaitable));
                // 握手失败时记录错误并跳过 MQTT CONNECT，直接进入本轮清理与退避。
                if (handshake_ec) {
                    // 保存包含底层错误文本的最近错误。
                    SetError("握手失败: " + handshake_ec.message());
                // 握手成功后继续发送 MQTT CONNECT。
                } else {
                    // TCP/传输握手成功：继续发送 MQTT CONNECT。
                    // clean_session=true：不依赖 broker 保留会话，每次重连都重新订阅。
                    auto [start_ec, connack] = co_await client->async_start(
                            // clean_session=true、keep_alive 使用 Options，client_id 使用补齐后的值。
                            async_mqtt::v3_1_1::connect_packet{true, options.keep_alive_seconds,
                                                               // 完成 CONNECT 包参数及异步完成令牌。
                                                               options.client_id},
                            // as_tuple 适配 CONNACK 读取。
                            boost::asio::as_tuple(boost::asio::use_awaitable));
                    // CONNECT/CONNACK 失败则不订阅，进入重连路径。
                    if (start_ec) {
                        // 记录 MQTT 连接阶段错误。
                        SetError("连接失败: " + start_ec.message());
                    // MQTT 连接成功后进入订阅阶段。
                    } else {
                        // MQTT 连接已建立：收集订阅表并发送 SUBSCRIBE。
                        // 订阅表完全由 protocol 元数据派生；topic_names 与 subscriptions 同序，
                        // 便于把 SUBACK 的 entries() 按下标回填成逐 topic 结果。
                        std::vector<async_mqtt::topic_subopts> subscriptions;
                        // 与 subscriptions 同序保存 topic 名，供 SUBACK 条目逐个对应。
                        std::vector<std::string> topic_names;
                        // 遍历统一协议元数据，避免在 SDK 内另维护一份下行 topic 表。
                        for (const auto &metadata : RoboGo::protocol::AllMessageMetadata()) {
                            // 只订阅下行消息。
                            if (metadata.direction ==
                                        // 方向条件：仅 Server -> Client。
                                        RoboGo::protocol::MessageDirection::Downstream &&
                                // 排除元数据明确标记为 NotSubscribed 的 topic。
                                metadata.client_usage !=
                                        // 客户端使用条件结束；满足两项才加入订阅。
                                        RoboGo::protocol::ClientUsage::NotSubscribed) {
                                // 复制 topic 到同序名称表。
                                topic_names.emplace_back(metadata.topic);
                                // 构造对应的 MQTT 订阅选项。
                                subscriptions.emplace_back(
                                        // 复用刚加入名称表的 topic 作为订阅过滤器。
                                        topic_names.back(),
                                        // 按 Options 选择请求 QoS1 或 QoS0。
                                        options.subscribe_qos1 ? async_mqtt::qos::at_least_once
                                                               // subscribe_qos1=false 时请求最多一次。
                                                               : async_mqtt::qos::at_most_once);
                            }
                        }

                        // 拿不到 packet id 说明会话状态异常，本轮放弃订阅、走统一重连。
                        const auto packet_id = client->acquire_unique_packet_id();
                        // 未取得 packet id 时不构造订阅包，避免在会话异常状态下继续订阅。
                        if (!packet_id.has_value()) {
                            // 记录无 packet id 的具体原因。
                            SetError("订阅失败：无可用报文 ID");
                        // 已取得 packet id：发送 SUBSCRIBE 并等待 SUBACK。
                        } else {
                            // packet id 已取得：发送订阅请求并等待 SUBACK。
                            // 发送 SUBSCRIBE 并等待 SUBACK，错误码与可选 SUBACK 一并返回。
                            auto [subscribe_ec, suback] = co_await client->async_subscribe(
                                    // 使用同一 packet id 和订阅列表构造 SUBSCRIBE。
                                    async_mqtt::v3_1_1::subscribe_packet{
                                            // 移动订阅过滤器进报文，避免复制 topic 集合。
                                            *packet_id, async_mqtt::force_move(subscriptions)},
                                    // as_tuple 适配 SUBACK 读取。
                                    boost::asio::as_tuple(boost::asio::use_awaitable));

                            // SUBACK 的 entries() 与请求顺序一一对应；条目少于请求数时缺位按失败处理，
                            // 因此 item.ok 保持默认 false。
                            std::vector<SubscriptionResult> status;
                            // 传输无错误且收到 SUBACK 才可能整体成功；随后还需检查每个返回码。
                            bool all_ok = !subscribe_ec && suback.has_value();
                            // 只有 SUBACK 存在时才读取 entries 并逐项匹配。
                            if (all_ok) {
                                // 引用 SUBACK 返回码数组，其顺序与 SUBSCRIBE 请求一致。
                                const auto &entries = suback->entries();
                                // 预分配结果数组，避免循环中重复扩容。
                                status.reserve(topic_names.size());
                                // 按请求 topic 下标逐项生成结果。
                                for (std::size_t i = 0; i < topic_names.size(); ++i) {
                                    // 创建默认失败的单项结果；ok 默认 false、granted_qos 保持默认。
                                    SubscriptionResult item;
                                    // 记录该项对应的 topic。
                                    item.topic = topic_names[i];
                                    // SUBACK 有对应条目才解析；缺位保留失败。
                                    if (i < entries.size()) {
                                        // 按 SUBACK 返回码更新成功标志和被授予 QoS。
                                        switch (entries[i]) {
                                            // 某个 SUBACK 返回码分支。
                                            case async_mqtt::suback_return_code::
                                                    // broker 授予的最大 QoS 为 0。
                                                    success_maximum_qos_0:
                                                // SUBACK 为成功码，标记该 topic 订阅成功。
                                                item.ok = true;
                                                // 记录实际授予 QoS0。
                                                item.granted_qos = 0;
                                                // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                                break;
                                            // 某个 SUBACK 返回码分支。
                                            case async_mqtt::suback_return_code::
                                                    // broker 授予的最大 QoS 为 1。
                                                    success_maximum_qos_1:
                                                // SUBACK 为成功码，标记该 topic 订阅成功。
                                                item.ok = true;
                                                // 记录实际授予 QoS1。
                                                item.granted_qos = 1;
                                                // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                                break;
                                            // 某个 SUBACK 返回码分支。
                                            case async_mqtt::suback_return_code::
                                                    // broker 授予的最大 QoS 为 2；SDK 发布仍固定 QoS1。
                                                    success_maximum_qos_2:
                                                // SUBACK 为成功码，标记该 topic 订阅成功。
                                                item.ok = true;
                                                // 记录实际授予 QoS2。
                                                item.granted_qos = 2;
                                                // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                                break;
                                            // 某个 SUBACK 返回码分支。
                                            case async_mqtt::suback_return_code::failure:
                                                // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                                break;
                                        }
                                    }
                                    // 任一 topic 缺位或被拒绝都会使本轮整体连接不可用。
                                    if (!item.ok) {
                                        // 标记至少一个订阅失败。
                                        all_ok = false;
                                    }
                                    // 移动单项结果到状态数组。
                                    status.push_back(std::move(item));
                                }
                            }
                            // 先保存订阅结果再判定整体成败：即使部分失败，调用方也能看到逐 topic 的 granted_qos。
                            {
                                // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
                                std::lock_guard<std::mutex> lock(mutex);
                                // 在 mutex 保护下发布本轮订阅结果副本。
                                subscription_status = status;
                            }

                            // 订阅传输失败、SUBACK 缺失或任一 topic 失败都走重连。
                            if (!all_ok) {
                                // 有传输错误时记录底层错误，否则使用“存在失败 topic”。
                                SetError(subscribe_ec ? "订阅失败: " + subscribe_ec.message()
                                                      // 三元表达式的无 subscribe_ec 分支。
                                                      : "SUBACK 存在失败 topic");
                            // 全部订阅成功：进入已连接与收包阶段。
                            } else {
                                // 全部订阅成功：进入可用连接与持续收包阶段。
                                // 只有全部订阅成功才标记连接可用；active 在 connected 置位后对外可见。
                                failures = 0;
                                // 先置连接标志，再发布 active 会话，供 send() 的锁内检查读取。
                                connected.store(true, std::memory_order_release);
                                {
                                    // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
                                    std::lock_guard<std::mutex> lock(mutex);
                                    // 保存当前会话 shared_ptr；send() 可复制它并在锁外派生发布协程。
                                    active = client;
                                }
                                // 记录连接目标、client id 与订阅数量，不记录敏感负载。
                                SPDLOG_INFO("RM2027 SDK 已连接 {}:{} client_id={} 订阅={}",
                                            // 传入 broker 主机与端口，以及 as_tuple/use_awaitable 完成方式。
                                            options.host, options.port, options.client_id,
                                            // 日志参数：订阅 topic 数量。
                                            status.size());

                                // 单线程串行收包：async_recv 返回错误或空包即认为连接失效，跳出走重连。
                                while (running.load(std::memory_order_relaxed) &&
                                       // 连接标志是收包循环的第二个退出条件。
                                       connected.load(std::memory_order_relaxed)) {
                                    // 异步等待下一个 MQTT 包；as_tuple 将错误和可选包返回给协程。
                                    auto [recv_ec, packet] = co_await client->async_recv(
                                            // as_tuple 适配送包读取。
                                            boost::asio::as_tuple(boost::asio::use_awaitable));
                                    // 收包错误表示连接或 IO 已失效，退出内层循环并重连。
                                    if (recv_ec) {
                                        // 保存收包错误原因。
                                        SetError("收包中断: " + recv_ec.message());
                                        // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                        break;
                                    }
                                    // 无错误但没有包通常表示对端正常关闭或操作结束，同样不能继续使用连接。
                                    if (!packet.has_value()) {
                                        // 记录对端关闭事件。
                                        SetError("连接已被对端关闭");
                                        // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                                        break;
                                    }
                                    // 只关心 PUBLISH；其余控制包（PINGRESP 等）由 async_mqtt 内部处理。
                                    packet->visit(async_mqtt::overload{
                                            // PUBLISH 分支：把 topic 和 payload 交给 Dispatch。
                                            [this](const async_mqtt::v3_1_1::publish_packet &p) {
                                                // 在 IO 线程同步解码并执行回调；用户回调阻塞会拖延后续收包。
                                                Dispatch(p.topic(), p.payload());
                                            // 回调 lambda 参数续行：错误码与消息体。
                                            },
                                            // 其他控制包（如 PINGRESP、SUBACK）由库处理，这里显式忽略。
                                            [](auto const &) {}});
                                }

                                // 收包循环退出：先清连接标志再释放 active，让 send() 尽早看到"未连接"。
                                connected.store(false, std::memory_order_release);
                                {
                                    // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
                                    std::lock_guard<std::mutex> lock(mutex);
                                    // 在锁内释放当前会话引用；局部 client 与发布协程可能仍持有 shared_ptr。
                                    active.reset();
                                }
                                // 异步关闭连接并等待完成；关闭错误通过 as_tuple 忽略。
                                co_await client->async_close(
                                        // as_tuple 适配下一包读取。
                                        boost::asio::as_tuple(boost::asio::use_awaitable));
                            }
                        }
                    }
                }
            // 单独捕获 Boost.Asio 系统错误，保留底层错误码文本。
            } catch (const boost::system::system_error &error) {
                // 记录网络异常对应的错误码消息。
                SetError("网络异常: " + error.code().message());
            // 捕获标准异常，包括 packet id 分配或发布过程中的失败。
            } catch (const std::exception &error) {
                // 记录标准异常摘要。
                SetError(std::string("异常: ") + error.what());
            // 捕获未知异常，防止 detached 协程异常终止进程。
            } catch (...) {
                // 写入不含异常类型的通用错误。
                SetError("未知异常");
            }

            // 无论是成功建链还是中途失败都会走到这里：只有调用方已 stop 才退出循环。
            if (!running.load(std::memory_order_relaxed)) {
                // 跳出当前收包循环；在订阅结果 switch 中则结束该 case。
                break;
            }
            // IO 线程独占的连续失败计数加一，用于计算下一轮退避。
            ++failures;
            // 根据失败次数计算本次等待。
            const auto delay = ComputeBackoff(failures);
            // 记录重连计划、延迟和目标地址。
            SPDLOG_WARN("RM2027 SDK 将在 {}ms 后重连 {}:{}", delay.count(), options.host,
                        // 参数续行：连接选项端口。
                        options.port);
            // 退避用 steady_timer 实现，可被 io_context::stop() 打断：async_wait 会立即以错误返回。
            boost::asio::steady_timer timer(executor, delay);
            // 异步等待退避结束；io_context.stop() 会使等待提前带错误完成。
            auto [timer_ec] = co_await timer.async_wait(
                    // as_tuple 适配连接操作。
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            // 显式忽略定时器错误：无论正常到期还是被 stop 打断，都由 running 检查决定下一步。
            (void)timer_ec;
        }

        // 循环退出（stop() 或致命异常）：统一清理对外可见状态，避免 is_connected() 假阳性。
        connected.store(false, std::memory_order_release);
        {
            // 加锁保护错误文本或回调/会话等共享状态；具体保护对象随函数上下文确定。
            std::lock_guard<std::mutex> lock(mutex);
            // 在锁内释放当前会话引用；局部 client 与发布协程可能仍持有 shared_ptr。
            active.reset();
        }
        // 记录协程主循环正常退出，便于生命周期诊断。
        SPDLOG_INFO("RM2027 SDK IO 循环退出");
        // 结束协程；client/payload/topic 随协程帧销毁，shared_ptr 释放会话引用。
        co_return;
    }

    // 连接参数：构造后不再修改，因此读取方无需加锁。
    Options options;
    // 保护下方除原子量以外的全部共享状态（handlers/any_handler/订阅结果/错误文本/active/io）。
    mutable std::mutex mutex;
    // 按消息类型注册的回调；缺失项表示该下行消息不解码。
    std::map<MessageType, std::function<void(std::unique_ptr<Message>)>> handlers;
    // 原始负载回调，覆盖式注册，可为空。
    std::function<void(std::string_view, std::string_view)> any_handler;
    // 最近一次 SUBACK 的逐 topic 结果。
    std::vector<SubscriptionResult> subscription_status;
    // 最近一次错误文本（覆盖写，不累积）。
    std::string last_error_text;

    // running：start/stop 的生命周期开关；connected：当前是否可用作发送通道；
    // received：累计收到（含未识别 topic）的下行报文数。
    std::atomic<bool> running{false};
    // 当前是否完成连接与全部订阅，可跨线程读取。
    std::atomic<bool> connected{false};
    // 累计接收 PUBLISH 数。
    std::atomic<std::uint64_t> received{0};

    // io 在 stop() 中被取出并置空，因此受 mutex 保护；thread 只在 start/stop 所在线程操作。
    std::shared_ptr<boost::asio::io_context> io;
    // 运行 io_context 的后台线程；仅 start/stop 调用线程操作。
    std::thread thread;
    // 受 mutex 保护
    std::shared_ptr<MqttAsyncClient> active;
    // 仅 IO 线程访问
    std::uint32_t failures = 0;
};

// 构造只保存参数（由 Impl 补齐默认值），不建立连接、不启动线程。
Client::Client(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}

// 析构先 stop()：确保 IO 线程已 join 或 detach，否则 std::thread 析构会直接 terminate。
Client::~Client() { stop(); }

// 启动后台 IO 线程。running 用 exchange 保证并发/重复调用下只创建一套 io_context 与线程；
// 注意：被移动过的 Client（impl_ 为空）调用本函数为空操作。
void Client::start() {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 空实现或无需操作时提前返回。
        return;
    }
    // 原子地把运行标志置 true；若原来已为 true，说明已 start，直接返回。
    if (impl_->running.exchange(true, std::memory_order_acq_rel)) {
        // 空实现或无需操作时提前返回。
        return;
    }

    // 复位上一轮遗留状态：重连计数、连接标志、订阅结果与活动会话。
    impl_->failures = 0;
    // 复位连接可用标志，防止上一轮残留。
    impl_->connected.store(false, std::memory_order_release);
    {
        // 加锁后更新对应共享状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 清除上一轮订阅结果，避免启动后读到旧状态。
        impl_->subscription_status.clear();
        // 释放旧会话引用。
        impl_->active.reset();
    }

    // 为本轮启动创建独立 io_context，shared_ptr 同时保存在 Impl 和线程 lambda 中。
    auto io = std::make_shared<boost::asio::io_context>();
    {
        // 加锁后更新对应共享状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 在锁内发布 io 指针，供并发 stop 取出并停止。
        impl_->io = io;
    }
    // 先投递协程再启动线程，避免 io_context 因暂无任务而立即返回。
    boost::asio::co_spawn(*io, impl_->Run(), boost::asio::detached);
    // 创建后台 IO 线程，lambda 持有 io shared_ptr，防止线程运行期间上下文被提前释放。
    impl_->thread = std::thread([io]() {
        // 协程体内捕获全部异常；detached 协程不能让异常逃逸到 io_context。
        try {
            // 运行异步事件循环，直到没有工作或被 stop；正常重连等待会持续提供工作。
            io->run();
        // 捕获未知异常，防止 detached 协程异常终止进程。
        } catch (...) {
            // 线程体吞掉异常：异常逃出线程入口会直接 terminate 进程。
        }
    // lambda 回调结束。
    });
}

// 停止：先清 running 让协程在检查点退出，再 stop() io_context 打断挂起的异步等待；
// 随后 join 线程并清理 active。注意：在 IO 线程回调内调用 stop() 时无法 join 自身，只能 detach。
void Client::stop() {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 空实现或无需操作时提前返回。
        return;
    }
    // 先置运行标志为 false，通知 IO 线程退出。
    impl_->running.store(false, std::memory_order_release);

    // 当前 IO 上下文；stop 时在锁内取出并置空。
    std::shared_ptr<boost::asio::io_context> io;
    {
        // 加锁后更新对应共享状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 在锁内取出当前 io。
        io = impl_->io;
        // 立即清空 Impl 中的指针，避免重复 stop 操作同一上下文。
        impl_->io.reset();
    }
    // 只有已 start 且尚未清理时才需要调用 stop。
    if (io) {
        // stop() 让 async_recv / async_wait 立即以错误完成，避免 join 时无限等待。
        io->stop();
    }
    // 仅在确有后台线程且尚未 join/detach 时处理。
    if (impl_->thread.joinable()) {
        // 检测是否正在 IO 线程自身的回调中调用 stop。
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            // 在 IO 线程回调里停止：无法 join 自己，交给线程退出后释放。
            impl_->thread.detach();
        // 非 IO 线程调用 stop：join 等待线程结束。
        } else {
            // 其他线程调用 stop 时等待 IO 线程结束，保证返回后不再访问 Impl。
            impl_->thread.join();
        }
    }
    // 线程结束后再复位连接标志。
    impl_->connected.store(false, std::memory_order_release);
    {
        // 加锁后更新对应共享状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 释放旧会话引用。
        impl_->active.reset();
    }
}

// 查询状态：两个标志都是原子量，读取不加锁。
bool Client::is_running() const {
    // impl 为空（已移动）时返回 false，否则原子读取运行状态。
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

// 查询当前连接是否可用（原子读，可跨线程）。
bool Client::is_connected() const {
    // impl 为空时返回 false，否则原子读取连接可用状态。
    return impl_ && impl_->connected.load(std::memory_order_acquire);
}

/**
 * @brief 编码并异步投递一条上行消息。
 * @param message 消息对象，所有权随即转移给 SDK（返回前即被消费）。
 * @return true 表示编码成功且已投递到 IO 协程；false 表示入参为空、类型非上行或当前未连接。
 * @note 返回 true 只代表"已排队发布"，不代表 broker 已确认：QoS1 的失败只写日志。
 */
bool Client::send(std::unique_ptr<Message> message) {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 参数、类型、编码或连接检查失败，或查询返回空结果。
        return false;
    }
    // unique_ptr 为空时不能读取 message_type，提前拒绝。
    if (!message) {
        // 记录空消息参数错误。
        impl_->SetError("消息为空");
        // 参数、类型、编码或连接检查失败，或查询返回空结果。
        return false;
    }
    // 在移动消息前保存类型，供白名单检查与 topic 查找。
    const MessageType type = message->message_type;
    // 只有 9 条上行消息可发送；下行类型直接拒绝，避免把下行 topic 当成控制通道误用。
    if (!internal::IsUpstream(type)) {
        // 记录方向错误。
        impl_->SetError("send() 仅支持 9 条上行消息");
        // 参数、类型、编码或连接检查失败，或查询返回空结果。
        return false;
    }

    // 先在锁外完成 protobuf 序列化，避免主线程持锁做编码、阻塞 IO 线程取锁。
    std::string payload;
    // 接收解码失败原因；成功路径不使用。
    std::string error;
    // 在锁外执行字段映射和序列化，避免阻塞 IO 线程获取同一把 mutex。
    if (!internal::EncodeMessage(*message, payload, error)) {
        // 优先使用编码器错误；Lite 序列化未提供细节时使用通用兜底。
        impl_->SetError(error.empty() ? "序列化失败" : error);
        // 参数、类型、编码或连接检查失败，或查询返回空结果。
        return false;
    }

    // 在锁内确认仍处于已连接状态并取出会话（shared_ptr 副本），锁外再派生发布协程。
    std::shared_ptr<MqttAsyncClient> client;
    {
        // 加锁后更新对应共享状态。
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 同时检查连接标志和活动会话，避免重连清理窗口内发送。
        if (!impl_->connected.load(std::memory_order_acquire) || !impl_->active) {
            // 已持锁，直接写最近错误；此处不重复加锁。
            impl_->last_error_text = "客户端未连接";
            // 参数、类型、编码或连接检查失败，或查询返回空结果。
            return false;
        }
        // 复制 shared_ptr，增加会话引用计数。
        client = impl_->active;
    }

    // 由类型取得静态 topic 并复制为拥有型字符串，供异步协程捕获。
    const std::string topic(internal::TopicOf(type));
    // 投递到会话自带的 executor：publish 与收包在同一 IO 线程串行，无需额外同步。
    boost::asio::co_spawn(client->get_executor(),
                          // 移动会话、topic 和 payload 进协程；调用返回后局部 payload 为空。
                          PublishMessage(client, topic, std::move(payload)),
                          // 异步启动 IO 上下文（detached）。
                          boost::asio::detached);
    // 消息已成功交给异步发布路径，不代表 PUBACK 或 broker 确认。
    return true;
}

// 覆盖式注册原始负载回调；传入空 function 表示取消。
void Client::on_any(
        // 参数续行：订阅回调函数。
        std::function<void(std::string_view topic, std::string_view payload)> callback) {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 空实现或无需操作时提前返回。
        return;
    }
    // 加锁后更新对应共享状态。
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 覆盖原始消息回调；空 function 可取消注册。
    impl_->any_handler = std::move(callback);
}

// 同类型重复注册覆盖旧回调，供 Client::on<T> 使用。
void Client::SetHandler(MessageType type,
                        // 参数续行：消息处理器函数。
                        std::function<void(std::unique_ptr<Message>)> handler) {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 空实现或无需操作时提前返回。
        return;
    }
    // 加锁后更新对应共享状态。
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 同类型重复注册时覆盖旧回调；空 function 可取消但保留 map 项。
    impl_->handlers[type] = std::move(handler);
}

// 返回订阅结果副本，调用方不持有内部引用。
std::vector<SubscriptionResult> Client::subscription_status() const {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 返回空 vector/string，调用方无需检查 impl_。
        return {};
    }
    // 加锁后更新对应共享状态。
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 在锁内复制 vector，返回值不引用内部状态。
    return impl_->subscription_status;
}

// 返回错误文本副本；多次调用只反映写入时的最新一条。
std::string Client::last_error() const {
    // 被移动后的 Client 可能没有 Impl；所有公开操作都必须安全处理空指针。
    if (!impl_) {
        // 返回空 vector/string，调用方无需检查 impl_。
        return {};
    }
    // 加锁后更新对应共享状态。
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 在锁内复制错误文本，保证字符串生命周期独立于 Impl。
    return impl_->last_error_text;
}

}  // namespace rm2027
