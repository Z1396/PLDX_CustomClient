// protocol_stats.cpp：下行 topic 运行期统计实现。
#include "mqtt/protocol_stats.hpp"
#include <optional>

namespace RoboGo::mqtt {
namespace {

constexpr std::size_t kRateWindowSeconds = 10;
constexpr std::size_t kMaxMetadataIndex = protocol::kMessageMetadataCount;

struct TopicRuntime {
    std::uint64_t arrivals = 0;
    std::uint64_t parse_failures = 0;
    std::chrono::steady_clock::time_point last_arrival{};
    std::array<std::uint32_t, kRateWindowSeconds> buckets{};
    std::size_t bucket_index = 0;
    std::chrono::steady_clock::time_point bucket_epoch{};
    // 最近一条消息的关键字段摘要
    std::string last_summary;
};

std::array<TopicRuntime, kMaxMetadataIndex> g_topic_runtime{};
std::uint64_t g_unknown_topic_count = 0;
std::string g_last_unknown_topic;

[[nodiscard]] std::optional<std::size_t> FindMetadataIndex(const std::string_view topic) {
    const auto metadata = protocol::AllMessageMetadata();
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        if (metadata[index].topic == topic) {
            return index;
        }
    }
    return std::nullopt;
}

void AdvanceBuckets(TopicRuntime &runtime, const std::chrono::steady_clock::time_point now) {
    if (runtime.bucket_epoch == std::chrono::steady_clock::time_point{}) {
        runtime.bucket_epoch = now;
        runtime.bucket_index = 0;
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        now - runtime.bucket_epoch).count();
    if (elapsed <= 0) {
        return;
    }
    if (elapsed >= static_cast<long long>(kRateWindowSeconds)) {
        runtime.buckets.fill(0);
        runtime.bucket_epoch = now;
        runtime.bucket_index = 0;
        return;
    }
    for (long long step = 0; step < elapsed; ++step) {
        runtime.bucket_index = (runtime.bucket_index + 1) % kRateWindowSeconds;
        runtime.buckets[runtime.bucket_index] = 0;
    }
    runtime.bucket_epoch += std::chrono::seconds(elapsed);
}

[[nodiscard]] double ComputeRate(const TopicRuntime &runtime) {
    std::uint64_t total = 0;
    for (const std::uint32_t value : runtime.buckets) {
        total += value;
    }
    return static_cast<double>(total) / static_cast<double>(kRateWindowSeconds);
}

}  // namespace

void RecordTopicArrival(const std::string_view topic) {
    const auto index = FindMetadataIndex(topic);
    if (!index.has_value()) {
        // 未知 topic 走 RecordUnknownTopic
        return;
    }
    TopicRuntime &runtime = g_topic_runtime[*index];
    const auto now = std::chrono::steady_clock::now();
    AdvanceBuckets(runtime, now);
    ++runtime.arrivals;
    ++runtime.buckets[runtime.bucket_index];
    runtime.last_arrival = now;
}

void RecordParseFailure(const std::string_view topic) {
    const auto index = FindMetadataIndex(topic);
    if (!index.has_value()) {
        return;
    }
    ++g_topic_runtime[*index].parse_failures;
}

void RecordUnknownTopic(const std::string_view topic) {
    ++g_unknown_topic_count;
    g_last_unknown_topic.assign(topic);
}

void RecordTopicSummary(const std::string_view topic, std::string summary) {
    const auto index = FindMetadataIndex(topic);
    if (!index.has_value()) {
        return;
    }
    g_topic_runtime[*index].last_summary = std::move(summary);
}

ProtocolRuntimeSnapshot SnapshotProtocolRuntime() {
    ProtocolRuntimeSnapshot snapshot;
    const auto metadata = protocol::AllMessageMetadata();
    const auto now = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        TopicRuntime &runtime = g_topic_runtime[index];
        // 快照时也推进时间桶：某 topic 停止到达后，10 秒平均速率要自然衰减到 0。
        AdvanceBuckets(runtime, now);
        TopicRuntimeSnapshot &entry = snapshot.topics[index];
        entry.metadata = &metadata[index];
        entry.arrivals = runtime.arrivals;
        entry.parse_failures = runtime.parse_failures;
        entry.last_arrival = runtime.last_arrival;
        entry.arrival_rate_10s = ComputeRate(runtime);
        entry.last_summary = runtime.last_summary;
    }
    snapshot.unknown_topic_count = g_unknown_topic_count;
    snapshot.last_unknown_topic = g_last_unknown_topic;
    return snapshot;
}

}  // namespace RoboGo::mqtt
