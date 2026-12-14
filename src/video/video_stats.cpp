#include "video/video_stats.hpp"
#include <algorithm>
#include <cmath>

namespace RoboGo::video {

void SlidingRate::Observe(const std::uint64_t total, const TimePoint now) {
    if (size_ > 0 && now - last_observe_ < kSampleInterval) {
        // 50ms 内重复读取只更新最新采样的总数，避免测试/UI 每帧追加同一时刻的重复点。
        const std::size_t latest = (next_ + kCapacity - 1) % kCapacity;
        samples_[latest].total = total;
        samples_[latest].at = now;
        last_observe_ = now;
        return;
    }
    samples_[next_] = Sample{now, total};
    next_ = (next_ + 1) % kCapacity;
    if (size_ < kCapacity) ++size_;
    last_observe_ = now;
}

double SlidingRate::Rate(const TimePoint now, const double window_seconds) const {
    if (size_ < 2 || !(window_seconds > 0.0)) return 0.0;

    // 从环形缓冲最新项向前找：最后一个不晚于窗口起点的采样作为基线；
    // 找不到则使用窗口内最早采样（程序刚启动）。
    const std::size_t newest = (next_ + kCapacity - 1) % kCapacity;
    const auto window = std::chrono::duration<double>(window_seconds);
    const TimePoint cutoff = now - std::chrono::duration_cast<Clock::duration>(window);

    std::size_t baseline = newest;
    bool found = false;
    for (std::size_t steps = 1; steps < size_; ++steps) {
        const std::size_t index = (newest + kCapacity - steps) % kCapacity;
        baseline = index;
        if (samples_[index].at <= cutoff) {
            found = true;
            break;
        }
    }
    if (!found) {
        baseline = (newest + kCapacity - (size_ - 1)) % kCapacity;
    }

    const auto &first = samples_[baseline];
    const auto &last = samples_[newest];
    // 计数器重置不产生负速率。
    if (last.total < first.total) return 0.0;
    const double elapsed = std::chrono::duration<double>(last.at - first.at).count();
    if (elapsed <= 1e-6) return 0.0;
    return static_cast<double>(last.total - first.total) / elapsed;
}

void SlidingRate::Reset() {
    samples_.fill({});
    size_ = 0;
    next_ = 0;
    last_observe_ = {};
}

}  // namespace RoboGo::video
