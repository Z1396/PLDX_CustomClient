// protocol_stats.cpp：下行 topic 运行期统计实现。
//
// 上游：DispatchMqttMessage 在分发前记录到达，解析失败与未知 topic 由对应分支记录；
// 下游：F3 协议调试页调用 SnapshotProtocolRuntime() 读取一份深拷贝。
// 关键约束：所有状态由 MQTT 主线程独占（见 .hpp），因此全部用普通变量、不加原子；
// 快照会顺带推进时间桶，使停止到达的 topic 速率自然衰减到 0。
#include "mqtt/protocol_stats.hpp"
#include <optional>

// MQTT 协议统计所属命名空间。
namespace RoboGo::mqtt {
// 匿名命名空间：内部 topic 运行期结构、分桶算法和下标查找不对外暴露。
namespace {

// 速率窗口长度（秒），同时也是桶数组容量：每秒一个桶，合计即 10 秒平均。
constexpr std::size_t kRateWindowSeconds = 10;
// 运行期数组容量与元数据条数一致：下标即元数据索引，二者必须同步增长。
constexpr std::size_t kMaxMetadataIndex = protocol::kMessageMetadataCount;

// 单个 topic 的运行期状态：累计量（不清零）+ 最近 10 秒分桶 + 最近摘要。
struct TopicRuntime {  // 元数据下标对应的内部计数与滑动窗口状态。
    std::uint64_t arrivals = 0;  // 进程生命周期内累计到达数，不因时间窗口清零。
    std::uint64_t parse_failures = 0;  // 累计解析失败数，包括 protobuf 与 flat 雷达。
    // 最近到达时刻；默认值表示从未到达
    std::chrono::steady_clock::time_point last_arrival{};
    // 10 个 1 秒桶（bucket_index 指向当前秒）与该秒的起点，用于按秒推进
    std::array<std::uint32_t, kRateWindowSeconds> buckets{};  // 10 个每秒到达计数桶，环形复用。
    std::size_t bucket_index = 0;  // 当前秒所在桶下标，范围 0~9。
    std::chrono::steady_clock::time_point bucket_epoch{};  // 当前整数秒序列的起点；默认时刻表示尚未初始化。
    // 最近一条消息的关键字段摘要
    std::string last_summary;  // 最近一次成功解析后写入的字段摘要。
};

// 进程级统计表：主线程独占访问，故不加锁、不用原子；未知 topic 只留计数与最近一例名字。
std::array<TopicRuntime, kMaxMetadataIndex> g_topic_runtime{};
std::uint64_t g_unknown_topic_count = 0;  // 真正未处理 topic 的累计数。
std::string g_last_unknown_topic;  // 最近未知 topic 名字，可能包含外部输入，仅用于调试显示。

/**
 * @brief 在静态元数据表里定位 topic 的下标，未知 topic 返回 nullopt。
 * @note 线性扫描 32 项，调用在主线程低频路径，足够快且无需额外索引结构。
 */
[[nodiscard]] std::optional<std::size_t> FindMetadataIndex(const std::string_view topic) {
    const auto metadata = protocol::AllMessageMetadata();  // 元数据 span 同时决定遍历数量与静态指针。
    for (std::size_t index = 0; index < metadata.size(); ++index) {  // 按相同下标遍历元数据与运行期数组。
        if (metadata[index].topic == topic) {  // 精确匹配协议名。
            return index;  // 返回可用的数组下标。
        }
    }
    return std::nullopt;  // 未登记 topic 不分配运行期槽位。
}

/**
 * @brief 把分桶窗口推进到 now 所在的秒。
 * @param runtime 单个 topic 的运行期状态，就地修改。
 * @param now 当前时刻。
 * @note 三种情况：首次调用只建立基线；同一秒内不推进；跨越整个窗口则直接清零重排。
 */
void AdvanceBuckets(TopicRuntime &runtime, const std::chrono::steady_clock::time_point now) {
    // 首次调用：epoch 为 0，只建立基线，不当作“过去了很久”。
    if (runtime.bucket_epoch == std::chrono::steady_clock::time_point{}) {  // 只在该 topic 第一次推进时初始化。
        runtime.bucket_epoch = now;  // 重新建立基准；不足一秒的余量在此丢弃。
        runtime.bucket_index = 0;  // 回到 0 号桶。
        return;  // 未知 topic 交给 RecordUnknownTopic。
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(  // 把距上次基准的时长截断为完整秒数。
        now - runtime.bucket_epoch).count();  // 负数或不足 1 秒都会得到 0 或负值。
    // elapsed <= 0 表示时钟回拨或仍在同一秒：保持原状，避免把过去的桶清零。
    if (elapsed <= 0) {  // 同一秒或稳态时钟异常回拨。
        return;  // 未知 topic 的解析失败直接忽略。
    }
    // 一次跨过整个窗口时逐秒清零没有意义，直接整体清零并把 epoch 对齐到 now。
    if (elapsed >= static_cast<long long>(kRateWindowSeconds)) {  // 跨越至少整个 10 秒窗口，所有旧桶都已失效。
        runtime.buckets.fill(0);  // 直接清零，无需逐秒循环。
        runtime.bucket_epoch = now;  // 重新建立基准；不足一秒的余量在此丢弃。
        runtime.bucket_index = 0;  // 回到 0 号桶。
        return;  // 未知 topic 不保存摘要。
    }
    // 否则逐秒推进：每前进一秒就把即将复用的旧桶清零，形成真正的滑动窗口。
    for (long long step = 0; step < elapsed; ++step) {  // 逐秒前进，elapsed 此时为 1~9。
        runtime.bucket_index = (runtime.bucket_index + 1) % kRateWindowSeconds;  // 环形前进到下一秒对应的桶。
        runtime.buckets[runtime.bucket_index] = 0;  // 只清空即将复用的桶，其他秒的计数保留。
    }
    // epoch 只前进整数秒，余下的不足 1 秒留到下次继续累计。
    runtime.bucket_epoch += std::chrono::seconds(elapsed);  // 基准推进完整 elapsed 秒，保留不足 1 秒的余数。
}

/**
 * @brief 由分桶求和得到最近 10 秒平均到达率（固定除以 10 秒，窗口未满时读数偏低）。
 * @param runtime 待求和的运行期状态。
 * @return 次/秒。
 */
[[nodiscard]] double ComputeRate(const TopicRuntime &runtime) {
    std::uint64_t total = 0;  // 窗口内到达总数使用 64 位累加，避免 32 位桶求和溢出。
    for (const std::uint32_t value : runtime.buckets) {  // 累加全部 10 个桶，包含当前秒和尚未过期的旧秒。
        total += value;  // 累加该秒到达数。
    }
    return static_cast<double>(total) / static_cast<double>(kRateWindowSeconds);  // 固定除以 10 得到次/秒；窗口未填满时结果会偏低。
}

}  // namespace

/**
 * @brief 记录一条已知 topic 到达（先推进时间桶再计数，保证落进 now 所在的秒）。
 * @note 未知 topic 直接返回，由 RecordUnknownTopic 负责统计。
 */
void RecordTopicArrival(const std::string_view topic) {
    const auto index = FindMetadataIndex(topic);  // 定位要更新摘要的已知 topic。
    if (!index.has_value()) {  // 未知或不在表中的 topic 不在此计数。
        // 未知 topic 走 RecordUnknownTopic
        return;  // 未知 topic 不保存摘要。
    }
    TopicRuntime &runtime = g_topic_runtime[*index];  // 取得对应运行期槽位的可变引用。
    const auto now = std::chrono::steady_clock::now();  // 所有 topic 共用一个快照时刻。
    AdvanceBuckets(runtime, now);  // 即使没有新消息也清理过期桶，使速率衰减。
    ++runtime.arrivals;  // 累计到达数 +1，包含随后可能解析失败的消息。
    ++runtime.buckets[runtime.bucket_index];  // 当前秒桶 +1，用于 10 秒速率。
    runtime.last_arrival = now;  // 记录最近到达的稳态时刻。
}

/**
 * @brief 记录一条已知 topic 的解析失败（protobuf 或 flat 雷达），未知 topic 不计入。
 * @note 只累加计数、不动速率桶：解析失败说明数据没进来，不应算作“有效到达”。
 */
void RecordParseFailure(const std::string_view topic) {
    const auto index = FindMetadataIndex(topic);  // 定位要更新摘要的已知 topic。
    if (!index.has_value()) {  // 未知或不在表中的 topic 不在此计数。
        return;  // 未知 topic 不保存摘要。
    }
    ++g_topic_runtime[*index].parse_failures;  // 只增加失败累计，不增加到达率；到达已在分发前单独计数。
}

// 未知 topic：只累计次数并覆盖保存最近一例名字，不建表项，防止任意 topic 撑爆内存。
void RecordUnknownTopic(const std::string_view topic) {
    ++g_unknown_topic_count;  // 未知消息次数 +1，不限制 topic 字符串种类。
    g_last_unknown_topic.assign(topic);  // 复制最近名字；旧名字被覆盖，避免长期累积外部 topic。
}

/**
 * @brief 保存一条消息的关键字段摘要（由 handler 生成），供 F3 页排障。
 * @note 每条到达都会覆盖，不做历史保留；未知 topic 直接忽略。
 */
void RecordTopicSummary(const std::string_view topic, std::string summary) {
    const auto index = FindMetadataIndex(topic);  // 定位要更新摘要的已知 topic。
    if (!index.has_value()) {  // 未知或不在表中的 topic 不在此计数。
        return;  // 未知 topic 不保存摘要。
    }
    g_topic_runtime[*index].last_summary = std::move(summary);  // 移动保存最近摘要，旧摘要被替换。
}

/**
 * @brief 生成一帧完整的协议运行期快照（累计量与摘要深拷贝，metadata 指向静态表）。
 * @note 会推进每个 topic 的时间桶，因此调用本身有副作用，勿在绘制循环里高频调用。
 */
ProtocolRuntimeSnapshot SnapshotProtocolRuntime() {
    ProtocolRuntimeSnapshot snapshot;  // 创建值初始化的返回快照。
    const auto metadata = protocol::AllMessageMetadata();  // 元数据 span 同时决定遍历数量与静态指针。
    const auto now = std::chrono::steady_clock::now();  // 所有 topic 共用一个快照时刻。
    for (std::size_t index = 0; index < metadata.size(); ++index) {  // 按相同下标遍历元数据与运行期数组。
        TopicRuntime &runtime = g_topic_runtime[index];  // 取得可变状态，因为推进时间桶会修改它。
        // 快照时也推进时间桶：某 topic 停止到达后，10 秒平均速率要自然衰减到 0。
        AdvanceBuckets(runtime, now);  // 即使没有新消息也清理过期桶，使速率衰减。
        TopicRuntimeSnapshot &entry = snapshot.topics[index];  // 引用返回值中的对应项。
        entry.metadata = &metadata[index];  // 只保存静态元数据指针，不复制字段定义。
        entry.arrivals = runtime.arrivals;  // 复制累计到达数。
        entry.parse_failures = runtime.parse_failures;  // 复制累计失败数。
        entry.last_arrival = runtime.last_arrival;  // 复制最近到达时刻。
        entry.arrival_rate_10s = ComputeRate(runtime);  // 基于推进后的桶计算次/秒。
        entry.last_summary = runtime.last_summary;  // 深拷贝摘要字符串，快照可脱离内部锁/生命周期使用。
    }
    snapshot.unknown_topic_count = g_unknown_topic_count;  // 复制未知 topic 累计。
    snapshot.last_unknown_topic = g_last_unknown_topic;  // 深拷贝最近未知名字。
    return snapshot;  // 按值返回整帧快照。
}

}  // namespace RoboGo::mqtt
