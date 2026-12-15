// protocol_stats.cpp：下行 topic 运行期统计实现。
//
// 上游：DispatchMqttMessage 在分发前记录到达，解析失败与未知 topic 由对应分支记录；
// 下游：F3 协议调试页调用 SnapshotProtocolRuntime() 读取一份深拷贝。
// 关键约束：所有状态由 MQTT 主线程独占（见 .hpp），因此全部用普通变量、不加原子；
// 快照会顺带推进时间桶，使停止到达的 topic 速率自然衰减到 0。
#include "mqtt/protocol_stats.hpp"
#include <optional>

namespace RoboGo::mqtt {
namespace {

// 速率窗口长度（秒），同时也是桶数组容量：每秒一个桶，合计即 10 秒平均。
constexpr std::size_t kRateWindowSeconds = 10;
// 运行期数组容量与元数据条数一致：下标即元数据索引，二者必须同步增长。
constexpr std::size_t kMaxMetadataIndex = protocol::kMessageMetadataCount;

// 单个 topic 的运行期状态：累计量（不清零）+ 最近 10 秒分桶 + 最近摘要。
struct TopicRuntime {
    std::uint64_t arrivals = 0;
    std::uint64_t parse_failures = 0;
    // 最近到达时刻；默认值表示从未到达
    std::chrono::steady_clock::time_point last_arrival{};
    // 10 个 1 秒桶（bucket_index 指向当前秒）与该秒的起点，用于按秒推进
    std::array<std::uint32_t, kRateWindowSeconds> buckets{};
    std::size_t bucket_index = 0;
    std::chrono::steady_clock::time_point bucket_epoch{};
    // 最近一条消息的关键字段摘要
    std::string last_summary;
};

// 进程级统计表：主线程独占访问，故不加锁、不用原子；未知 topic 只留计数与最近一例名字。
std::array<TopicRuntime, kMaxMetadataIndex> g_topic_runtime{};
std::uint64_t g_unknown_topic_count = 0;
std::string g_last_unknown_topic;

/**
 * @brief 在静态元数据表里定位 topic 的下标，未知 topic 返回 nullopt。
 * @note 线性扫描 32 项，调用在主线程低频路径，足够快且无需额外索引结构。
 */
[[nodiscard]] std::optional<std::size_t> FindMetadataIndex(const std::string_view topic) {
    const auto metadata = protocol::AllMessageMetadata();
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        if (metadata[index].topic == topic) {
            return index;
        }
    }
    return std::nullopt;
}

/**
 * @brief 把分桶窗口推进到 now 所在的秒。
 * @param runtime 单个 topic 的运行期状态，就地修改。
 * @param now 当前时刻。
 * @note 三种情况：首次调用只建立基线；同一秒内不推进；跨越整个窗口则直接清零重排。
 */
void AdvanceBuckets(TopicRuntime &runtime, const std::chrono::steady_clock::time_point now) {
    // 首次调用：epoch 为 0，只建立基线，不当作“过去了很久”。
    if (runtime.bucket_epoch == std::chrono::steady_clock::time_point{}) {
        runtime.bucket_epoch = now;
        runtime.bucket_index = 0;
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        now - runtime.bucket_epoch).count();
    // elapsed <= 0 表示时钟回拨或仍在同一秒：保持原状，避免把过去的桶清零。
    if (elapsed <= 0) {
        return;
    }
    // 一次跨过整个窗口时逐秒清零没有意义，直接整体清零并把 epoch 对齐到 now。
    if (elapsed >= static_cast<long long>(kRateWindowSeconds)) {
        runtime.buckets.fill(0);
        runtime.bucket_epoch = now;
        runtime.bucket_index = 0;
        return;
    }
    // 否则逐秒推进：每前进一秒就把即将复用的旧桶清零，形成真正的滑动窗口。
    for (long long step = 0; step < elapsed; ++step) {
        runtime.bucket_index = (runtime.bucket_index + 1) % kRateWindowSeconds;
        runtime.buckets[runtime.bucket_index] = 0;
    }
    // epoch 只前进整数秒，余下的不足 1 秒留到下次继续累计。
    runtime.bucket_epoch += std::chrono::seconds(elapsed);
}

/**
 * @brief 由分桶求和得到最近 10 秒平均到达率（固定除以 10 秒，窗口未满时读数偏低）。
 * @param runtime 待求和的运行期状态。
 * @return 次/秒。
 */
[[nodiscard]] double ComputeRate(const TopicRuntime &runtime) {
    std::uint64_t total = 0;
    for (const std::uint32_t value : runtime.buckets) {
        total += value;
    }
    return static_cast<double>(total) / static_cast<double>(kRateWindowSeconds);
}

}  // namespace

/**
 * @brief 记录一条已知 topic 到达（先推进时间桶再计数，保证落进 now 所在的秒）。
 * @note 未知 topic 直接返回，由 RecordUnknownTopic 负责统计。
 */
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

/**
 * @brief 记录一条已知 topic 的解析失败（protobuf 或 flat 雷达），未知 topic 不计入。
 * @note 只累加计数、不动速率桶：解析失败说明数据没进来，不应算作“有效到达”。
 */
void RecordParseFailure(const std::string_view topic) {
    const auto index = FindMetadataIndex(topic);
    if (!index.has_value()) {
        return;
    }
    ++g_topic_runtime[*index].parse_failures;
}

// 未知 topic：只累计次数并覆盖保存最近一例名字，不建表项，防止任意 topic 撑爆内存。
void RecordUnknownTopic(const std::string_view topic) {
    ++g_unknown_topic_count;
    g_last_unknown_topic.assign(topic);
}

/**
 * @brief 保存一条消息的关键字段摘要（由 handler 生成），供 F3 页排障。
 * @note 每条到达都会覆盖，不做历史保留；未知 topic 直接忽略。
 */
void RecordTopicSummary(const std::string_view topic, std::string summary) {
    const auto index = FindMetadataIndex(topic);
    if (!index.has_value()) {
        return;
    }
    g_topic_runtime[*index].last_summary = std::move(summary);
}

/**
 * @brief 生成一帧完整的协议运行期快照（累计量与摘要深拷贝，metadata 指向静态表）。
 * @note 会推进每个 topic 的时间桶，因此调用本身有副作用，勿在绘制循环里高频调用。
 */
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
