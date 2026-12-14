// mqtt_client_session.cpp：MQTT 连接协程——连接、订阅、收包循环与退避重连。
//
// 从 mqtt_client.cpp 拆出。异步模型：所有网络操作均为 async_mqtt 的 awaitable，
// 跑在共用的 Boost.Asio io_context 上；run() 以 detached 协程常驻，
// 内部「连接→订阅→recv 循环→异常重连」，并通过原子修订号(endpoint_revision)
// 与标志(is_client_id_updated)感知主线程的参数变更并重建连接。
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <async_mqtt/all.hpp>
#include <pch.hpp>

#include "io/mqtt_client.hpp"
// 跨 TU 共享的会话类型与常量
#include "io/mqtt_client_internal.hpp"
// 有上限的指数退避（纯函数，可单测）
#include "io/reconnect_backoff.hpp"
// 网络报文抓包接口(log_network_payload)
#include "logging/logging.hpp"
// AllTopics()：订阅清单的唯一来源
#include "mqtt/mqtt_router.hpp"

namespace RoboGo::io {

    /**
     * @brief 连接/订阅/收消息的主协程循环（核心异步状态机）。
     * @note 思路：在 is_running 下循环：每次取 endpoint 快照，若地址/ID 变化或连接失败则重建 client；依次完成底层握手→connect→subscribe→循环
     *        recv；任意阶段检测到参数变更或异常则关闭并重连。
     * @note 思路：只负责「取执行器 → 循环 → 三段调用」，具体一轮的全部逻辑见 ConnectOnce / ReceiveLoop / CleanupAndBackoff。
     * @return awaitable<void>，由 co_spawn(detached) 驱动，正常随 stop() 退出。
     */
    boost::asio::awaitable<void> MqttClient::run() {  
        // 由构造函数 co_spawn(detached) 启动，全程在 IO 线程执行
        RoundContext round;
        // 获取当前协程所绑定的 Asio 执行器,协程跑，直到碰到 `co_await xxx`：协程暂停，注册异步 IO 等待事件，把控制权还给 io_context；
        // 所以：这个 executor 是 io_context 的代理，不是 io_context 本身。
        round.executor = co_await boost::asio::this_coro::executor;  

        // 外层循环：只要仍在运行就不断尝试连接、收消息、重连
        // stop() 置 false 后，下一轮不再进入
        while (is_running.load(std::memory_order_relaxed)) {  
            // 等价于原来每轮重新声明局部变量；等待登录提示跨轮保留
            round.ResetRound();
            // 一整轮；内部的 co_return 等价于原来的 continue
            co_await ConnectOnce(round);
            // 统一收尾：无论本轮是参数变更、握手失败、连接失败、订阅失败还是收包中断，
            // 都在这里释放 active_client 并按需退避。旧实现把收尾放在 ConnectOnce 末尾，
            // 导致握手/连接失败提前 co_return 时跳过清理与退避，形成忙等重连。
            co_await CleanupAndBackoff(round);
        }
        // 循环结束（收到 stop）：复位状态并记录
        connection_state.store(ConnectionState::Idle, std::memory_order_release);
        // 协程正常返回
        SPDLOG_INFO("MQTT运行循环已退出");
    }


    /**
     * @brief 完成一轮「取参数快照 → 建连接 → 收包 → 断开 → 清理」。
     * @note 思路：原 run() 的循环体原样提取。所有 continue 改为 co_return（同样跳过清理与退避）；只有正常走完整轮或落入 catch 时才会调用 CleanupAndBackoff。
     */
    boost::asio::awaitable<void> MqttClient::ConnectOnce(RoundContext &round) {
        // 把 round 字段绑定为局部引用，使下面的逻辑与提取前逐句一致。
        // 引用 io_context 的代理，不是 io_context 本身。
        auto &executor = round.executor;
        // 记录本轮 endpoint 修订号快照，用于后续"是否发生变化"的快速比对
        std::uint64_t &endpoint_revision_snapshot = round.endpoint_revision_snapshot;
        // 记录本轮 host_ip，用于后续"是否发生变化"的快速比对
        std::string &host_ip_cloned = round.host_ip_cloned;
        // 记录本轮 port，用于后续"是否发生变化"的快速比对
        std::string &port_cloned = round.port_cloned;
        // 记录本轮 peer，用于后续日志复用
        std::string &peer = round.peer;
        // 记录本轮 client_id，用于后续"是否发生变化"的快速比对
        std::string &client_id_cloned = round.client_id_cloned;
        // 引用当前连接的 client 对象，用于后续操作
        auto &client = round.client;
        // 记录本轮是否需要退避后重连
        bool &need_reconnect = round.need_reconnect;
        // 记录本轮是否等待 client_id 登录
        bool &waiting_for_client_id_logged = round.waiting_for_client_id_logged;
        // 记录本轮 endpoint 修订号快照，用于后续"是否发生变化"的快速比对
        endpoint_revision_snapshot = endpoint_revision.load(std::memory_order_acquire);
        // 加锁拷贝配置，避免持锁跨越 co_await
        {
            std::lock_guard<std::mutex> lock(endpoint_mutex);
            host_ip_cloned = host_ip;
            port_cloned = port;
        }
        // 预拼一次，后续日志复用
        peer = host_ip_cloned + ":" + port_cloned;
        // 按引用捕获快照，调用开销仅一次原子读
        const auto is_endpoint_updated = [&]() {
            return endpoint_revision.load(std::memory_order_acquire) != endpoint_revision_snapshot;
        };
        // 本轮是否需要退避后重连
        need_reconnect = false;
        // 包住整轮"握手-连接-订阅-收包"，任何系统错误都转为重连
        try {
            // 尚未配置服务端地址
            if (host_ip_cloned.empty() || port_cloned.empty()) {
                connection_state.store(ConnectionState::Idle, std::memory_order_release);
                SPDLOG_WARN("MQTT服务端地址为空，等待后重试");
                // 100ms 轮询间隔
                boost::asio::steady_timer timer(executor, std::chrono::milliseconds(100));
                co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 原 continue：回到 run() 的 while 顶部重新取配置
                co_return;
            }

            // 每次连接都创建新的 client 对象
            // 共享指针：便于 publish() 跨协程保活
            client = std::make_shared<MqttAsyncClient>(executor);
            // 心跳无响应超过 5s 即判定链路断开
            client->set_pingresp_recv_timeout(mqtt_operation_timeout);
            // 发布"当前活动连接"给其它线程使用
            {
                std::lock_guard<std::mutex> lock(client_mutex);
                // publish() 据此发送
                active_client = client;
            }

            // 清除上一轮的"ID 已更新"标记
            is_client_id_updated.store(false, std::memory_order_relaxed);
            // 加锁读取 client_id
            {
                std::lock_guard<std::mutex> lock(client_id_mutex);
                client_id_cloned = client_id;
            }
            // 没有 client_id 就无法 CONNECT
            if (client_id_cloned.empty()) {
                connection_state.store(ConnectionState::Idle, std::memory_order_release);
                // 只在进入等待态时提示一次，避免 10Hz 刷屏
                if (!waiting_for_client_id_logged) {
                    SPDLOG_INFO("MQTT 尚未设置客户端 ID，等待登录（本提示只出现一次）");
                    waiting_for_client_id_logged = true;
                }
                boost::asio::steady_timer timer(executor, std::chrono::milliseconds(100));
                co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 原 continue
                co_return;
            }
            // 已经有 ID：下次再回到等待态时重新提示一次
            waiting_for_client_id_logged = false;
            if (connection_state.load(std::memory_order_acquire) != ConnectionState::Failed) {
                connection_state.store(ConnectionState::Connecting, std::memory_order_release);
            }

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {
                SPDLOG_DEBUG("MQTT参数在连接前已更新，跳过本次连接 peer={}", peer);
                // 原 continue：丢弃刚创建的 client，用新参数重建
                co_return;
            }

            // 底层网络协议握手
            SPDLOG_INFO("MQTT开始底层网络协议握手 peer={} client_id={}", peer, client_id_cloned);
            auto [handshake_ec] = co_await client->async_underlying_handshake(
                    host_ip_cloned, port_cloned,
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            if (handshake_ec) {
                SPDLOG_WARN("MQTT底层握手失败 peer={} code={} message={}",
                            peer, static_cast<long long>(handshake_ec.value()), handshake_ec.message());
                if (is_running.load(std::memory_order_relaxed)) {
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);
                }
                round.failure_reason = "handshake: " + handshake_ec.message();
                need_reconnect = true;
                // 原 continue（收尾统一由 run() 调用 CleanupAndBackoff）
                co_return;
            }
            SPDLOG_INFO("MQTT底层网络协议握手成功 peer={} client_id={}", peer, client_id_cloned);

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {
                SPDLOG_INFO("MQTT握手完成后检测到参数变更，关闭当前连接 peer={}", peer);
                // 先断开连接，再关闭 socket
                // async_close 是非同步阻塞的，不会阻塞当前协程
                // boost::asio::use_awaitable 是为了返回 awaitable<void> 类型的 awaitable 对象
                // 而不是 void 类型的返回值
                // 这样才能在 co_await 后面继续执行后续代码
                // 而不是阻塞等待 close 操作完成
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 原 continue
                co_return;
            }

            // 发送连接请求并接收回复
            SPDLOG_INFO("MQTT开始连接 peer={} client_id={}", peer, client_id_cloned);
            auto [start_ec, connack_opt] = co_await client->async_start(
                    async_mqtt::v3_1_1::connect_packet{
                            // clean_session
                            true,
                            mqtt_keep_alive_seconds,
                            std::move(client_id_cloned)},
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            if (start_ec) {
                SPDLOG_WARN("MQTT连接失败 peer={} code={} message={}",
                            peer, static_cast<long long>(start_ec.value()), start_ec.message());
                if (is_running.load(std::memory_order_relaxed)) {
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);
                }
                round.failure_reason = "connect: " + start_ec.message();
                need_reconnect = true;
                // 原 continue
                co_return;
            }
            SPDLOG_INFO("MQTT连接成功 peer={}", peer);

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {
                SPDLOG_INFO("MQTT连接后检测到参数变更，主动断开 peer={}", peer);
                //async_disconnect 是非同步阻塞的，不会阻塞当前协程;作用是发送 DISCONNECT 报文，等待服务器响应
                co_await client->async_disconnect(async_mqtt::v3_1_1::disconnect_packet{},
                                                  boost::asio::as_tuple(boost::asio::use_awaitable));
                // async_close 是非同步阻塞的，不会阻塞当前协程;作用是关闭 socket 连接
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 原 continue
                co_return;
            }

            // 订阅：清单从 MQTT 分发表派生，避免与分发表各维护一份
            SPDLOG_INFO("MQTT开始订阅话题 peer={}", peer);
            const auto topics = RoboGo::mqtt::AllTopics();
            std::vector<async_mqtt::topic_subopts> sub_entry;
            sub_entry.reserve(topics.size());
            const auto subscribe_qos = subscribe_qos1_ ? async_mqtt::qos::at_least_once
                                                       : async_mqtt::qos::at_most_once;
            for (const auto &entry : topics) {
                sub_entry.emplace_back(std::string(entry.topic), subscribe_qos);
            }
            SPDLOG_INFO("MQTT订阅话题数={} requested_qos={}", sub_entry.size(), subscribe_qos1_ ? 1 : 0);
            const auto subscribe_packet_id = client->acquire_unique_packet_id();
            if (!subscribe_packet_id.has_value()) {
                SPDLOG_WARN("MQTT订阅失败：无可用报文ID peer={}", peer);
                need_reconnect = true;
                // 原 continue
                co_return;
            }
            auto [subscribe_ec, suback_opt] = co_await client->async_subscribe(
                    async_mqtt::v3_1_1::subscribe_packet{
                            *subscribe_packet_id,
                            async_mqtt::force_move(sub_entry)},
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            if (subscribe_ec) {
                SPDLOG_WARN("MQTT订阅失败 peer={} code={} message={}",
                            peer, static_cast<long long>(subscribe_ec.value()), subscribe_ec.message());
                if (is_running.load(std::memory_order_relaxed)) {
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);
                }
                round.failure_reason = "subscribe: " + subscribe_ec.message();
                need_reconnect = true;
                // 原 continue
                co_return;
            }
            // 没有 SUBACK 就不能认为订阅生效
            if (!suback_opt.has_value()) {
                SPDLOG_WARN("MQTT订阅未收到SUBACK peer={}", peer);
                connection_state.store(ConnectionState::Failed, std::memory_order_release);
                round.failure_reason = "subscribe: missing SUBACK";
                need_reconnect = true;
                co_return;
            }

            // 逐 topic 解析 SUBACK：只有返回码为 success_* 才算订阅成功。
            // 旧实现无论 broker 返回什么都打印固定的 topic_count=23，会把失败掩盖成成功。
            const auto &entries = suback_opt->entries();
            std::vector<TopicSubscription> status;
            status.reserve(topics.size());
            std::size_t failed_count = 0;
            std::size_t granted_qos1 = 0;
            for (std::size_t i = 0; i < topics.size(); ++i) {
                TopicSubscription item;
                item.topic = std::string(topics[i].topic);
                if (i < entries.size()) {
                    switch (entries[i]) {
                        case async_mqtt::suback_return_code::success_maximum_qos_0:
                            item.ok = true;
                            item.granted_qos = 0;
                            break;
                        case async_mqtt::suback_return_code::success_maximum_qos_1:
                            item.ok = true;
                            item.granted_qos = 1;
                            ++granted_qos1;
                            break;
                        case async_mqtt::suback_return_code::success_maximum_qos_2:
                            item.ok = true;
                            item.granted_qos = 2;
                            ++granted_qos1;
                            break;
                        case async_mqtt::suback_return_code::failure:
                            break;
                    }
                }
                if (!item.ok) {
                    ++failed_count;
                    SPDLOG_WARN("MQTT订阅被拒绝 topic={} peer={}", item.topic, peer);
                }
                status.push_back(std::move(item));
            }
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);
                subscription_status_ = status;
            }
            SPDLOG_INFO("MQTT SUBACK 结果 peer={} ok={} failed={} granted_qos1={}",
                        peer, status.size() - failed_count, failed_count, granted_qos1);
            if (subscribe_qos1_ && granted_qos1 == 0 && !status.empty()) {
                // broker 可以降级授予：请求 QoS1 但全部授予 QoS0 时，下行仍是「至多一次」。
                // 不当作失败（部分裁判系统实现如此），但必须明示，避免误以为已有 QoS1 保障。
                SPDLOG_WARN("MQTT broker 将全部订阅降级为 QoS0，下行不保证至少一次 peer={}", peer);
            }
            // 任一下行话题没订上，界面会静默缺数据，按失败重连
            if (failed_count > 0) {
                connection_state.store(ConnectionState::Failed, std::memory_order_release);
                round.failure_reason = "SUBACK rejected " + std::to_string(failed_count) + " topic(s)";
                need_reconnect = true;
                co_return;
            }

            // 订阅成功：复位退避计数并记录为已连接。
            round.consecutive_failures = 0;
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);
                reconnect_status_.consecutive_failures = 0;
                reconnect_status_.next_retry_ms = 0;
            }
            // publish() 从这一刻起才真正发送
            connection_state.store(ConnectionState::Connected, std::memory_order_release);

            // 订阅后检测到参数变更，主动断开连接
            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {
                connection_state.store(ConnectionState::Connecting, std::memory_order_release);
                SPDLOG_INFO("MQTT订阅后检测到参数变更，主动断开 peer={}", peer);
                co_await client->async_disconnect(async_mqtt::v3_1_1::disconnect_packet{},
                                                  boost::asio::as_tuple(boost::asio::use_awaitable));
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 原 continue
                co_return;
            }

            // 接收信息：内层收包循环整体提取到 ReceiveLoop
            co_await ReceiveLoop(round);

            // 发送断开连接请求（同样用 as_tuple：断线后 DISCONNECT 必然失败，不能让异常再走展开路径）
            SPDLOG_INFO("MQTT开始主动断开连接 peer={}", peer);
            {
                auto [disconnect_ec] = co_await client->async_disconnect(
                        async_mqtt::v3_1_1::disconnect_packet{},
                        boost::asio::as_tuple(boost::asio::use_awaitable));
                // 对端已断开时这里几乎必然失败，属正常现象
                if (disconnect_ec) {
                    SPDLOG_DEBUG("MQTT发送DISCONNECT失败(通常对端已断开) peer={} code={}",
                                 peer, static_cast<long long>(disconnect_ec.value()));
                } else {
                    SPDLOG_INFO("MQTT断开连接成功 peer={}", peer);
                }
            }
            // async_close 的完成签名没有 error_code，因此不取返回值
            co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));

        // 网络/协议层异常(含超时 timed_out)
        } catch (const boost::system::system_error &error) {
            SPDLOG_ERROR("MQTT运行异常 peer={} code={} message={}",
                         peer, static_cast<long long>(error.code().value()), error.code().message());
            if (is_running.load(std::memory_order_relaxed)) {
                connection_state.store(ConnectionState::Failed, std::memory_order_release);
            }
            need_reconnect = true;
            round.failure_reason = "exception: " + error.code().message();
        // 其它标准异常(如内存分配失败)
        } catch (const std::exception &error) {
            SPDLOG_ERROR("MQTT运行异常 peer={} message={}", peer, error.what());
            if (is_running.load(std::memory_order_relaxed)) {
                connection_state.store(ConnectionState::Failed, std::memory_order_release);
            }
            need_reconnect = true;
            round.failure_reason = std::string("exception: ") + error.what();
        }

        // 收尾统一由 run() 在 ConnectOnce 返回后执行，保证所有提前 co_return 的失败路径
        // 也会释放 active_client 并进入退避，不会形成忙等重连。
        co_return;
    }

    /**
     * @brief 持续接收下行报文，直到停止、client_id 变更或 endpoint 变更。
     * @note 说明：原 run() 的内层 while 原样搬来；break 只退出本循环，回到 ConnectOnce 继续断开。
     */
    boost::asio::awaitable<void> MqttClient::ReceiveLoop(RoundContext &round) {
        std::string &peer = round.peer;
        auto &client = round.client;
        bool &need_reconnect = round.need_reconnect;

        while (is_running.load(std::memory_order_relaxed)
               && !is_client_id_updated.load(std::memory_order_relaxed)
               && !EndpointChangedSince(round.endpoint_revision_snapshot)) {
            // 关键：这里用 as_tuple 而不是 use_awaitable。
            // 链路断开时 use_awaitable 会抛 boost::system::system_error，
            // 异常栈展开会让断线处理变复杂；改用 as_tuple 后错误码直接作为返回值，
            // 全程不产生异常，断线可以平滑走到重连。
            auto [recv_ec, pv_opt] = co_await client->async_recv(
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            // 收包失败：对端关闭 / 连接被复位 / 心跳超时
            if (recv_ec) {
                SPDLOG_WARN("MQTT收包中断 peer={} code={} message={}",
                            peer, static_cast<long long>(recv_ec.value()), recv_ec.message());
                if (is_running.load(std::memory_order_relaxed)) {
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);
                }
                need_reconnect = true;
                round.failure_reason = "recv: " + recv_ec.message();
                break;
            }
            // 没有错误码但没有报文：对端已正常关闭连接
            if (!pv_opt.has_value()) {
                SPDLOG_INFO("MQTT连接已被对端关闭 peer={}", peer);
                if (is_running.load(std::memory_order_relaxed)) {
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);
                }
                need_reconnect = true;
                round.failure_reason = "recv: peer closed";
                break;
            }
            // 有报文才分发
            {
                pv_opt->visit(
                        async_mqtt::overload{
                                // 发布报文
                                [this, &peer](async_mqtt::v3_1_1::publish_packet const &p) {
                                    const std::string topic = p.topic();
                                    const std::string payload = p.payload();
                                    RoboGo::logging::log_network_payload("mqtt", "rx", topic, payload, peer);
                                    // 此回调在 IO 线程执行，必须快速返回
                                    on_receive_message(topic, payload);
                                },
                                // 发布确认（PUBACK）：QoS1 上行被 broker 收下后的回执，不是订阅确认
                                [&]([[maybe_unused]] async_mqtt::v3_1_1::puback_packet const &packet) {
                                    SPDLOG_DEBUG("收到MQTT PUBACK peer={} packet_id={}", peer, packet.packet_id());
                                },
                                // 其他非业务报文，如心跳、订阅确认等
                                [&](auto const &) {
                                    SPDLOG_TRACE("收到非业务MQTT数据包 peer={}", peer);
                                }});
            }
        }
        co_return;
    }

    /**
     * @brief 清理本轮活动连接，并在出错时按有上限的指数退避等待。
     * @note 由 run() 在每一轮 ConnectOnce 返回后统一调用；成功订阅时计数已在 ConnectOnce 复位。
     */
    boost::asio::awaitable<void> MqttClient::CleanupAndBackoff(RoundContext &round) {
        std::string &peer = round.peer;
        // 清理本轮活动连接，必须先把共享指针置空
        {
            std::lock_guard<std::mutex> lock(client_mutex);
            // 若 publish() 已取走副本，则等其发送完再真正析构
            active_client.reset();
        }
        SPDLOG_DEBUG("MQTT活动连接已清理 peer={}", peer);

        // 仅在出错时退避，正常参数变更无需等待
        if (round.need_reconnect) {
            ++round.consecutive_failures;
            const auto delay = RoboGo::io::ComputeReconnectDelay(round.consecutive_failures);
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);
                reconnect_status_.consecutive_failures = round.consecutive_failures;
                reconnect_status_.next_retry_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(delay).count();
                reconnect_status_.last_disconnect_reason = round.failure_reason;
            }
            SPDLOG_WARN("MQTT将在{}ms后尝试重连 peer={} failures={} reason={}",
                        std::chrono::duration_cast<std::chrono::milliseconds>(delay).count(),
                        peer, round.consecutive_failures, round.failure_reason);
            boost::asio::steady_timer timer(round.executor, delay);
            auto [error_code] = co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
            // 定时器被取消(如 io_context 停止)
            if (error_code) {
                SPDLOG_ERROR("MQTT重连等待失败 peer={} message={}", peer, error_code.message());
            }
        }
        co_return;
    }

    /**
     * @brief 返回最近一次 SUBACK 的逐 topic 结果（线程安全副本）。
     */

}  // namespace RoboGo::io
