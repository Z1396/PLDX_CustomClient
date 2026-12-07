// event_dedup.cpp：EventDeduplicator 实现。
#include "mqtt/event_dedup.hpp"
namespace RoboGo::mqtt {

bool EventDeduplicator::ShouldProcess(const std::string_view payload, const TimePoint now) {
    // 1) 命中窗口内的相同 payload：视为重投，不处理。
    for (const auto &entry : entries_) {
        if (entry.used && entry.payload == payload && now - entry.at <= kWindow) {
            return false;
        }
    }
    // 2) 写入环形槽位；旧条目被覆盖即自然淘汰。
    entries_[next_] = Entry{std::string(payload), now, true};
    next_ = (next_ + 1) % kCapacity;
    return true;
}

void EventDeduplicator::Reset() {
    for (auto &entry : entries_) {
        entry = Entry{};
    }
    next_ = 0;
}

}  // namespace RoboGo::mqtt
