// protocol_stats.hpp：下行 topic 的运行期统计（主线程累计，无需原子）。
//
// 数据来源：DispatchMqttMessage 在分发前记录到达；ParseInto / flat 雷达解析失败时
// 记录解析失败；未匹配到处理函数的 topic 单独累计。UI 调试页通过快照读取。
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "protocol/message_metadata.hpp"
namespace RoboGo::mqtt {

// 单条 topic 的运行期快照。
struct TopicRuntimeSnapshot {
    // 指向静态元数据，生命周期与程序等长
    const protocol::MessageMetadata *metadata = nullptr;
    // 累计到达次数
    std::uint64_t arrivals = 0;
    // 累计解析失败次数
    std::uint64_t parse_failures = 0;
    // 最近到达时刻；默认值表示从未到达
    std::chrono::steady_clock::time_point last_arrival{};
    // 最近 10 秒平均到达率（次/秒）
    double arrival_rate_10s = 0.0;
    // 最近一条消息的关键字段摘要（由 handler 写入）
    std::string last_summary;
};

// 调试页所需的一帧统计快照。
struct ProtocolRuntimeSnapshot {
    // 与 AllMessageMetadata() 同序的 32 项快照，包含 9 条上行元数据；
    // 上行没有下行到达记录，对应计数保持 0，元数据仍供调试页展示。
    std::array<TopicRuntimeSnapshot, protocol::kMessageMetadataCount> topics{};
    // 未匹配到处理函数且不属于“有意不订阅”的消息累计。
    std::uint64_t unknown_topic_count = 0;
    // 最近一次未知 topic（空表示还没有）；只保留名字，不按 topic 建表。
    std::string last_unknown_topic;
};

// 记录一条已知下行 topic 到达。未知 topic 由 RecordUnknownTopic 单独记录。
void RecordTopicArrival(std::string_view topic);

// 记录一条 topic 的 protobuf/flat 解析失败。
void RecordParseFailure(std::string_view topic);

// 记录一条 topic 最近消息的关键字段摘要（handler 解析成功后调用，供 F3 页排障）。
void RecordTopicSummary(std::string_view topic, std::string summary);

// 记录一条未匹配处理函数的 topic。
void RecordUnknownTopic(std::string_view topic);

// 生成本帧统计快照（深拷贝时间与速率，指针指向静态元数据）。
[[nodiscard]] ProtocolRuntimeSnapshot SnapshotProtocolRuntime();

}  // namespace RoboGo::mqtt
