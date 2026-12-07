// event_dedup.hpp：触发式下行消息的短期去重。
//
// QoS1 是「至少一次」：断线重连或 PUBACK 丢失时 broker 会重投同一条 PUBLISH。
// 状态快照消息（GameStatus 等）重复覆盖无害，但 Event 会重复写日志、弹 Toast，
// 所以这里按「完整 payload + 到达时间窗口」去重，而不是只看 event_id。
//
// 只保留最近几个事件，窗口 1 秒：同一事件内容在 1 秒内重复到达几乎只可能是重投；
// 超过窗口后允许再次处理，避免把合法的连续同值事件永久吞掉。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>

namespace RoboGo::mqtt {

class EventDeduplicator {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr std::size_t kCapacity = 16;
    static constexpr auto kWindow = std::chrono::seconds(1);

    // 返回 true 表示应当处理；false 表示窗口内收到完全相同的 payload（重投）。
    bool ShouldProcess(std::string_view payload, TimePoint now);

    void Reset();

private:
    struct Entry {
        std::string payload;
        TimePoint at{};
        bool used = false;
    };
    std::array<Entry, kCapacity> entries_{};
    std::size_t next_ = 0;
};

}  // namespace RoboGo::mqtt
