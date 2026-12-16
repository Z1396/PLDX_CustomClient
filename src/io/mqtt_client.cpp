// mqtt_client.cpp：MqttClient 的对外 API——构造、参数/状态查询、停止与上行发布。
//
// 协程主循环（连接→订阅→收包→退避重连）拆到 mqtt_client_session.cpp；
// 两者共享的会话上下文与类型别名放在 mqtt_client_internal.hpp。
// 主线程/UI 可调用配置、查询和 publish()；网络协程运行在调用方提供的 io_context 上。
// endpoint、client_id、active_client 与诊断快照由对应互斥锁保护，状态和运行标志用原子量。
// 注意：stop() 只清运行标志并置 Idle，不 join、不主动关闭 socket 或唤醒退避定时器；
// run() 是捕获 this 的 detached 协程，析构前必须确保 io_context 已使其退出。
// publish() 仅在 Connected 时复制 active_client 并异步发送，不做离线排队。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <async_mqtt/all.hpp>
// [/pch-split]
// 本编译单元的主头文件(声明 MqttClient)
#include "mqtt_client.hpp"
// 跨 TU 共享的会话类型与常量
#include "mqtt_client_internal.hpp"
// 有上限的指数退避（纯函数，可单测）
#include "io/reconnect_backoff.hpp"
// 网络报文抓包接口(log_network_payload)
#include "logging/logging.hpp"
// AllTopics()：订阅清单的唯一来源
#include "mqtt/mqtt_router.hpp"

// 匿名命名空间：本编译单元内部的辅助函数与类型，不对外暴露
namespace {
using RoboGo::io::MqttAsyncClient;  // 本编译单元只使用这一种 MQTT 3.1.1 客户端类型。

    /**
     * @brief 发布一条 MQTT 消息（QoS1，至少一次）。
     * @note 思路：先取得唯一 packet_id（会话未就绪则跳过），按 network_capture 格式记录发送负载，再以 as_tuple 等待 async_publish（没有额外的统一发送超时）；捕获 system_error
     *        仅记录错误，不向上抛（发布失败不应中断主循环）。参数 client：目标连接（共享指针，跨协程保活）；topic：上行话题；message：已序列化负载；peer：日志用的“地址:端口”。
     * @return awaitable<void>；常规发送错误、会话未就绪及 system_error 在内部收口；其他异常仍可传播。
     */
    // 共享指针：保证发送期间连接不被 run() 重置
    boost::asio::awaitable<void> PublishMqttMessage(std::shared_ptr<MqttAsyncClient> client,
                                                    // 按值捕获，detached 协程需自行持有数据
                                                    std::string topic,
                                                    // 同上：负载按值持有，避免调用方提前释放
                                                    std::string message,
                                                    // 日志用对端地址，按值持有
                                                    std::string peer) {
        // 发送链路的异常全部在此收口，不影响调用方
        try {
            // 申请一个本会话内唯一的报文 ID，用于匹配 ACK；无可用 ID 说明会话尚未就绪
            // 返回 optional：会话未建立/ID 耗尽时为空
            const auto packet_id = client->acquire_unique_packet_id();
            // 没有可用 ID，无法构成合法的 PUBLISH
            if (!packet_id.has_value()) {
                // 提示本次发送被丢弃
                SPDLOG_WARN("MQTT会话未就绪，跳过发送 topic={} bytes={} peer={}",
                            // 目标话题
                            topic,
                            // 负载字节数
                            message.size(),
                            // 对端地址
                            peer);
                // 直接结束协程，不抛异常
                co_return;
            }
            // 在发送前记录原始报文（上行 tx），供复盘/抓包
            // 通道名：mqtt
            RoboGo::logging::log_network_payload("mqtt",
                                                 // 方向：tx 表示发送出去的数据
                                                 "tx",
                                                 // 话题名作为抓包元数据
                                                 topic,
                                                 // 原始负载(protobuf 序列化字节)
                                                 message,
                                                 // 对端地址
                                                 peer);
            // DEBUG 级别：高频发送时不刷屏
            SPDLOG_DEBUG("发送MQTT消息 topic={} bytes={} peer={}", topic, message.size(), peer);
            // 发送：as_tuple，失败只记日志，绝不抛异常（见文件头关于"异常展开会崩"的说明）
            // async_publish：发 PUBLISH，QoS1 等 PUBACK
            auto [publish_ec, publish_result] = co_await client->async_publish(
                    // 手工构造 MQTT 3.1.1 的 PUBLISH 报文
                    async_mqtt::v3_1_1::publish_packet{
                            // 报文标识符，用于与 PUBACK 匹配
                            *packet_id,
                            // 话题名
                            topic,
                            // 负载(payload)
                            message,
                            // QoS1：至少一次
                            async_mqtt::qos::at_least_once},
                    // 不抛异常
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            // 发送失败（链路断了/超时/未就绪）
            if (publish_ec) {
                // 高频发送用 DEBUG，避免刷屏
                SPDLOG_DEBUG("MQTT发送失败 topic={} code={} message={}",
                             // 错误码与文本
                             topic, static_cast<long long>(publish_ec.value()), publish_ec.message());
            }
        // 捕获超时/网络错误
        } catch (const boost::system::system_error &error) {
            // 发送失败仅记录，不向上抛，保证主循环稳定
            // 错误码数值
            const auto error_code = static_cast<long long>(error.code().value());
            // 错误文本(先落成 std::string，避免 spdlog 内部临时对象问题)
            const std::string error_message = error.code().message();
            // 记录失败上下文
            SPDLOG_ERROR("MQTT发送失败 topic={} bytes={} peer={} code={} message={}",
                         // 目标话题
                         topic,
                         // 负载大小
                         message.size(),
                         // 对端地址
                         peer,
                         // 错误码
                         error_code,
                         // 错误文本
                         error_message);
        }
    }

}  // namespace

// 进入网络 IO 命名空间
namespace RoboGo::io {

    /**
     * @brief 构造 MQTT 客户端并启动后台连接协程。
     * @note 思路：保存 host/port 与下行回调，co_spawn 启动 run() 协程（detached 自管理生命周期）。
     */
    // 共用 IO 上下文
    MqttClient::MqttClient(boost::asio::io_context &io_context,
                           // broker 地址
                           std::string host_ip,
                           // broker 端口
                           std::string port,
                           // 下行回调
                           const std::function<void(const std::string &topic, const std::string &payload)> &on_receive_message,
                           // 下行订阅 QoS
                           const bool subscribe_qos1)
        // 移动构造，避免多一次字符串深拷贝
        : host_ip(std::move(host_ip)),
          // 同上
          port(std::move(port)),
          // 拷贝 std::function(可能已捕获 this，需保证生命周期长于本对象)
          on_receive_message(on_receive_message),
          // 订阅 QoS 只读配置
          subscribe_qos1_(subscribe_qos1) {
        SPDLOG_INFO("创建MQTT客户端 host={} port={} subscribe_qos={}",  // 记录初始 endpoint 和请求的订阅 QoS。
                    this->host_ip, this->port, subscribe_qos1_ ? 1 : 0);  // 日志参数：主机、端口及 QoS 数值。
        // 在 io_context 上分离式启动连接主循环
        /*1. 第一个参数：io_context
        协程的调度器，协程里面所有 `co_await`（async_read/async_connect/async_write）都跑在这个 io_context 事件循环上。
        2. 第二个参数：run ()
        这是一个asio 可等待协程函数，签名一般长这样：
        asio::awaitable<void> run()
        {
            // 里面 co_await 异步操作，比如 connect、读写socket
            co_return;
        }
        > 注意：这里写 `run()` 是调用这个协程函数，拿到 awaitable 对象传给 co_spawn。
        3. 第三个参数：boost::asio::detached
        这是重点。
        - 普通 co_spawn 你可以传一个回调 / `use_future`，用来等协程结束、拿结果、抓异常；
        - `detached` = 我不管这个协程了，启动之后直接撒手不管**
        ✅ 协程自持（self-owned），协程内部生命周期自己管理，不需要外部持有句柄
        ✅ `co_spawn` 调用**立刻返回**，不会阻塞在这里等连接 / 等 run 跑完
        ❗ 坑点：**协程里面抛异常没人捕获，程序直接崩溃！**
        > detached 的语义就是：放弃接收协程的完成通知和异常。
         */
        // detached：协程自持，构造立即返回，不等连接结果
        boost::asio::co_spawn(io_context, run(), boost::asio::detached);
    }

    /**
     * @brief 动态更新服务端地址。
     * @note 思路：空地址忽略；加锁比较新旧地址，仅在确实变化时记录并递增 endpoint_revision 触发 run 循环重建连接。
     */
    // 可在任意线程调用(如 UI 修改配置)
    void MqttClient::set_server_endpoint(std::string host_ip, std::string port) {
        // 空值视为无效输入
        if (host_ip.empty() || port.empty()) {
            // 打印被忽略的入参，便于排查配置错误
            SPDLOG_WARN("忽略空的MQTT服务端地址 host={} port={}", host_ip, port);
            // 直接返回，不修改现有配置
            return;
        }

        // 标记本次调用是否真的改变了地址
        bool endpoint_changed = false;
        // 缩小锁粒度：只在读写成员时持锁
        {
            // 加锁读取并比较，避免与 run 循环并发写竞争
            // RAII 自动解锁
            std::lock_guard<std::mutex> lock(endpoint_mutex);
            // 任一不同即视为变更
            if (this->host_ip != host_ip || this->port != port) {
                // 打印新旧地址，方便定位"连错服务端"
                SPDLOG_INFO("更新MQTT服务端地址 old={}:{} new={}:{}",
                            // 旧主机
                            this->host_ip,
                            // 旧端口
                            this->port,
                            // 新主机
                            host_ip,
                            // 新端口
                            port);
                // 移动赋值，入参此后不再使用
                this->host_ip = std::move(host_ip);
                // 同上
                this->port = std::move(port);
                // 记录已变更
                endpoint_changed = true;
            }
        }  // 作用域结束，锁释放

        // 地址没变就不需要任何后续动作
        if (!endpoint_changed) {
            // 地址未变则无需任何动作
            // 提前返回，避免无谓的修订号自增导致 run() 重连
            return;
        }

        // 修订号 +1，run 循环通过对比快照检测变更并重建连接
        // acq_rel：保证地址写入先于修订号可见
        endpoint_revision.fetch_add(1, std::memory_order_acq_rel);
        // 是否已配置 client_id
        bool has_client_id = false;
        // 单独作用域，只保护 client_id 读取
        {
            // 加锁拷贝，避免读到半更新状态
            std::lock_guard<std::mutex> lock(client_id_mutex);
            // 非空即视为已配置
            has_client_id = !client_id.empty();
        }
        // 有 client_id 才进入 Connecting 触发连接；否则停留在 Idle 等待 client_id
        // release：使上面的地址修改对读端可见
        connection_state.store(has_client_id ? ConnectionState::Connecting : ConnectionState::Idle, std::memory_order_release);
    }

    /**
     * @brief 获取当前服务端地址（线程安全副本）。
     * @note 思路：加锁拷贝，返回 pair<host, port>。
     */
    // const：logical const，仅读成员
    std::pair<std::string, std::string> MqttClient::get_server_endpoint() const {
        // endpoint_mutex 为 mutable，const 函数中也可加锁
        std::lock_guard<std::mutex> lock(endpoint_mutex);
        // 返回值拷贝，调用方拿到后不受后台修改影响
        return {host_ip, port};
    }

    /**
     * @brief 设置客户端 ID。
     * @note 思路：保存 ID 后，有 ID 则置 Connecting 触发连接；同时置 is_client_id_updated=true 供 run 循环在连接前/中检测并重建。
     */
    // 传入值语义，内部移动保存
    void MqttClient::set_client_id(std::string client_id) {
        // 打印新旧 ID(注意：此处读 this->client_id 未加锁，仅用于日志)
        SPDLOG_INFO("更新MQTT客户端ID old={} new={}", this->client_id, client_id);
        // 新 ID 是否非空
        bool has_client_id = false;
        // 只在写成员时持锁
        {
            // 与 run() 中的读取互斥
            std::lock_guard<std::mutex> lock(client_id_mutex);
            // 移动保存，减少拷贝
            this->client_id = std::move(client_id);
            // 以保存后的值为准
            has_client_id = !this->client_id.empty();
        }
        // 有 ID 则驱动 run() 去连接，无 ID 则回空闲
        connection_state.store(has_client_id ? ConnectionState::Connecting : ConnectionState::Idle, std::memory_order_release);
        // 标记 client_id 已更新，使正在进行的连接流程感知并重启
        // 与修订号等价的"参数已变"信号，run() 在每个检查点读取
        is_client_id_updated.store(true, std::memory_order_release);
    }

    /**
     * @brief 获取当前连接状态。
     * @note 思路：原子读取，无需加锁。
     */
    // 高频调用(UI 每帧)
    MqttClient::ConnectionState MqttClient::get_connection_state() const {
        // acquire：与写入端的 release 配对，保证看到完整状态
        return connection_state.load(std::memory_order_acquire);
    }

    /**
     * @brief 获取当前客户端 ID 副本（线程安全）。
     * @note 思路：加锁拷贝返回。
     */
    // 返回副本而非引用
    std::string MqttClient::get_client_id() const {
        // 加锁避免与 set_client_id 数据竞争
        std::lock_guard<std::mutex> lock(client_id_mutex);
        // 拷贝返回
        return client_id;
    }

    /**
     * @brief 请求停止客户端。
     * @note 幂等：重复写 false/Idle 不创建或释放额外资源。
     *       run 循环在后续检查点退出；本函数不同步关闭 socket，也不保证唤醒
     *       正在进行的 async_recv 或退避等待。对象析构前仍须回收 IO 执行线程。
     */
    // 析构前由 BackgroundServices::Stop() 调用
    void MqttClient::stop() {
        // 结构化绑定取出 host/port，仅用于日志
        const auto [host, service_port] = get_server_endpoint();
        // 记录停止时的目标地址
        SPDLOG_INFO("收到MQTT停止请求 host={} port={}", host, service_port);
        // relaxed 足够：仅作循环条件，不承担跨变量同步
        is_running.store(false, std::memory_order_relaxed);
        // 对外立即呈现"空闲"，避免 UI 仍显示已连接
        connection_state.store(ConnectionState::Idle, std::memory_order_release);
    }

    std::vector<MqttClient::TopicSubscription> MqttClient::get_subscription_status() const {  // 返回逐 topic 订阅确认状态的副本。
        std::lock_guard<std::mutex> lock(subscription_mutex);  // 与 IO 协程整表更新 subscription_status_ 互斥。
        return subscription_status_;  // 锁内复制 vector，返回后调用方可在锁外使用。
    }

    /**
     * @brief 返回重连诊断快照（线程安全副本）。
     */
    MqttClient::ReconnectStatus MqttClient::get_reconnect_status() const {
        std::lock_guard<std::mutex> lock(subscription_mutex);  // 与重连诊断字段的成组写入互斥。
        return reconnect_status_;  // 返回包含失败次数、退避时长和原因的快照。
    }

    /**
     * @brief 发布上行消息（线程安全入口）。
     * @note 思路：未连接则跳过；取 active_client 共享指针副本，在其执行器上 detached 启动 PublishMqttMessage 协程，避免阻塞调用方。
     */
    // 可在 UI 线程调用，内部立即返回
    void MqttClient::publish(const std::string &topic, const std::string &message) {
        // 仅用于日志的对端地址副本
        std::string host_ip_cloned;
        // 同上
        std::string port_cloned;
        // 加锁拷贝配置
        {
            // 与 set_server_endpoint 互斥
            std::lock_guard<std::mutex> lock(endpoint_mutex);
            // 拷贝主机
            host_ip_cloned = host_ip;
            // 拷贝端口
            port_cloned = port;
        }
        // 预拼日志字符串
        const std::string peer = host_ip_cloned + ":" + port_cloned;
        // 只有已订阅成功才算"可用"
        if (connection_state.load(std::memory_order_acquire) != ConnectionState::Connected) {
            // 仅在已连接态发送，否则跳过（避免向未就绪连接写入）
            // DEBUG：未连接时高频调用不刷屏
            SPDLOG_DEBUG("MQTT尚未登录，跳过发送 topic={} bytes={} peer={}", topic, message.size(), peer);
            // 直接丢弃本次发送
            return;
        }

        // 获取当前活动的 client 对象的共享指针副本
        // 空表示 run() 正在重建/已清理
        std::shared_ptr<MqttAsyncClient> client_copy;
        // 加锁取副本
        {
            // 与 run() 中的 reset 互斥
            std::lock_guard<std::mutex> lock(client_mutex);
            // 有活动连接才拷贝
            if (active_client) {
                // 拷贝后引用计数 +1，发送期间不会被析构
                client_copy = active_client;
            }
        }

        // 成功拿到连接
        if (client_copy) {
            // 在 client 执行器上异步发送，detached 自管理
            // 投递到 IO 线程执行，保证与收包在同一执行器
            boost::asio::co_spawn(client_copy->get_executor(),
                                  // 参数按值传入，detached 协程自行持有
                                  PublishMqttMessage(client_copy, topic, message, peer),
                                  // detached：不等结果，异常已在协程内部捕获
                                  boost::asio::detached);
        // 状态是 Connected 但连接对象已被清空(极短的重建窗口)
        } else {
            // 记录这次丢弃
            SPDLOG_WARN("MQTT客户端未连接，跳过发送 topic={} bytes={} peer={}", topic, message.size(), peer);
        }
    }

}  // namespace RoboGo::io

