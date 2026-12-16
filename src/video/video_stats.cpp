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
    // 已有采样且距最新采样点不足 50ms：只更新累计值，不新增点。
    if (size_ > 0 && now - samples_[(next_ + kCapacity - 1) % kCapacity].at < kSampleInterval) {
        // 50ms 内重复读取只更新最新采样的总数；时间戳必须保留首次建点时刻。
        // 不能改成 now：60fps 主循环每帧都刷新时间会让采样点永远不满足 50ms，
        // 环形缓冲只剩同一个点，1s/5s 窗口随之退化成极短区间。
        const std::size_t latest = (next_ + kCapacity - 1) % kCapacity;
        // 只刷新最新点的累计计数器，保留该点首次建立时的时间戳。
        samples_[latest].total = total;
        // 不推进 next_，也不增加有效样本数。
        return;
    }
    // 到达新的采样周期：在 next_ 位置写入“当前时刻 + 累计值”。
    samples_[next_] = Sample{now, total};
    // 写指针循环前移；kCapacity 为编译期常量，取模保证回绕。
    next_ = (next_ + 1) % kCapacity;
    // 缓冲区未填满时有效数量 +1；填满后覆盖最旧点，size_ 保持 kCapacity。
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
    // 至少需要两个点才能计算增量；窗口长度必须为正数。
    if (size_ < 2 || !(window_seconds > 0.0)) return 0.0;

    // 从环形缓冲最新项向前找：最后一个不晚于窗口起点的采样作为基线；
    // 找不到则使用窗口内最早采样（程序刚启动）。
    const std::size_t newest = (next_ + kCapacity - 1) % kCapacity;
    // 窗口长度转换为 duration<double>，再转成时钟精度用于计算 cutoff。
    const auto window = std::chrono::duration<double>(window_seconds);
    // 把请求窗口换算成稳态时钟时长，并用 now 反推窗口起点 cutoff。
    const TimePoint cutoff = now - std::chrono::duration_cast<Clock::duration>(window);

    // baseline 先默认最新点，随后在向前查找中更新。
    std::size_t baseline = newest;
    // 是否找到 cutoff 之前（含恰好等于）的采样。
    bool found = false;
    // steps 从 1 开始：newest 本身不需要再判断；最多回溯 size_-1 个点。
    for (std::size_t steps = 1; steps < size_; ++steps) {
        // 模运算计算 newest 之前 steps 个位置。
        const std::size_t index = (newest + kCapacity - steps) % kCapacity;
        // 暂存为候选基线；若该点仍晚于 cutoff，下一轮会继续向前。
        baseline = index;
        // 找到窗口起点之前的最后一个点：它的累计值作为差分基线。
        if (samples_[index].at <= cutoff) {
            // 该点是窗口起点之前（或恰好位于起点）的最后一个样本，可作为差分基线。
            found = true;
            // 已找到最靠近 cutoff 的旧样本，不再继续向更旧方向查找。
            break;
        }
    }
    // 启动历史不足一个窗口：使用有效样本中最早的点，按实际时长计算速率。
    if (!found) {
        // 历史尚不足一个窗口：回退到环形缓冲中现存最早的有效样本。
        baseline = (newest + kCapacity - (size_ - 1)) % kCapacity;
    }

    // first=基线采样，last=最新采样。
    const auto &first = samples_[baseline];
    // 最新样本提供累计增量的右端点。
    const auto &last = samples_[newest];
    // 计数器重置不产生负速率。
    if (last.total < first.total) return 0.0;
    // 用两个采样点的真实时间差作分母，而不是请求的 window 长度或采样个数。
    const double elapsed = std::chrono::duration<double>(last.at - first.at).count();
    // 时间差过小会导致除零或数值爆炸，直接返回 0。
    if (elapsed <= 1e-6) return 0.0;
    // 平均速率 = 累计值增量 / 实际经过秒数。
    return static_cast<double>(last.total - first.total) / elapsed;
}

// 清空全部采样并复位写指针：下次 Observe 重新建立基线（切换场景或计数器重置后调用）。
void SlidingRate::Reset() {
    // 清空所有时间戳与累计值，避免旧计数器参与下一轮速率计算。
    samples_.fill({});
    // 有效样本数归零，Rate 在重新积累两个点前返回 0。
    size_ = 0;
    // 写指针回到数组起点，下一次 Observe 建立首个基线。
    next_ = 0;
}

}  // namespace RoboGo::video
