// video_stats.cpp：固定容量环形采样的滑动速率计算（无锁、无堆分配）。
//
// 用法：调用方（UI 线程）周期把单调累计计数器交给 Observe，再用 Rate 取窗口平均速率；
// 窗口长度由调用方决定，基线取"窗口起点之前的最后一个采样"，因此不要求采样间隔恒定。
// 线程约束：实例自身不加锁，约定只在同一线程读写；跨线程共享需调用方外部同步。
#include "video/video_stats.hpp"
#include <algorithm>
#include <cmath>

namespace RoboGo::video {

/**
 * @brief 记录一次累计计数器采样。
 * @param total 累计值（包/字节/帧数等），必须单调不减，否则 Rate 会判为回退并返回 0。
 * @param now 采样时刻（单调时钟），由调用方注入以便单元测试替换时间源。
 * @note 50ms 内的重复采样不新增点，只覆盖最新点的数值与时刻：UI 每帧调用而统计周期更长，
 *       若每个调用都追加采样，环形缓冲很快被同一瞬间的点挤满，窗口基线失去意义。
 * @note 缓冲满后覆盖最旧采样，全程不分配内存，可在绘制路径上安全调用。
 */
void SlidingRate::Observe(const std::uint64_t total, const TimePoint now) {
    if (size_ > 0 && now - samples_[(next_ + kCapacity - 1) % kCapacity].at < kSampleInterval) {
        // 50ms 内重复读取只更新最新采样的总数；时间戳必须保留首次建点时刻。
        // 不能改成 now：60fps 主循环每帧都刷新时间会让采样点永远不满足 50ms，
        // 环形缓冲只剩同一个点，1s/5s 窗口随之退化成极短区间。
        const std::size_t latest = (next_ + kCapacity - 1) % kCapacity;
        samples_[latest].total = total;
        return;
    }
    samples_[next_] = Sample{now, total};
    next_ = (next_ + 1) % kCapacity;
    if (size_ < kCapacity) ++size_;
}

/**
 * @brief 计算最近 window_seconds 秒内的平均每秒增量。
 * @param now 当前时刻，可晚于最后一次采样（UI 绘制时刻与采样时刻不同步）。
 * @param window_seconds 窗口长度（秒）；<=0 视为非法，返回 0。
 * @return 每秒增量；采样不足 2 个、计数回退或窗口内时长过短时返回 0。
 * @note 用真实时间差而非采样个数做分母，因此采样不及时也不会把速率算高。
 */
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

// 清空全部采样并复位写指针：下次 Observe 重新建立基线（切换场景或计数器重置后调用）。
void SlidingRate::Reset() {
    samples_.fill({});
    size_ = 0;
    next_ = 0;
}

}  // namespace RoboGo::video
