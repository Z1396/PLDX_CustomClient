// timed_state.cpp：下行数据时效表实现。
#include "state/timed_state.hpp"
#include <algorithm>

namespace RoboGo::state {

namespace {
constexpr auto kMinTimeout = std::chrono::milliseconds(120);
constexpr auto kMaxTimeout = std::chrono::milliseconds(3000);
// 纯触发式 topic（Event/PenaltyInfo/MapClickInfo/Radar 等）没有固定周期，
// 不能用“多久没来”判定过期；只在断链时标 Lost。24h 表示“不会自然过期”。
constexpr auto kTriggeredTimeout = std::chrono::hours(24);
}  // namespace

std::optional<std::size_t> TimedState::IndexOf(const std::string_view topic) {
    const auto metadata = protocol::AllMessageMetadata();
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        if (metadata[index].topic == topic) return index;
    }
    return std::nullopt;
}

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

void TimedState::MarkLost(const std::string_view topic) {
    const auto index = IndexOf(topic);
    if (!index.has_value()) return;
    TopicTiming &entry = entries_[*index];
    if (entry.count > 0) entry.lost = true;
}

void TimedState::MarkAllLost() {
    for (TopicTiming &entry : entries_) {
        if (entry.count > 0) entry.lost = true;
    }
}

void TimedState::Reset() { entries_.fill(TopicTiming{}); }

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
    if (view.age < std::chrono::milliseconds::zero()) view.age = std::chrono::milliseconds::zero();
    view.validity = view.age <= view.timeout ? DataValidity::Fresh : DataValidity::Stale;
    return view;
}

std::size_t TimedState::StaleCount(const TimePoint now) const {
    std::size_t count = 0;
    for (const protocol::MessageMetadata &metadata : protocol::AllMessageMetadata()) {
        const auto view = Query(metadata.topic, now);
        if (view.validity == DataValidity::Stale) ++count;
    }
    return count;
}

std::size_t TimedState::LostCount() const {
    std::size_t count = 0;
    for (const TopicTiming &entry : entries_) {
        if (entry.lost) ++count;
    }
    return count;
}

bool TimedState::HasData() const {
    return std::any_of(entries_.begin(), entries_.end(),
                       [](const TopicTiming &entry) { return entry.count > 0; });
}

std::chrono::milliseconds TimedState::TimeoutFor(const std::string_view topic) {
    const protocol::MessageMetadata *metadata = protocol::FindMessageMetadata(topic);
    if (metadata == nullptr) return kTriggeredTimeout;
    const double hz = metadata->max_hz > 0.0 ? metadata->max_hz : metadata->hz;
    if (hz <= 0.0) return kTriggeredTimeout;
    const auto timeout = std::chrono::milliseconds(static_cast<std::int64_t>(3000.0 / hz));
    return std::clamp(timeout, kMinTimeout, kMaxTimeout);
}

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
