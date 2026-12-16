// mqtt_client_session.cpp：MQTT 连接协程——连接、订阅、收包循环与退避重连。
//
// 从 mqtt_client.cpp 拆出。异步模型：所有网络操作均为 async_mqtt 的 awaitable，
// 跑在共用的 Boost.Asio io_context 上；run() 以 detached 协程常驻，
// 内部「连接→订阅→recv 循环→异常重连」，并通过原子修订号(endpoint_revision)
// 与标志(is_client_id_updated)感知主线程的参数变更并重建连接。
// 主线程只通过互斥锁/原子量交接配置；业务下行回调在 IO 协程恢复路径同步执行，
// 回调阻塞会推迟后续收包。run() 是捕获 this 的 detached 协程，stop() 只置标志，
// 不主动取消 recv 或退避定时器；对象析构前必须停止 io_context 并确认协程退出。
// 每轮 ConnectOnce 后必调 CleanupAndBackoff；round.client 仍持有连接到下一轮，
// active_client.reset() 不是同步 close，发布协程的 shared_ptr 也会延长对象寿命。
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
            // 执行一整轮；内部 co_return 只结束 ConnectOnce，随后仍会执行统一清理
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
     * @note 所有提前返回都是结束本轮的 co_return；run() 随后仍统一调用
     *       CleanupAndBackoff。只有 need_reconnect=true 的失败路径才等待退避，
     *       参数变更、空 ID 和空地址等提前返回不会进入错误退避。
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
            std::lock_guard<std::mutex> lock(endpoint_mutex);  // 与主线程更新 endpoint 互斥。
            host_ip_cloned = host_ip;  // 复制本轮 host，避免持锁跨协程等待。
            port_cloned = port;  // 复制本轮 port。
        }
        // 预拼一次，后续日志复用
        peer = host_ip_cloned + ":" + port_cloned;
        // 按引用捕获快照，调用开销仅一次原子读
        const auto is_endpoint_updated = [&]() {
            return endpoint_revision.load(std::memory_order_acquire) != endpoint_revision_snapshot;  // 读取当前地址代际并与本轮快照比较。
        };
        // 本轮是否需要退避后重连
        need_reconnect = false;
        // 包住整轮"握手-连接-订阅-收包"，任何系统错误都转为重连
        try {
            // 尚未配置服务端地址
            if (host_ip_cloned.empty() || port_cloned.empty()) {
                connection_state.store(ConnectionState::Idle, std::memory_order_release);  // 地址不可用，对外显示 Idle。
                SPDLOG_WARN("MQTT服务端地址为空，等待后重试");  // 记录空地址警告。
                // 100ms 轮询间隔
                boost::asio::steady_timer timer(executor, std::chrono::milliseconds(100));
                co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));  // 等待 100ms 后重新读取配置。
                // 结束本轮；run() 清理后回到 while 顶部重新取配置
                co_return;
            }

            // 每次连接都创建新的 client 对象
            // 共享指针：便于 publish() 跨协程保活
            client = std::make_shared<MqttAsyncClient>(executor);
            // 心跳无响应超过 5s 即判定链路断开
            client->set_pingresp_recv_timeout(mqtt_operation_timeout);
            // 发布"当前活动连接"给其它线程使用
            {
                std::lock_guard<std::mutex> lock(client_mutex);  // 锁定活动连接发布区。
                // publish() 据此发送
                active_client = client;
            }

            // 清除上一轮的"ID 已更新"标记
            is_client_id_updated.store(false, std::memory_order_relaxed);
            // 加锁读取 client_id
            {
                std::lock_guard<std::mutex> lock(client_id_mutex);  // 与 set_client_id 的写入互斥。
                client_id_cloned = client_id;  // 复制本轮 ID。
            }
            // 没有 client_id 就无法 CONNECT
            if (client_id_cloned.empty()) {
                connection_state.store(ConnectionState::Idle, std::memory_order_release);  // 空 ID 时显示 Idle。
                // 只在进入等待态时提示一次，避免 10Hz 刷屏
                if (!waiting_for_client_id_logged) {
                    SPDLOG_INFO("MQTT 尚未设置客户端 ID，等待登录（本提示只出现一次）");  // 仅首次进入等待时记录提示。
                    waiting_for_client_id_logged = true;  // 标记提示已打印，后续轮次去重。
                }
                boost::asio::steady_timer timer(executor, std::chrono::milliseconds(100));  // 空 ID 轮询定时器。
                co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));  // 等待 100ms；错误码未单独检查。
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }
            // 已经有 ID：下次再回到等待态时重新提示一次
            waiting_for_client_id_logged = false;
            if (connection_state.load(std::memory_order_acquire) != ConnectionState::Failed) {  // 失败重连保留 Failed，其他状态转为 Connecting。
                connection_state.store(ConnectionState::Connecting, std::memory_order_release);  // 发布 Connecting 状态。
            }

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {  // TCP 握手前检查 ID/endpoint 是否更新。
                SPDLOG_DEBUG("MQTT参数在连接前已更新，跳过本次连接 peer={}", peer);  // 记录跳过旧参数连接。
                // 结束本轮并丢弃旧参数连接，随后由 run() 用新参数重建
                co_return;
            }

            // 底层网络协议握手
            SPDLOG_INFO("MQTT开始底层网络协议握手 peer={} client_id={}", peer, client_id_cloned);
            auto [handshake_ec] = co_await client->async_underlying_handshake(  // 开始等待底层 TCP/传输握手。
                    host_ip_cloned, port_cloned,  // 传入本轮主机和端口快照。
                    boost::asio::as_tuple(boost::asio::use_awaitable));  // 以 tuple 返回错误码，不抛异常。
            if (handshake_ec) {  // 握手失败分支。
                SPDLOG_WARN("MQTT底层握手失败 peer={} code={} message={}",  // 记录握手失败日志。
                            peer, static_cast<long long>(handshake_ec.value()), handshake_ec.message());  // 错误码数值与文本。
                if (is_running.load(std::memory_order_relaxed)) {  // 停止后保留 Idle，不覆盖为 Failed。
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 非停止状态发布 Failed。
                }
                round.failure_reason = "handshake: " + handshake_ec.message();  // 保存握手失败原因。
                need_reconnect = true;  // 要求清理后指数退避。
                // 结束本轮；run() 仍会调用 CleanupAndBackoff，并按 need_reconnect 退避
                co_return;
            }
            SPDLOG_INFO("MQTT底层网络协议握手成功 peer={} client_id={}", peer, client_id_cloned);  // 底层握手成功，但尚未 MQTT CONNECT。

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {  // 握手后再次检查参数代际。
                SPDLOG_INFO("MQTT握手完成后检测到参数变更，关闭当前连接 peer={}", peer);  // 记录因参数变化关闭旧连接。
                // 参数已变化，不再继续使用旧连接。
                // async_close 异步关闭 socket；co_await 会挂起当前协程直到操作完成，
                // 但不会阻塞 IO 线程；as_tuple 将完成错误作为返回值而非抛出。
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }

            // 发送连接请求并接收回复
            SPDLOG_INFO("MQTT开始连接 peer={} client_id={}", peer, client_id_cloned);
            auto [start_ec, connack_opt] = co_await client->async_start(  // 开始 MQTT CONNECT 并等待 CONNACK。
                    async_mqtt::v3_1_1::connect_packet{  // 构造 MQTT 3.1.1 CONNECT 报文。
                            // clean_session
                            true,
                            mqtt_keep_alive_seconds,  // keep-alive 秒数。
                            std::move(client_id_cloned)},  // 把本轮 ID 移动进报文。
                    boost::asio::as_tuple(boost::asio::use_awaitable));  // 错误码和可选 CONNACK 以 tuple 返回。
            if (start_ec) {  // CONNECT 调用失败。
                SPDLOG_WARN("MQTT连接失败 peer={} code={} message={}",  // 记录连接失败日志。
                            peer, static_cast<long long>(start_ec.value()), start_ec.message());  // 对端、错误码和错误文本。
                if (is_running.load(std::memory_order_relaxed)) {  // 停止后不覆盖 Idle。
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
                }
                round.failure_reason = "connect: " + start_ec.message();  // 保存 CONNECT 失败原因。
                need_reconnect = true;  // 标记需要退避重连。
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }
            SPDLOG_INFO("MQTT连接成功 peer={}", peer);  // 无 start_ec 即记录连接成功；未检查 connack_opt 内容。

            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {  // CONNECT 后检查参数是否变化。
                SPDLOG_INFO("MQTT连接后检测到参数变更，主动断开 peer={}", peer);  // 记录主动断开原因。
                // async_disconnect 异步发送 DISCONNECT；co_await 等待发送操作完成，MQTT 没有对应的 DISCONNECT 响应报文
                co_await client->async_disconnect(async_mqtt::v3_1_1::disconnect_packet{},
                                                  boost::asio::as_tuple(boost::asio::use_awaitable));  // 等待 CLOSE 完成并忽略返回错误。
                // async_close 异步关闭 socket；co_await 等待关闭完成，但不会阻塞 IO 线程
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }

            // 订阅：清单从 MQTT 分发表派生，避免与分发表各维护一份
            SPDLOG_INFO("MQTT开始订阅话题 peer={}", peer);
            const auto topics = RoboGo::mqtt::AllTopics();  // 从路由表取得全部订阅 topic。
            std::vector<async_mqtt::topic_subopts> sub_entry;  // 构造 SUBSCRIBE 的 topic/QoS 列表。
            sub_entry.reserve(topics.size());  // 预留与 topic 数相同的容量。
            const auto subscribe_qos = subscribe_qos1_ ? async_mqtt::qos::at_least_once  // 默认请求 QoS1。
                                                       : async_mqtt::qos::at_most_once;  // 配置为 QoS0 时请求 at_most_once。
            for (const auto &entry : topics) {  // 逐个转换订阅项。
                sub_entry.emplace_back(std::string(entry.topic), subscribe_qos);  // topic 视图转字符串并加入请求列表。
            }
            SPDLOG_INFO("MQTT订阅话题数={} requested_qos={}", sub_entry.size(), subscribe_qos1_ ? 1 : 0);  // 记录请求 topic 数和 QoS。
            const auto subscribe_packet_id = client->acquire_unique_packet_id();  // 申请 SUBSCRIBE 报文 ID。
            if (!subscribe_packet_id.has_value()) {  // 无可用 ID，不能发送 SUBSCRIBE。
                SPDLOG_WARN("MQTT订阅失败：无可用报文ID peer={}", peer);  // 记录 ID 耗尽/会话未就绪。
                need_reconnect = true;  // 标记失败退避；此分支不写 failure_reason。
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }
            auto [subscribe_ec, suback_opt] = co_await client->async_subscribe(  // 发送包含全部 topic 的 SUBSCRIBE 并等待 SUBACK。
                    async_mqtt::v3_1_1::subscribe_packet{  // 构造 SUBSCRIBE 报文。
                            *subscribe_packet_id,
                            async_mqtt::force_move(sub_entry)},  // 移动 topic/QoS 列表。
                    boost::asio::as_tuple(boost::asio::use_awaitable));  // 以 tuple 返回错误码和可选 SUBACK。
            if (subscribe_ec) {  // SUBSCRIBE 调用失败。
                SPDLOG_WARN("MQTT订阅失败 peer={} code={} message={}",  // 记录订阅失败日志。
                            peer, static_cast<long long>(subscribe_ec.value()), subscribe_ec.message());  // 对端、错误码和文本。
                if (is_running.load(std::memory_order_relaxed)) {  // 停止后保留 Idle。
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
                }
                round.failure_reason = "subscribe: " + subscribe_ec.message();  // 保存订阅失败原因。
                need_reconnect = true;  // 标记退避重连。
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }
            // 没有 SUBACK 就不能认为订阅生效
            if (!suback_opt.has_value()) {
                SPDLOG_WARN("MQTT订阅未收到SUBACK peer={}", peer);  // 无 SUBACK optional，不能认定订阅生效。
                connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 该分支直接发布 Failed。
                round.failure_reason = "subscribe: missing SUBACK";  // 记录缺少 SUBACK 的原因。
                need_reconnect = true;  // 标记需要退避。
                co_return;  // 结束本轮并交给统一清理。
            }

            // 逐 topic 解析 SUBACK：只有返回码为 success_* 才算订阅成功。
            // 旧实现无论 broker 返回什么都打印固定的 topic_count=23，会把失败掩盖成成功。
            const auto &entries = suback_opt->entries();
            std::vector<TopicSubscription> status;  // 创建本轮逐 topic 状态表。
            status.reserve(topics.size());  // 按请求数预留容量。
            std::size_t failed_count = 0;  // 被拒绝或缺少确认的 topic 数。
            std::size_t granted_qos1 = 0;  // 授予 QoS1/2 的计数，变量名包含 QoS2。
            for (std::size_t i = 0; i < topics.size(); ++i) {  // 按请求清单顺序处理。
                TopicSubscription item;  // 单项默认 ok=false、qos=-1。
                item.topic = std::string(topics[i].topic);  // 保存第 i 个 topic 名称。
                if (i < entries.size()) {  // 仅在 SUBACK 存在第 i 项时解析。
                    switch (entries[i]) {  // 解析该 topic 的返回码。
                        case async_mqtt::suback_return_code::success_maximum_qos_0:  // 接受且最大 QoS0。
                            item.ok = true;  // 标记订阅成功。
                            item.granted_qos = 0;  // 记录实际授予 QoS0。
                            break;  // 结束该返回码分支。
                        case async_mqtt::suback_return_code::success_maximum_qos_1:  // 接受且最大 QoS1。
                            item.ok = true;  // 标记成功。
                            item.granted_qos = 1;  // 记录授予 QoS1。
                            ++granted_qos1;  // 增加高于 QoS0 的授予计数。
                            break;  // 结束分支。
                        case async_mqtt::suback_return_code::success_maximum_qos_2:  // 接受且最大 QoS2。
                            item.ok = true;  // 标记成功。
                            item.granted_qos = 2;  // 记录授予 QoS2。
                            ++granted_qos1;  // QoS2 也计入该计数。
                            break;  // 结束分支。
                        case async_mqtt::suback_return_code::failure:  // broker 明确拒绝。
                            break;  // 保留默认失败状态并结束 switch。
                    }
                }
                if (!item.ok) {  // 任何未成功确认都计入失败。
                    ++failed_count;  // 失败数加一。
                    SPDLOG_WARN("MQTT订阅被拒绝 topic={} peer={}", item.topic, peer);  // 记录被拒绝的具体 topic。
                }
                status.push_back(std::move(item));  // 移动单项到结果表。
            }
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);  // 锁定订阅诊断快照。
                subscription_status_ = status;  // 整表替换为本次 SUBACK 结果。
            }
            SPDLOG_INFO("MQTT SUBACK 结果 peer={} ok={} failed={} granted_qos1={}",  // 记录成功、失败和 QoS1/2 汇总。
                        peer, status.size() - failed_count, failed_count, granted_qos1);  // 日志参数：成功数、失败数、授予数。
            if (subscribe_qos1_ && granted_qos1 == 0 && !status.empty()) {  // 请求 QoS1 但没有任何 topic 获得 QoS1/2。
                // broker 可以降级授予：请求 QoS1 但全部授予 QoS0 时，下行仍是「至多一次」。
                // 不当作失败（部分裁判系统实现如此），但必须明示，避免误以为已有 QoS1 保障。
                SPDLOG_WARN("MQTT broker 将全部订阅降级为 QoS0，下行不保证至少一次 peer={}", peer);
            }
            // 任一下行话题没订上，界面会静默缺数据，按失败重连
            if (failed_count > 0) {
                connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 有 topic 失败，对外显示 Failed。
                round.failure_reason = "SUBACK rejected " + std::to_string(failed_count) + " topic(s)";  // 记录失败 topic 数。
                need_reconnect = true;  // 需要退避后重新订阅。
                co_return;  // 提前结束本轮。
            }

            // 订阅成功：复位退避计数并记录为已连接。
            round.consecutive_failures = 0;
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);  // 锁定重连诊断。
                reconnect_status_.consecutive_failures = 0;  // 连续失败计数清零。
                reconnect_status_.next_retry_ms = 0;  // 下次重试时长清零。
            }
            // publish() 从这一刻起才真正发送
            connection_state.store(ConnectionState::Connected, std::memory_order_release);

            // 订阅后检测到参数变更，主动断开连接
            if (is_client_id_updated.load(std::memory_order_relaxed) || is_endpoint_updated()) {
                connection_state.store(ConnectionState::Connecting, std::memory_order_release);  // 参数变化后以 Connecting 展示新一轮。
                SPDLOG_INFO("MQTT订阅后检测到参数变更，主动断开 peer={}", peer);  // 记录订阅后重建。
                co_await client->async_disconnect(async_mqtt::v3_1_1::disconnect_packet{},  // 尽力发送 DISCONNECT。
                                                  boost::asio::as_tuple(boost::asio::use_awaitable));  // 等待完成并忽略错误。
                co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));  // 关闭 socket 并等待完成。
                // 结束本轮并返回 run()，随后统一清理；是否退避由 need_reconnect 决定
                co_return;
            }

            // 接收信息：内层收包循环整体提取到 ReceiveLoop
            co_await ReceiveLoop(round);

            // 发送断开连接请求（同样用 as_tuple：断线后 DISCONNECT 必然失败，不能让异常再走展开路径）
            SPDLOG_INFO("MQTT开始主动断开连接 peer={}", peer);
            {
                auto [disconnect_ec] = co_await client->async_disconnect(  // 接收结束后发送 DISCONNECT。
                        async_mqtt::v3_1_1::disconnect_packet{},  // 构造空 DISCONNECT 报文。
                        boost::asio::as_tuple(boost::asio::use_awaitable));  // 以 tuple 等待并忽略异常式失败。
                // 对端已断开时这里几乎必然失败，属正常现象
                if (disconnect_ec) {
                    SPDLOG_DEBUG("MQTT发送DISCONNECT失败(通常对端已断开) peer={} code={}",  // DISCONNECT 失败通常表示对端已断开。
                                 peer, static_cast<long long>(disconnect_ec.value()));  // 只记录 DEBUG 错误码。
                } else {  // 发送成功分支。
                    SPDLOG_INFO("MQTT断开连接成功 peer={}", peer);  // 记录正常断开。
                }
            }
            // async_close 的完成签名没有 error_code，因此不取返回值
            co_await client->async_close(boost::asio::as_tuple(boost::asio::use_awaitable));

        // 网络/协议层异常(含超时 timed_out)
        } catch (const boost::system::system_error &error) {
            SPDLOG_ERROR("MQTT运行异常 peer={} code={} message={}",  // 系统异常统一记录。
                         peer, static_cast<long long>(error.code().value()), error.code().message());  // 输出对端、错误码和文本。
            if (is_running.load(std::memory_order_relaxed)) {  // 停止后不覆盖 Idle。
                connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
            }
            need_reconnect = true;  // 异常后需要退避。
            round.failure_reason = "exception: " + error.code().message();  // 保存系统异常原因。
        // 其它标准异常(如内存分配失败)
        } catch (const std::exception &error) {
            SPDLOG_ERROR("MQTT运行异常 peer={} message={}", peer, error.what());  // 记录其他 std::exception。
            if (is_running.load(std::memory_order_relaxed)) {  // 停止后不覆盖 Idle。
                connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
            }
            need_reconnect = true;  // 异常后需要退避。
            round.failure_reason = std::string("exception: ") + error.what();  // 保存标准异常文本。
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
        std::string &peer = round.peer;  // 绑定本轮 peer 日志串。
        auto &client = round.client;  // 绑定本轮连接引用。
        bool &need_reconnect = round.need_reconnect;  // 绑定失败退避标志。

        while (is_running.load(std::memory_order_relaxed)  // 仅在运行且无参数更新时继续接收。
               && !is_client_id_updated.load(std::memory_order_relaxed)  // client_id 更新则退出内层循环。
               && !EndpointChangedSince(round.endpoint_revision_snapshot)) {  // endpoint 代际变化也退出。
            // 关键：这里用 as_tuple 而不是 use_awaitable。
            // 链路断开时 use_awaitable 会抛 boost::system::system_error，
            // 异常栈展开会让断线处理变复杂；改用 as_tuple 后错误码直接作为返回值，
            // 全程不产生异常，断线可以平滑走到重连。
            auto [recv_ec, pv_opt] = co_await client->async_recv(
                    boost::asio::as_tuple(boost::asio::use_awaitable));  // as_tuple 返回接收错误和可选报文。
            // 收包失败：对端关闭 / 连接被复位 / 心跳超时
            if (recv_ec) {
                SPDLOG_WARN("MQTT收包中断 peer={} code={} message={}",  // 记录收包中断。
                            peer, static_cast<long long>(recv_ec.value()), recv_ec.message());  // 对端、错误码和文本。
                if (is_running.load(std::memory_order_relaxed)) {  // 停止后保留 Idle。
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
                }
                need_reconnect = true;  // 需要退避重连。
                round.failure_reason = "recv: " + recv_ec.message();  // 保存接收错误原因。
                break;  // 退出接收循环。
            }
            // 没有错误码但没有报文：对端已正常关闭连接
            if (!pv_opt.has_value()) {
                SPDLOG_INFO("MQTT连接已被对端关闭 peer={}", peer);  // 记录对端正常关闭。
                if (is_running.load(std::memory_order_relaxed)) {  // 停止后保留 Idle。
                    connection_state.store(ConnectionState::Failed, std::memory_order_release);  // 发布 Failed。
                }
                need_reconnect = true;  // 需要重连。
                round.failure_reason = "recv: peer closed";  // 保存对端关闭原因。
                break;  // 退出接收循环。
            }
            // 有报文才分发
            {
                pv_opt->visit(  // 按具体 MQTT 报文类型访问。
                        async_mqtt::overload{  // 配置 PUBLISH/PUBACK/其他报文重载。
                                // 发布报文
                                [this, &peer](async_mqtt::v3_1_1::publish_packet const &p) {
                                    const std::string topic = p.topic();  // 复制本次 PUBLISH 的 topic。
                                    const std::string payload = p.payload();  // 复制 payload，供回调和队列拥有。
                                    RoboGo::logging::log_network_payload("mqtt", "rx", topic, payload, peer);  // 记录下行原始负载。
                                    // 此回调在 IO 线程执行，必须快速返回
                                    on_receive_message(topic, payload);
                                },  // 结束 PUBLISH 处理 lambda。
                                // 发布确认（PUBACK）：QoS1 上行被 broker 收下后的回执，不是订阅确认
                                [&]([[maybe_unused]] async_mqtt::v3_1_1::puback_packet const &packet) {
                                    SPDLOG_DEBUG("收到MQTT PUBACK peer={} packet_id={}", peer, packet.packet_id());  // PUBACK 仅表示上行 QoS1 发布确认。
                                },  // 结束 PUBACK lambda。
                                // 其他非业务报文，如心跳、订阅确认等
                                [&](auto const &) {
                                    SPDLOG_TRACE("收到非业务MQTT数据包 peer={}", peer);  // 心跳等其他报文只记 TRACE。
                                }});  // 结束 visit 与 overload 调用。
            }
        }
        co_return;  // 返回 ConnectOnce。
    }

    /**
     * @brief 清理本轮活动连接，并在出错时按有上限的指数退避等待。
     * @note 由 run() 在每一轮 ConnectOnce 返回后统一调用；成功订阅时计数已在 ConnectOnce 复位。
     */
    boost::asio::awaitable<void> MqttClient::CleanupAndBackoff(RoundContext &round) {
        std::string &peer = round.peer;  // 绑定本轮 peer 供清理日志使用。
        // 清理本轮活动连接，必须先把共享指针置空
        {
            std::lock_guard<std::mutex> lock(client_mutex);  // 锁定活动连接指针。
            // 若 publish() 已取走副本，则等其发送完再真正析构
            active_client.reset();
        }
        SPDLOG_DEBUG("MQTT活动连接已清理 peer={}", peer);  // 记录全局 active_client 已清空；round 仍持有引用。

        // 仅在出错时退避，正常参数变更无需等待
        if (round.need_reconnect) {
            ++round.consecutive_failures;  // 连续失败次数加一。
            const auto delay = RoboGo::io::ComputeReconnectDelay(round.consecutive_failures);  // 计算 100ms 起、上限 5s 的退避。
            {
                std::lock_guard<std::mutex> lock(subscription_mutex);  // 锁定诊断快照。
                reconnect_status_.consecutive_failures = round.consecutive_failures;  // 保存失败次数。
                reconnect_status_.next_retry_ms =  // 写入退避毫秒数字段。
                        std::chrono::duration_cast<std::chrono::milliseconds>(delay).count();  // chrono 转换为毫秒。
                reconnect_status_.last_disconnect_reason = round.failure_reason;  // 保存最近失败原因。
            }
            SPDLOG_WARN("MQTT将在{}ms后尝试重连 peer={} failures={} reason={}",  // 记录将在延迟后重连。
                        std::chrono::duration_cast<std::chrono::milliseconds>(delay).count(),  // 延迟转换为毫秒。
                        peer, round.consecutive_failures, round.failure_reason);  // 日志参数：对端、次数和原因。
            boost::asio::steady_timer timer(round.executor, delay);  // 创建本轮退避定时器。
            auto [error_code] = co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));  // 等待退避；错误码由下方检查。
            // 定时器被取消(如 io_context 停止)
            if (error_code) {
                SPDLOG_ERROR("MQTT重连等待失败 peer={} message={}", peer, error_code.message());  // 定时器取消或 io_context 停止时记录。
            }
        }
        co_return;  // 本轮收尾完成，返回 run()。
    }

    /**
     * @brief 返回最近一次 SUBACK 的逐 topic 结果（线程安全副本）。
     */

}  // namespace RoboGo::io
