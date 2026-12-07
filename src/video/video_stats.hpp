// video_stats.hpp：可注入时间源的固定容量滑动速率计算器。
// 只保存累计计数器的周期采样，不分配内存；UI 线程每 50ms 追加一个采样。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace RoboGo::video {

class SlidingRate {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr std::size_t kCapacity = 128;
    static constexpr auto kSampleInterval = std::chrono::milliseconds(50);

    // total 必须是单调累计值；首次调用只建立基线。
    void Observe(std::uint64_t total, TimePoint now);

    // 返回 now 之前 window_seconds 秒的平均每秒增量。启动不足一个窗口时按实际时长计算。
    [[nodiscard]] double Rate(TimePoint now, double window_seconds) const;

    void Reset();

private:
    struct Sample {
        TimePoint at{};
        std::uint64_t total = 0;
    };

    std::array<Sample, kCapacity> samples_{};
    std::size_t size_ = 0;
    std::size_t next_ = 0;
    TimePoint last_observe_{};
};

}  // namespace RoboGo::video
