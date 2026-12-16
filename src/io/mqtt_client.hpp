// mqtt_client.hpp：MQTT 客户端接口——封装与裁判系统的异步连接、上行发布与下行消息回调，并以原子量对外暴露连接状态。
//
// 声明 MqttClient 类，封装与 RoboMaster 2026 裁判系统 MQTT broker 的异步连接。
// - 对外暴露 set_server_endpoint / set_client_id 等接口，支持运行时动态修改服务端地址与客户端ID；
// - 内部以协程（Boost.Asio + async_mqtt）维护「连接→订阅→接收下行→自动重连」主循环（实现见 .cpp）；
// - 下行报文通过 on_receive_message 回调交给业务层（Protobuf 解析）；上行调用 publish() 发送；
// - 连接状态以原子量 connection_state 暴露，供 UI 无锁查询。
// 依赖：async_mqtt（MQTT 3.1.1 异步客户端）、Boost.Asio（协程执行器）、spdlog（日志）。
// 注意：本文件只声明接口；订阅清单来自 mqtt_router，会话/重连实现位于 mqtt_client_session.cpp。
// 头文件包含守卫：防止重复包含
#pragma once

// 预编译头(PCH)：集中包含常用标准库与第三方库(async_mqtt/Boost.Asio/spdlog 等)
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <boost/asio.hpp>
#include <async_mqtt/asio_bind/client_fwd.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtt.hpp>
// [/pch-split]

// 进入网络 IO 命名空间
namespace RoboGo::io {

// [run-split] 单轮连接的共享状态，完整定义见 mqtt_client_internal.hpp
struct RoundContext;

    /**
     * @brief RoboGo 与 RoboMaster 2027 赛事引擎之间的 MQTT 异步客户端封装。
     * @note 思路：连接/订阅/收包/自动重连全部跑在单个 Asio 协程 run() 中（detached 自管理生命周期）；通过原子修订号(endpoint_revision)与标志(is_client_id_updated)
     *        配合互斥锁，实现「主线程改参数、IO 协程感知并重建连接」的安全解耦；下行报文经 on_receive_message 回调交给业务层解析 Protobuf，上行消息由 publish()
     *        异步发出；连接状态用原子量 connection_state 暴露供 UI 无锁查询。
     * @note 参数：构造时传入 io_context（共用 IO 线程）、host/port（broker 地址）、on_receive_message（下行回调）。
     * @note 返回值：无（类类型）；运行状态通过 get_connection_state() 等原子接口读取。
     */
    // 设计要点：所有网络 IO 都在 IO 线程的协程内完成，其它线程只通过原子量/互斥锁交接参数
    class MqttClient {
    // 公开的类型与接口先声明，私有状态放在中间，最后是 run() 与 publish()
    public:
        /**
         * @brief 描述客户端与 broker 的连接生命周期状态，供 UI 与调用方无锁查询。
         * @note 思路：用 enum class 避免命名污染；状态机 Idle→Connecting→Connected，异常或参数变更→Failed，由 run() 协程与 set_* 接口原子地写、
         *        get_connection_state() 原子地读，读端无需加锁。
         * @note 取值：Idle=未配置/已停止；Connecting=正在建连或重连；Connected=已连接且完成订阅；Failed=出错待重连。
         */
        // 底层类型默认 int，刚好可被 std::atomic 无锁承载
        enum class ConnectionState {
            // 空闲：尚未设置 client_id，或已被置空，不尝试连接
            Idle,
            // 连接中：已设置 client_id，协程正在建立 TCP/MQTT 连接
            Connecting,
            // 已连接：连接建立且已完成订阅，可正常收发消息
            Connected,
            // 连接失败：连接或订阅出错，等待下一次重试（自动重连）
            Failed,
        };

        // 单条下行 topic 的订阅结果：SUBACK 返回码决定 granted_qos；-1 表示尚未收到确认。
        struct TopicSubscription {
            std::string topic;  // 订阅清单中的 topic 名称。
            bool ok = false;  // 仅 SUBACK 成功返回码才置 true，默认尚未确认。
            int granted_qos = -1;  // 实际授予的 QoS 0/1/2；-1 表示尚未收到有效确认。
        };

        // 重连诊断快照：供日志、协议调试页与现场排障读取。
        struct ReconnectStatus {
            std::uint32_t consecutive_failures = 0;  // 连续失败轮数；全部订阅成功后清零，失败清理时递增。
            // 最近一次失败计算出的退避毫秒数；成功订阅后清零，
            // 等待结束并进入下一轮连接时仍保留，因此 0 不单独表示“未在等待”。
            std::int64_t next_retry_ms = 0;
            std::string last_disconnect_reason;  // 最近失败阶段与错误文本；成功连接后保留历史原因，不清空。
        };

    // 以下成员只由本类方法(含 run 协程)访问，外部不可直接触碰
    private:
        // 保护 host_ip / port 读写的互斥锁
        mutable std::mutex endpoint_mutex;
        // 服务端 IP 地址
        std::string host_ip;
        // 服务端端口号
        std::string port;
        // endpoint 修订号，每次改动 +1 供 run 循环检测是否变更
        std::atomic<std::uint64_t> endpoint_revision = 0;
        // 下行消息回调，交给业务层解析
        std::function<void(const std::string &topic, const std::string &payload)> on_receive_message;
        // 运行标志，stop() 置 false 以退出运行循环
        std::atomic<bool> is_running = true;
        // 保护 client_id 读写的互斥锁
        mutable std::mutex client_id_mutex;
        // MQTT 客户端 ID（裁判系统用以区分客户端）
        std::string client_id;
        // client_id 是否被更新，用于连接前/中检测参数变化
        std::atomic<bool> is_client_id_updated = true;
        // 当前连接状态（原子量，供外部无锁查询）
        std::atomic<ConnectionState> connection_state = ConnectionState::Idle;
        // 用于管理当前活动的 client 对象
        // 保护 active_client 读写的互斥锁
        std::mutex client_mutex;
        // 当前活动连接，空表示未连接
        std::shared_ptr<async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>> active_client;

        // 下行订阅 QoS（true=QoS1）。构造后不再变化，IO 线程直接读取。
        const bool subscribe_qos1_ = true;
        // 保护 subscription_status_ / reconnect_status_
        mutable std::mutex subscription_mutex;
        // 最近一次 SUBACK 的逐 topic 结果
        std::vector<TopicSubscription> subscription_status_;
        // 重连诊断快照
        ReconnectStatus reconnect_status_;

    // ---- 生命周期与配置接口 ----
    public:
        /**
         * @brief 构造 MQTT 客户端——记录服务端地址与收消息回调，并启动后台运行协程。
         * @note 思路：仅保存参数与回调，不立即连接；在 io_context 上 co_spawn 启动 run() 协程（detached），由 run() 自身根据 client_id 是否已设置决定是否发起连接。
         *        参数 io_context：共用的 Asio 执行上下文；host_ip/port：裁判系统 MQTT 地址（默认 192.168.12.1:3333）；on_receive_message：收到下行消息时的回调（话题
         *        + 负载），由上层解析 protobuf。
         * @note 返回值：无。
         * @note 说明：此处只保存参数不立即连接，需后续调用 set_client_id() 才会真正发起连接。
         */
        // 共用 IO 上下文，run() 协程在此调度
        explicit MqttClient(boost::asio::io_context &io_context,
                            // broker 地址(值传递后可 move 进成员)
                            std::string host_ip,
                            // broker 端口(字符串形式，交给 async_mqtt 解析)
                            std::string port,
                            // 下行报文回调
                            const std::function<void(const std::string &topic, const std::string &payload)> &on_receive_message,
                            // 下行订阅 QoS：true=QoS1（默认），false=QoS0 回退
                            bool subscribe_qos1 = true);

        /**
         * @brief 动态更新服务端地址（host:port）。
         * @note 思路：空地址直接忽略；加锁比较新旧地址，仅当确实变化时递增 endpoint_revision（供 run() 检测变更并重建连接），并按是否已有 client_id 置 Connecting/Idle，
         *        从而触发或暂缓连接。参数 host_ip/port：新的 broker 地址；为空则被忽略不生效。
         * @note 返回值：无。
         */
        // 线程安全：可从 UI 线程随时调用
        void set_server_endpoint(std::string host_ip, std::string port);

        /**
         * @brief 获取当前服务端地址（线程安全副本）。
         * @note 思路：加锁拷贝 host_ip/port 后返回，避免调用方读到半更新状态。
         * @return std::pair<host, port> 的字符串副本。
         */
        // nodiscard：返回值必须被使用，防止误当 setter 用
        [[nodiscard]] std::pair<std::string, std::string> get_server_endpoint() const;

        /**
         * @brief 设置客户端 ID（裁判系统据此区分客户端）。
         * @note 思路：保存 ID 后按非空/空置 Connecting/Idle；并置 is_client_id_updated=true，使正在进行的连接流程在下一次「参数变更检查点」感知并主动重建连接，
         *        无需外部再触发。参数 client_id：新客户端 ID；空字符串表示回到 Idle 不连接。
         * @note 返回值：无。
         */
        // 线程安全：加锁写成员 + 原子写标志
        void set_client_id(std::string client_id);

        /**
         * @brief 获取当前连接状态。
         * @note 思路：原子读取 connection_state，无需加锁，可安全在 UI 线程高频调用。
         * @return ConnectionState 枚举（Idle/Connecting/Connected/Failed）。
         */
        // 无锁读：单条原子 load，可在渲染循环里每帧调用
        [[nodiscard]] ConnectionState get_connection_state() const;

        /**
         * @brief 获取当前客户端 ID（线程安全副本）。
         * @note 思路：加锁拷贝后返回，避免与 set_client_id / run() 并发读写竞争。
         * @return 当前 client_id 字符串副本（可能为空）。
         */
        // 返回副本而非引用，避免调用期间被后台协程改写
        [[nodiscard]] std::string get_client_id() const;

        /**
         * @brief 获取最近一次 SUBACK 的逐 topic 订阅结果（线程安全副本）。
         * @note 用于协议调试页与现场排障：只有 SUBACK 返回码才是真实订阅结果，
         *       不能凭「已发送 SUBSCRIBE」就认为订阅成功。
         */
        [[nodiscard]] std::vector<TopicSubscription> get_subscription_status() const;

        /**
         * @brief 获取重连诊断快照（连续失败次数、下次等待、最近断开原因）。
         */
        [[nodiscard]] ReconnectStatus get_reconnect_status() const;

        /**
         * @brief 请求停止客户端并复位状态。
         * @note 思路：置 is_running=false（run() 循环据此退出），并把连接状态立即复位为 Idle。
         * @note 非阻塞且幂等：不 join，不主动 close，也不保证唤醒 recv/退避定时器。
         *       每轮断开由 ConnectOnce 的 DISCONNECT/CLOSE 和 CleanupAndBackoff 的指针清理推进；
         *       round.client 与发布协程的 shared_ptr 会继续影响连接对象和 socket 的寿命。
         *       析构前必须停止 io_context 并确保捕获 this 的 detached run() 已退出。
         * @note 返回值：无。
         */
        // 非阻塞：只置标志，实际连接清理由 run() 协程在后续检查点推进
        void stop();

    // 主循环属于内部实现，外部只能通过上面的配置接口间接驱动
    private:
        /**
         * @brief 连接/订阅/收消息的主协程循环（核心异步状态机）。
         * @note 思路：在 is_running 下反复循环——每次取 endpoint 快照，若地址/ID 变化或连接失败则重建 client 对象；依次完成 底层握手→connect→subscribe→recv
         *        循环；在握手/连接/订阅各阶段后都检查参数是否变更，变更则关闭并重连；异常捕获后置 Failed，并由 CleanupAndBackoff 按 100ms 起、翻倍、上限 5s 的退避重连。
         *        超时保护只有一处：PINGRESP 的接收超时（mqtt_operation_timeout，5 秒），连不上就靠 async_mqtt 自身报错；
         *        并没有一个"把所有网络操作都包一层超时"的包装器。
         * @note 参数：无（使用类成员）。
         * @return awaitable<void>，由 co_spawn(detached) 驱动，正常随 stop() 退出。
         */
        // 连接/订阅/收消息的主协程循环
        boost::asio::awaitable<void> run();

        // 会话实现分为三段：ConnectOnce、ReceiveLoop、CleanupAndBackoff。
        // ConnectOnce 内的 co_return 只结束本轮并回到 run()，不是退出整个 run()；
        // run() 在每轮之后都会调用 CleanupAndBackoff，由 need_reconnect 决定是否退避。
        // 一轮：快照→握手→连接→订阅→收包→断开
        boost::asio::awaitable<void> ConnectOnce(RoundContext &round);
        // 内层收包循环
        boost::asio::awaitable<void> ReceiveLoop(RoundContext &round);
        // 清理活动连接 + 出错时退避
        boost::asio::awaitable<void> CleanupAndBackoff(RoundContext &round);

        // 判断 endpoint 是否在本轮快照之后被改动过（等价于原 run() 里的 is_endpoint_updated 闭包）。
        [[nodiscard]] bool EndpointChangedSince(const std::uint64_t snapshot) const noexcept {
            return endpoint_revision.load(std::memory_order_acquire) != snapshot;  // 比较当前地址代际与本轮快照；不等即说明主线程更新过 endpoint。
        }

    // ---- 上行发送接口 ----
    public:
        /**
         * @brief 发布一条上行消息（topic + 负载）。
         * @note 思路：仅当状态为 Connected 才发送；取 active_client 共享指针副本，在其执行器上 detached 启动PublishMqttMessage 协程异步发送，
         *        从而不阻塞调用方（多为 UI/业务线程）。参数 topic：目标话题，必须是**上行**指令名，如
         *        "CustomControl"（→ 机库/机器人）、"MapClickCmd"（→ 服务器）、"KeyboardMouseControl"。
         *        注意不要拿下行话题（如 "CustomByteBlock"）来 publish——那是服务器发给你的，发了没人收。
         *        message：已序列化的 Protobuf 负载字节串。
         * @note 返回值：无。
         */
        // 立即返回：真正发送在 IO 线程的协程里完成
        void publish(const std::string &topic, const std::string &message);
    };


}  // namespace RoboGo::io
