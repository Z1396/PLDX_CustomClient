// mqtt_client_internal.hpp：MQTT 客户端跨翻译单元共享的内部类型。
//
// mqtt_client.cpp 负责对外 API 与上行发布，mqtt_client_session.cpp 负责
// 「连接→订阅→收包→退避重连」协程；两者共用的会话上下文与类型别名放在这里。
// RoundContext 只由单个 IO 协程及其子协程访问，无需加锁；executor、等待 ID
// 提示标志和连续失败计数跨轮保留，其余字段由 ResetRound 清理。
// client 是本轮连接引用；active_client 和发布协程的 shared_ptr 是额外所有者。
#pragma once

#include <pch.hpp>
#include <async_mqtt/all.hpp>

#include "io/mqtt_client.hpp"

namespace RoboGo::io {

// MQTT 异步客户端类型别名：使用 MQTT 3.1.1 协议、纯 MQTT（非 WebSocket）传输。
using MqttAsyncClient = async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>;

// PINGRESP 接收超时：5 秒。不是 connect/subscribe/recv 等所有操作的统一超时；
// 其他阶段主要依赖 async_mqtt/Asio 错误报告或外部 io_context 停止。
inline constexpr auto mqtt_operation_timeout = std::chrono::seconds(5);
// MQTT 心跳（keep-alive）间隔，单位秒。
inline constexpr std::uint16_t mqtt_keep_alive_seconds = 5;

// [run-split] 单轮连接所需的共享状态。原来 run() 每轮重新声明的局部变量集中到这里；
// waiting_for_client_id_logged 跨轮保留（ResetRound 不清它），其余字段每轮重置。
struct RoundContext {
    // 整轮复用，对应原 run() 开头的 executor
    boost::asio::any_io_executor executor;
    // 本轮参数基线
    std::uint64_t endpoint_revision_snapshot = 0;
    // 本轮地址副本
    std::string host_ip_cloned;
    // 本轮端口副本
    std::string port_cloned;
    // "host:port"，仅供日志
    std::string peer;
    // 本轮 client_id 副本
    std::string client_id_cloned;
    std::shared_ptr<async_mqtt::client<async_mqtt::protocol_version::v3_1_1,  // 本轮连接的 shared_ptr 声明开始；round 在整个协程期间持有它。
                                       // 本轮连接对象
                                       async_mqtt::protocol::mqtt>> client;
    // 是否需要在清理后走退避
    bool need_reconnect = false;
    // 跨轮保留：等待登录提示只打一次
    bool waiting_for_client_id_logged = false;
    // 连续失败计数（跨轮保留，成功后复位）
    std::uint32_t consecutive_failures = 0;
    // 本轮失败原因，供重连诊断
    std::string failure_reason;

    // 等价于原来每轮重新声明局部变量
    void ResetRound() {
        // 本轮参数快照清空
        endpoint_revision_snapshot = 0;
        host_ip_cloned.clear();  // 清空旧 host，随后由 ConnectOnce 重新加锁复制。
        port_cloned.clear();  // 清空旧 port，随后重新复制。
        peer.clear();  // 清空旧的 host:port 日志串。
        client_id_cloned.clear();  // 清空旧 client_id；即使已被移动，clear 后也是可复用的空字符串。
        // 本轮连接对象重置
        client.reset();
        // 本轮是否需要重连
        need_reconnect = false;
        // 本轮失败原因
        failure_reason.clear();
    }
};

}  // namespace RoboGo::io
