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
    Upstream,
    Downstream,
};

// 客户端侧集成状态。
enum class ClientUsage {
    SendEntry,        // 已实现发送入口（上行）。
    DownlinkReceive,  // 已订阅并处理（下行）。
    NotSubscribed,    // 下行消息，但客户端有意不订阅。
};

// 单条消息元数据。
struct MessageMetadata {
    std::string_view topic;          // 与 proto/messages.proto 的 message 名一致
    MessageDirection direction;      // 上行 / 下行
    double hz;                       // 默认频率（Hz）；触发式无固定频率时为 0
    double max_hz;                   // 最大频率（Hz）；无限制时为 0
    bool triggered;                  // 是否触发式发送
    std::string_view field_summary;  // 字段摘要（简短中文）
    ClientUsage client_usage;        // 客户端侧是否已实现发送入口 / 仅下行接收
};

// 元数据总条数（编译期契约：9 上行 + 23 下行）。
inline constexpr std::size_t kMessageMetadataCount = 32;

// 返回整张元数据表（顺序与 proto 中消息声明顺序一致）。
[[nodiscard]] std::span<const MessageMetadata> AllMessageMetadata();

// 按 topic 查找元数据；未找到返回 nullptr。线性扫描 32 项，主线程/低频调用足够。
[[nodiscard]] const MessageMetadata *FindMessageMetadata(std::string_view topic);

// 方向/客户端状态的简短中文文本（供调试页与测试使用）。
[[nodiscard]] std::string_view ToString(MessageDirection direction);
[[nodiscard]] std::string_view ToString(ClientUsage usage);

}  // namespace RoboGo::protocol
