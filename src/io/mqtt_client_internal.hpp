// mqtt_client_internal.hpp：MQTT 客户端跨翻译单元共享的内部类型。
//
// mqtt_client.cpp 负责对外 API 与上行发布，mqtt_client_session.cpp 负责
// 「连接→订阅→收包→退避重连」协程；两者共用的会话上下文与类型别名放在这里。
#pragma once

#include <pch.hpp>
#include <async_mqtt/all.hpp>

#include "io/mqtt_client.hpp"

namespace RoboGo::io {

// MQTT 异步客户端类型别名：使用 MQTT 3.1.1 协议、纯 MQTT（非 WebSocket）传输。
using MqttAsyncClient = async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>;

// 单次 MQTT 操作（连接/订阅/收发等）的最长等待时间。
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
    std::shared_ptr<async_mqtt::client<async_mqtt::protocol_version::v3_1_1,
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
        host_ip_cloned.clear();
        port_cloned.clear();
        peer.clear();
        client_id_cloned.clear();
        // 本轮连接对象重置
        client.reset();
        // 本轮是否需要重连
        need_reconnect = false;
        // 本轮失败原因
        failure_reason.clear();
    }
};

}  // namespace RoboGo::io
