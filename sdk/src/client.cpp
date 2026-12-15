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
namespace {

// 固定 MQTT v3.1.1 + 明文 TCP：裁判系统 broker 不提供 TLS，协议版本也不做协商。
using MqttAsyncClient =
        async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>;

// 重连退避参数：100ms 起翻倍、上限 5s；kBackoffMaxShift 截断移位次数，
// 防止长时间断线后 1u << exponent 溢出。
constexpr std::chrono::milliseconds kBackoffInitial{100};
constexpr std::chrono::milliseconds kBackoffMax{5000};
constexpr std::uint32_t kBackoffMaxShift = 6;

/**
 * @brief 按连续失败次数计算下一次重连前的等待时长。
 * @param failures 连续失败次数，从 1 开始（调用方在每轮失败后自增）。
 * @return 指数退避后的等待时长：首个失败 100ms，之后翻倍，封顶 5s。
 * @note 指数项最多取 2^6（原始值 6.4s），会被 kBackoffMax 压回 5s，从而避免移位溢出。
 */
[[nodiscard]] std::chrono::milliseconds ComputeBackoff(const std::uint32_t failures) {
    const std::uint32_t exponent = failures <= 1 ? 0 : std::min(failures - 1, kBackoffMaxShift);
    const auto delay = kBackoffInitial * (1u << exponent);
    return delay > kBackoffMax ? kBackoffMax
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
                                                          std::string topic, std::string payload) {
    try {
        const auto packet_id = client->acquire_unique_packet_id();
        if (!packet_id.has_value()) {
            SPDLOG_WARN("RM2027 SDK 发送跳过：会话未就绪 topic={} bytes={}", topic, payload.size());
            co_return;
        }
        const auto [error_code, result] = co_await client->async_publish(
                async_mqtt::v3_1_1::publish_packet{*packet_id, topic, payload,
                                                   async_mqtt::qos::at_least_once},
                boost::asio::as_tuple(boost::asio::use_awaitable));
        if (error_code) {
            SPDLOG_DEBUG("RM2027 SDK 发送失败 topic={} code={} message={}", topic,
                         static_cast<long long>(error_code.value()), error_code.message());
        }
    } catch (const std::exception &error) {
        SPDLOG_WARN("RM2027 SDK 发送异常 topic={} message={}", topic, error.what());
    } catch (...) {
        SPDLOG_WARN("RM2027 SDK 发送未知异常 topic={}", topic);
    }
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
        if (options.client_id.empty()) {
            options.client_id = "rm2027_sdk";
        }
        if (options.host.empty()) {
            options.host = "127.0.0.1";
        }
        if (options.port.empty()) {
            options.port = "3333";
        }
    }

    // 覆盖式记录最近一次错误：只保留最新一条，不做历史累积。
    void SetError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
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
        received.fetch_add(1, std::memory_order_relaxed);

        MessageType type = MessageType::GameStatus;
        const bool known = internal::TypeFromTopic(topic, type);

        std::function<void(std::unique_ptr<Message>)> handler;
        if (known) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = handlers.find(type);
            if (it != handlers.end()) {
                handler = it->second;
            }
        }
        // 没有为该类型注册回调时跳过解码，省掉一次无用的 protobuf 解析。
        if (handler) {
            std::string error;
            auto message = internal::DecodeMessage(type, payload, error);
            if (message) {
                handler(std::move(message));
            } else {
                SPDLOG_DEBUG("RM2027 SDK 下行解析失败 topic={} error={}", topic, error);
            }
        }

        // on_any 拿到的是未解码的原始负载，与类型回调互相独立；单独加锁区间避免与上面的用户回调嵌套。
        std::function<void(std::string_view, std::string_view)> any;
        {
            std::lock_guard<std::mutex> lock(mutex);
            any = any_handler;
        }
        if (any) {
            any(topic, payload);
        }
    }

    /**
     * @brief IO 线程主循环：反复执行「握手→连接→订阅→收包」，失败后退避重连。
     * @note running 为 false 时在下一轮检查点退出；收包循环结束或整体退出时都会复位 connected 与 active。
     * @note 所有异常就地捕获并写入 last_error，绝不让异常逃出 IO 线程（协程是 detached 的）。
     */
    boost::asio::awaitable<void> Run() {
        const auto executor = co_await boost::asio::this_coro::executor;
        while (running.load(std::memory_order_relaxed)) {
            try {
                // 每轮重连都重建会话对象：旧对象可能残留半关闭的传输层状态，复用风险高于重建成本。
                auto client = std::make_shared<MqttAsyncClient>(executor);
                // PINGRESP 5s 超时与 keep_alive_seconds 同量级，用于较快发现半开连接。
                client->set_pingresp_recv_timeout(std::chrono::seconds(5));

                // 先完成传输层握手（明文 TCP 下即建立连接），再发 MQTT CONNECT。
                const auto [handshake_ec] = co_await client->async_underlying_handshake(
                        options.host, options.port,
                        boost::asio::as_tuple(boost::asio::use_awaitable));
                if (handshake_ec) {
                    SetError("握手失败: " + handshake_ec.message());
                } else {
                    // clean_session=true：不依赖 broker 保留会话，每次重连都重新订阅。
                    auto [start_ec, connack] = co_await client->async_start(
                            async_mqtt::v3_1_1::connect_packet{true, options.keep_alive_seconds,
                                                               options.client_id},
                            boost::asio::as_tuple(boost::asio::use_awaitable));
                    if (start_ec) {
                        SetError("连接失败: " + start_ec.message());
                    } else {
                        // 订阅表完全由 protocol 元数据派生；topic_names 与 subscriptions 同序，
                        // 便于把 SUBACK 的 entries() 按下标回填成逐 topic 结果。
                        std::vector<async_mqtt::topic_subopts> subscriptions;
                        std::vector<std::string> topic_names;
                        for (const auto &metadata : RoboGo::protocol::AllMessageMetadata()) {
                            if (metadata.direction ==
                                        RoboGo::protocol::MessageDirection::Downstream &&
                                metadata.client_usage !=
                                        RoboGo::protocol::ClientUsage::NotSubscribed) {
                                topic_names.emplace_back(metadata.topic);
                                subscriptions.emplace_back(
                                        topic_names.back(),
                                        options.subscribe_qos1 ? async_mqtt::qos::at_least_once
                                                               : async_mqtt::qos::at_most_once);
                            }
                        }

                        // 拿不到 packet id 说明会话状态异常，本轮放弃订阅、走统一重连。
                        const auto packet_id = client->acquire_unique_packet_id();
                        if (!packet_id.has_value()) {
                            SetError("订阅失败：无可用报文 ID");
                        } else {
                            auto [subscribe_ec, suback] = co_await client->async_subscribe(
                                    async_mqtt::v3_1_1::subscribe_packet{
                                            *packet_id, async_mqtt::force_move(subscriptions)},
                                    boost::asio::as_tuple(boost::asio::use_awaitable));

                            // SUBACK 的 entries() 与请求顺序一一对应；条目少于请求数时缺位按失败处理，
                            // 因此 item.ok 保持默认 false。
                            std::vector<SubscriptionResult> status;
                            bool all_ok = !subscribe_ec && suback.has_value();
                            if (all_ok) {
                                const auto &entries = suback->entries();
                                status.reserve(topic_names.size());
                                for (std::size_t i = 0; i < topic_names.size(); ++i) {
                                    SubscriptionResult item;
                                    item.topic = topic_names[i];
                                    if (i < entries.size()) {
                                        switch (entries[i]) {
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_0:
                                                item.ok = true;
                                                item.granted_qos = 0;
                                                break;
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_1:
                                                item.ok = true;
                                                item.granted_qos = 1;
                                                break;
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_2:
                                                item.ok = true;
                                                item.granted_qos = 2;
                                                break;
                                            case async_mqtt::suback_return_code::failure:
                                                break;
                                        }
                                    }
                                    if (!item.ok) {
                                        all_ok = false;
                                    }
                                    status.push_back(std::move(item));
                                }
                            }
                            // 先保存订阅结果再判定整体成败：即使部分失败，调用方也能看到逐 topic 的 granted_qos。
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                subscription_status = status;
                            }

                            if (!all_ok) {
                                SetError(subscribe_ec ? "订阅失败: " + subscribe_ec.message()
                                                      : "SUBACK 存在失败 topic");
                            } else {
                                // 只有全部订阅成功才标记连接可用；active 在 connected 置位后对外可见。
                                failures = 0;
                                connected.store(true, std::memory_order_release);
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    active = client;
                                }
                                SPDLOG_INFO("RM2027 SDK 已连接 {}:{} client_id={} 订阅={}",
                                            options.host, options.port, options.client_id,
                                            status.size());

                                // 单线程串行收包：async_recv 返回错误或空包即认为连接失效，跳出走重连。
                                while (running.load(std::memory_order_relaxed) &&
                                       connected.load(std::memory_order_relaxed)) {
                                    auto [recv_ec, packet] = co_await client->async_recv(
                                            boost::asio::as_tuple(boost::asio::use_awaitable));
                                    if (recv_ec) {
                                        SetError("收包中断: " + recv_ec.message());
                                        break;
                                    }
                                    if (!packet.has_value()) {
                                        SetError("连接已被对端关闭");
                                        break;
                                    }
                                    // 只关心 PUBLISH；其余控制包（PINGRESP 等）由 async_mqtt 内部处理。
                                    packet->visit(async_mqtt::overload{
                                            [this](const async_mqtt::v3_1_1::publish_packet &p) {
                                                Dispatch(p.topic(), p.payload());
                                            },
                                            [](auto const &) {}});
                                }

                                // 收包循环退出：先清连接标志再释放 active，让 send() 尽早看到"未连接"。
                                connected.store(false, std::memory_order_release);
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    active.reset();
                                }
                                co_await client->async_close(
                                        boost::asio::as_tuple(boost::asio::use_awaitable));
                            }
                        }
                    }
                }
            } catch (const boost::system::system_error &error) {
                SetError("网络异常: " + error.code().message());
            } catch (const std::exception &error) {
                SetError(std::string("异常: ") + error.what());
            } catch (...) {
                SetError("未知异常");
            }

            // 无论是成功建链还是中途失败都会走到这里：只有调用方已 stop 才退出循环。
            if (!running.load(std::memory_order_relaxed)) {
                break;
            }
            ++failures;
            const auto delay = ComputeBackoff(failures);
            SPDLOG_WARN("RM2027 SDK 将在 {}ms 后重连 {}:{}", delay.count(), options.host,
                        options.port);
            // 退避用 steady_timer 实现，可被 io_context::stop() 打断：async_wait 会立即以错误返回。
            boost::asio::steady_timer timer(executor, delay);
            auto [timer_ec] = co_await timer.async_wait(
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            (void)timer_ec;
        }

        // 循环退出（stop() 或致命异常）：统一清理对外可见状态，避免 is_connected() 假阳性。
        connected.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex);
            active.reset();
        }
        SPDLOG_INFO("RM2027 SDK IO 循环退出");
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
    std::atomic<bool> connected{false};
    std::atomic<std::uint64_t> received{0};

    // io 在 stop() 中被取出并置空，因此受 mutex 保护；thread 只在 start/stop 所在线程操作。
    std::shared_ptr<boost::asio::io_context> io;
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
    if (!impl_) {
        return;
    }
    if (impl_->running.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 复位上一轮遗留状态：重连计数、连接标志、订阅结果与活动会话。
    impl_->failures = 0;
    impl_->connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->subscription_status.clear();
        impl_->active.reset();
    }

    auto io = std::make_shared<boost::asio::io_context>();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->io = io;
    }
    // 先投递协程再启动线程，避免 io_context 因暂无任务而立即返回。
    boost::asio::co_spawn(*io, impl_->Run(), boost::asio::detached);
    impl_->thread = std::thread([io]() {
        try {
            io->run();
        } catch (...) {
            // 线程体吞掉异常：异常逃出线程入口会直接 terminate 进程。
        }
    });
}

// 停止：先清 running 让协程在检查点退出，再 stop() io_context 打断挂起的异步等待；
// 随后 join 线程并清理 active。注意：在 IO 线程回调内调用 stop() 时无法 join 自身，只能 detach。
void Client::stop() {
    if (!impl_) {
        return;
    }
    impl_->running.store(false, std::memory_order_release);

    std::shared_ptr<boost::asio::io_context> io;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        io = impl_->io;
        impl_->io.reset();
    }
    if (io) {
        // stop() 让 async_recv / async_wait 立即以错误完成，避免 join 时无限等待。
        io->stop();
    }
    if (impl_->thread.joinable()) {
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            // 在 IO 线程回调里停止：无法 join 自己，交给线程退出后释放。
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    impl_->connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->active.reset();
    }
}

// 查询状态：两个标志都是原子量，读取不加锁。
bool Client::is_running() const {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

bool Client::is_connected() const {
    return impl_ && impl_->connected.load(std::memory_order_acquire);
}

/**
 * @brief 编码并异步投递一条上行消息。
 * @param message 消息对象，所有权随即转移给 SDK（返回前即被消费）。
 * @return true 表示编码成功且已投递到 IO 协程；false 表示入参为空、类型非上行或当前未连接。
 * @note 返回 true 只代表"已排队发布"，不代表 broker 已确认：QoS1 的失败只写日志。
 */
bool Client::send(std::unique_ptr<Message> message) {
    if (!impl_) {
        return false;
    }
    if (!message) {
        impl_->SetError("消息为空");
        return false;
    }
    const MessageType type = message->message_type;
    // 只有 9 条上行消息可发送；下行类型直接拒绝，避免把下行 topic 当成控制通道误用。
    if (!internal::IsUpstream(type)) {
        impl_->SetError("send() 仅支持 9 条上行消息");
        return false;
    }

    // 先在锁外完成 protobuf 序列化，避免主线程持锁做编码、阻塞 IO 线程取锁。
    std::string payload;
    std::string error;
    if (!internal::EncodeMessage(*message, payload, error)) {
        impl_->SetError(error.empty() ? "序列化失败" : error);
        return false;
    }

    // 在锁内确认仍处于已连接状态并取出会话（shared_ptr 副本），锁外再派生发布协程。
    std::shared_ptr<MqttAsyncClient> client;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->connected.load(std::memory_order_acquire) || !impl_->active) {
            impl_->last_error_text = "客户端未连接";
            return false;
        }
        client = impl_->active;
    }

    const std::string topic(internal::TopicOf(type));
    // 投递到会话自带的 executor：publish 与收包在同一 IO 线程串行，无需额外同步。
    boost::asio::co_spawn(client->get_executor(),
                          PublishMessage(client, topic, std::move(payload)),
                          boost::asio::detached);
    return true;
}

// 覆盖式注册原始负载回调；传入空 function 表示取消。
void Client::on_any(
        std::function<void(std::string_view topic, std::string_view payload)> callback) {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->any_handler = std::move(callback);
}

// 同类型重复注册覆盖旧回调，供 Client::on<T> 使用。
void Client::SetHandler(MessageType type,
                        std::function<void(std::unique_ptr<Message>)> handler) {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->handlers[type] = std::move(handler);
}

// 返回订阅结果副本，调用方不持有内部引用。
std::vector<SubscriptionResult> Client::subscription_status() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->subscription_status;
}

// 返回错误文本副本；多次调用只反映写入时的最新一条。
std::string Client::last_error() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->last_error_text;
}

}  // namespace rm2027
