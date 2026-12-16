// message_metadata.hpp：32 条官方消息（9 上行 / 23 下行）的静态元数据。
//
// 用途：协议调试页展示方向、频率、触发式和字段摘要；一致性检查脚本后续可与
// proto/messages.proto 比对。注意：它**不是** MQTT 订阅表来源——订阅表仍在
// mqtt/mqtt_router.cpp，避免两份定义互相漂移。
#pragma once

#include <cstddef>
#include <string_view>
#include <span>

namespace RoboGo::protocol {

// 消息方向：上行 = Client -> Server；下行 = Server -> Client。
enum class MessageDirection {
    // 客户端发往服务器的上行消息。
    Upstream,
    // 服务器推送给客户端的下行消息。
    Downstream,
};

// 客户端侧集成状态。
enum class ClientUsage {
    // 已实现发送入口（上行）。
    SendEntry,
    // 已订阅并处理（下行）。
    DownlinkReceive,
    // 下行消息，但客户端有意不订阅。
    NotSubscribed,
};

// 单条消息元数据。
struct MessageMetadata {
    // 与 proto/messages.proto 的 message 名一致
    std::string_view topic;
    // 上行 / 下行
    MessageDirection direction;
    // 默认频率（Hz）；触发式无固定频率时为 0
    double hz;
    // 最大频率（Hz）；无限制时为 0
    double max_hz;
    // 是否触发式发送
    bool triggered;
    // 字段摘要（简短中文）
    std::string_view field_summary;
    // 客户端侧是否已实现发送入口 / 仅下行接收
    ClientUsage client_usage;
};

// 元数据总条数（编译期契约：9 上行 + 23 下行）。
inline constexpr std::size_t kMessageMetadataCount = 32;

// 返回整张元数据表（顺序与 proto 中消息声明顺序一致）。
[[nodiscard]] std::span<const MessageMetadata> AllMessageMetadata();

// 按 topic 查找元数据；未找到返回 nullptr。线性扫描 32 项，主线程/低频调用足够。
[[nodiscard]] const MessageMetadata *FindMessageMetadata(std::string_view topic);

// 方向/客户端状态的简短中文文本（供调试页与测试使用）。
[[nodiscard]] std::string_view ToString(MessageDirection direction);
// 返回客户端集成状态的固定中文文本；未知枚举值由实现统一兜底为“未知”。
[[nodiscard]] std::string_view ToString(ClientUsage usage);

}  // namespace RoboGo::protocol
