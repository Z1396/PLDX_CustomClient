// gpu_timestamps.hpp：可选 Vulkan timestamp query 的纯换算与容量策略。
#pragma once

#include <cstdint>

namespace RoboGo::platform {

// timestampPeriod 单位为 ns/tick；返回毫秒，period=0 视为不可用。
[[nodiscard]] inline double TimestampTicksToMilliseconds(const std::uint64_t begin,
                                                         const std::uint64_t end,
                                                         const float timestamp_period) {
    if (!(timestamp_period > 0.0f) || end < begin) return -1.0;
    return static_cast<double>(end - begin) * static_cast<double>(timestamp_period) / 1'000'000.0;
}

// 每帧两个区间（upload/render），每区间 begin/end 两个 query。
[[nodiscard]] inline constexpr std::uint32_t QueriesPerFrame() { return 4; }
[[nodiscard]] inline constexpr std::uint32_t QueryPoolCount(const std::uint32_t frames) {
    return frames * QueriesPerFrame();
}

}  // namespace RoboGo::platform
