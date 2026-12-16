// video_stats.hpp：可注入时间源的固定容量滑动速率计算器。
// 只保存累计计数器的周期采样，不分配内存；UI 线程每 50ms 追加一个采样。
//
// 上游：视频包、字节、帧等单调累计计数；下游：F12/性能面板的速率展示。
// 线程模型：实例无内部锁，约定由同一 UI/统计线程 Observe、Rate 和 Reset；
//           跨线程共享时必须由调用方外部同步。
// 不变量：样本按时间递增写入；计数器回退时速率返回 0；窗口分母使用真实样本时间差。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace RoboGo::video {

/**
 * @brief 固定 128 项环形采样的累计值速率计算器。
 * @note 不拥有计数器，也不自行读取系统计数；调用方负责周期性 Observe。
 */
class SlidingRate {
    // 公开时间类型、容量常量以及采样/速率/重置接口。
public:
    // 统一使用稳态时钟，避免系统时间回拨影响窗口时长。
    using Clock = std::chrono::steady_clock;
    // 注入的时间点类型，单元测试可构造任意时间序列。
    using TimePoint = Clock::time_point;

    // 环形缓冲容量：128 个采样；50ms 一个点约覆盖 6.4 秒，满足 5s 窗口。
    static constexpr std::size_t kCapacity = 128;
    // 最小采样间隔；间隔内 Observe 只更新最新累计值，不新增时间点。
    static constexpr auto kSampleInterval = std::chrono::milliseconds(50);

    /**
     * @brief 记录累计计数器采样。
     * @param total 必须单调不减的累计值；首次调用只建立基线。
     * @param now 采样时刻。
     */
    void Observe(std::uint64_t total, TimePoint now);

    /**
     * @brief 计算 now 之前 window_seconds 秒的平均每秒增量。
     * @param now 当前时刻；可晚于最后一个采样。
     * @param window_seconds 窗口长度（秒），必须大于 0。
     * @return 速率；启动不足一个窗口时按实际采样时长计算，样本不足或计数回退返回 0。
     */
    [[nodiscard]] double Rate(TimePoint now, double window_seconds) const;

    // 清空全部采样并复位写指针；下次 Observe 重新建立基线。
    void Reset();

    // 私有环形存储：采样数组、有效数量和下一次写入位置。
private:
    // 一个周期采样：时刻和该时刻的累计计数器值。
    struct Sample {
        // 采样首次建立的时间；50ms 内更新 total 时保持不变。
        TimePoint at{};
        // 累计值（总包数/总字节/总帧数等）。
        std::uint64_t total = 0;
    };

    // 固定容量环形数组，全程不分配堆内存。
    std::array<Sample, kCapacity> samples_{};
    // 当前有效采样数，最大为 kCapacity。
    std::size_t size_ = 0;
    // 下一次写入位置；达到末尾后回绕到 0。
    std::size_t next_ = 0;
};

}  // namespace RoboGo::video
