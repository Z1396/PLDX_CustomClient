// timed_state.cpp：下行数据时效表实现。
//
// 上游：各下行 handler 解析成功后调用 MarkUpdated，连接管理在断链/重连时调用 MarkLost/MarkAllLost；
// 下游：F3/自检页与规则模块读 Query 的同一份视图，避免把旧数据当成实时数据。
// 关键约束：只保存“时标 + 来源”，不存消息本体；表按元数据下标索引，未知 topic 一律忽略；
// 本类不做加锁，约定由 UI/主线程独占访问。
#include "state/timed_state.hpp"
#include <algorithm>

namespace RoboGo::state {

namespace {
// 超时窗口的钳制区间：下限防止高频 topic 因抖动一两个周期就被判过期，上限防止低频 topic
// 长时间收不到数据仍显示为实时。
constexpr auto kMinTimeout = std::chrono::milliseconds(120);
constexpr auto kMaxTimeout = std::chrono::milliseconds(3000);
// 纯触发式 topic（Event/PenaltyInfo/MapClickInfo/Radar 等）没有固定周期，
// 不能用“多久没来”判定过期；只在断链时标 Lost。24h 表示“不会自然过期”。
constexpr auto kTriggeredTimeout = std::chrono::hours(24);
}  // namespace

/**
 * @brief 在元数据表里定位 topic 下标；未知 topic 返回 nullopt（调用方据此静默忽略）。
 */
std::optional<std::size_t> TimedState::IndexOf(const std::string_view topic) {
    const auto metadata = protocol::AllMessageMetadata();
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        if (metadata[index].topic == topic) return index;
    }
    return std::nullopt;
}

/**
 * @brief 记一次成功更新：刷新时标、来源与计数，并清 lost 标志（断链恢复后下一条数据即回到 Fresh）。
 * @param topic 线上协议名，必须是元数据中的已知下行。
 */
void TimedState::MarkUpdated(const std::string_view topic, const DataSource source,
                             const TimePoint now) {
    const auto index = IndexOf(topic);
    // 未知 topic 由协议统计页单独处理
    if (!index.has_value()) return;
    TopicTiming &entry = entries_[*index];
    entry.updated_at = now;
    entry.source = source;
    ++entry.revision;
    ++entry.count;
    entry.lost = false;
}

/**
 * @brief 标记录一条 topic 失效（通常由断链触发）。
 * @param topic 线上协议名。
 * @note 只标记曾经收到过数据（count > 0）的 topic：从未到达的仍应显示 Unknown，
 *       否则“还没连上”和“连上后断了”在面板上无法区分。
 */
void TimedState::MarkLost(const std::string_view topic) {
    const auto index = IndexOf(topic);
    if (!index.has_value()) return;
    TopicTiming &entry = entries_[*index];
    if (entry.count > 0) entry.lost = true;
}

// 全表失效：链路断开时一次标记，规则同上（只动已有数据的 topic）。
void TimedState::MarkAllLost() {
    for (TopicTiming &entry : entries_) {
        if (entry.count > 0) entry.lost = true;
    }
}

// 换局/重新登录时整体清空：所有 topic 回到“从未收到”的 Unknown 状态。
void TimedState::Reset() { entries_.fill(TopicTiming{}); }

/**
 * @brief 查询某 topic 在 now 时刻的时效视图（未知 topic 返回默认视图：Unknown、timeout=0）。
 * @param now 判定时刻；默认取当前稳态时钟，测试可注入。
 * @note 判定顺序固定：从未到达 -> 显式失效 -> 按 age 与 timeout 比较，先短路可避免用无效时标算出巨大 age。
 */
TopicTimingView TimedState::Query(const std::string_view topic, const TimePoint now) const {
    TopicTimingView view;
    const auto index = IndexOf(topic);
    if (!index.has_value()) return view;

    view.timing = entries_[*index];
    view.timeout = TimeoutFor(topic);
    if (view.timing.count == 0) {
        view.validity = DataValidity::Unknown;
        return view;
    }
    if (view.timing.lost) {
        view.validity = DataValidity::Lost;
        return view;
    }
    view.age = std::chrono::duration_cast<std::chrono::milliseconds>(now - view.timing.updated_at);
    // 注入的 now 可能早于 updated_at（测试/时钟调整），负值统一钳到 0，避免面板显示负数。
    if (view.age < std::chrono::milliseconds::zero()) view.age = std::chrono::milliseconds::zero();
    // 边界取等号算实时：恰好等于 timeout 时仍在容忍范围内。
    view.validity = view.age <= view.timeout ? DataValidity::Fresh : DataValidity::Stale;
    return view;
}

/**
 * @brief 统计“曾有数据但已过期”的 topic 数量。
 * @param now 判定时刻。
 * @return Stale 条数；Lost 不计入（它由 LostCount 单独统计）。
 */
std::size_t TimedState::StaleCount(const TimePoint now) const {
    std::size_t count = 0;
    for (const protocol::MessageMetadata &metadata : protocol::AllMessageMetadata()) {
        const auto view = Query(metadata.topic, now);
        if (view.validity == DataValidity::Stale) ++count;
    }
    return count;
}

// 当前被标记为失效的 topic 数量（断链后为“曾有数据且已标记”的条数）。
std::size_t TimedState::LostCount() const {
    std::size_t count = 0;
    for (const TopicTiming &entry : entries_) {
        if (entry.lost) ++count;
    }
    return count;
}

// 是否至少有一条 topic 收到过数据：用于区分“还没连上”和“连上但某类数据没来”。
bool TimedState::HasData() const {
    return std::any_of(entries_.begin(), entries_.end(),
                       [](const TopicTiming &entry) { return entry.count > 0; });
}

/**
 * @brief 按元数据频率推导某个 topic 的超时窗口。
 * @param topic 线上协议名。
 * @return 毫秒级超时；触发式或未知 topic 返回 24h（表示不会自然过期）。
 * @note 取 3 个周期（3000/hz）留出丢包与调度抖动余量，再钳制到 120ms~3s；
 *       优先用 max_hz（最小周期），频率为 0 时回落到 hz。
 */
std::chrono::milliseconds TimedState::TimeoutFor(const std::string_view topic) {
    const protocol::MessageMetadata *metadata = protocol::FindMessageMetadata(topic);
    if (metadata == nullptr) return kTriggeredTimeout;
    const double hz = metadata->max_hz > 0.0 ? metadata->max_hz : metadata->hz;
    if (hz <= 0.0) return kTriggeredTimeout;
    const auto timeout = std::chrono::milliseconds(static_cast<std::int64_t>(3000.0 / hz));
    return std::clamp(timeout, kMinTimeout, kMaxTimeout);
}

// 数据来源 -> 中文短名，供 F3 页的“来源”列显示。
const char *ToString(const DataSource source) {
    switch (source) {
        case DataSource::Referee: return "裁判系统";
        case DataSource::Operator: return "操作手";
        case DataSource::TeamShared: return "队内共享";
        case DataSource::Simulator: return "模拟器";
        case DataSource::Unknown: break;
    }
    return "未知";
}

// 时效状态 -> 中文短名；“实时/过期/失效”是面板上的固定文案，勿随意改动。
const char *ToString(const DataValidity validity) {
    switch (validity) {
        case DataValidity::Fresh: return "实时";
        case DataValidity::Stale: return "过期";
        case DataValidity::Lost: return "失效";
        case DataValidity::Unknown: break;
    }
    return "未知";
}

}  // namespace RoboGo::state
