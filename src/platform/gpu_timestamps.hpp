// gpu_timestamps.hpp：可选 Vulkan timestamp query 的纯换算与容量策略。
//
// 本文件不调用 Vulkan API，只定义 tick 到毫秒的换算，以及每帧查询数量的编译期规则。
#pragma once

// std::uint32_t / std::uint64_t：查询编号、帧数与时间戳值的固定宽度类型。
#include <cstdint>

// 平台层命名空间：GPU 计时策略供后端和测试共同使用。
namespace RoboGo::platform {

/**
 * @brief 将一对 Vulkan 时间戳的 tick 差换算为毫秒。
 * @param begin 区间开始时间戳。
 * @param end 区间结束时间戳。
 * @param timestamp_period 物理设备的 timestampPeriod，单位 ns/tick。
 * @return 非负耗时（毫秒）；period 非正或 end < begin 时返回 -1.0 表示无效。
 * @note 使用 double 保存结果，避免先做整数除法损失精度；不处理队列时间戳回绕。
 */
// timestampPeriod 单位为 ns/tick；返回毫秒，period=0 视为不可用。
[[nodiscard]] inline double TimestampTicksToMilliseconds(const std::uint64_t begin,
                                                         // 参数续行：结束 tick。
                                                         const std::uint64_t end,
                                                         // 参数续行：纳秒/tick 周期。
                                                         const float timestamp_period) {
    // period 必须为正，且结束值不能小于开始值；任一不满足都不产生误导性的负耗时。
    if (!(timestamp_period > 0.0f) || end < begin) return -1.0;
    // tick 差乘以 ns/tick 得到纳秒，再除以 1,000,000 转为毫秒。
    return static_cast<double>(end - begin) * static_cast<double>(timestamp_period) / 1'000'000.0;
}

// 每帧两个区间（upload/render），每区间 begin/end 两个 query。
/** @brief 返回每个帧槽固定的四个 query。 */
[[nodiscard]] inline constexpr std::uint32_t QueriesPerFrame() { return 4; }

/**
 * @brief 计算指定帧数所需的 query 总数。
 * @param frames 查询池要覆盖的帧槽数量。
 * @return frames × 每帧 4 个 query；调用方负责保证乘法不溢出且数量符合设备限制。
 */
[[nodiscard]] inline constexpr std::uint32_t QueryPoolCount(const std::uint32_t frames) {
    // 每个帧槽都有独立的 upload 与 render begin/end 查询。
    return frames * QueriesPerFrame();
}

// 结束平台层命名空间。
}  // namespace RoboGo::platform
