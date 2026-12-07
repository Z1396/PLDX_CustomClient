// reconnect_backoff.hpp：MQTT 重连退避策略（纯函数，可注入失败次数做单元测试）。
// 设计：100ms 起、每次失败翻倍、上限 5s；连接并完成订阅后由调用方复位失败计数。
#pragma once

#include <chrono>
#include <cstdint>

namespace RoboGo::io {

inline constexpr std::chrono::milliseconds kReconnectBackoffInitial{100};
inline constexpr std::chrono::milliseconds kReconnectBackoffMax{5000};
// 连续失败达到该次数后保持 5s，避免定时器精度导致的无限增长。
inline constexpr std::uint32_t kReconnectBackoffMaxShift = 6;

// failures 从 1 开始（第 1 次失败返回 100ms）。参数 <=0 按首次处理。
[[nodiscard]] inline std::chrono::milliseconds ComputeReconnectDelay(std::uint32_t failures) {
    if (failures == 0) failures = 1;
    const std::uint32_t shift = failures - 1 >= kReconnectBackoffMaxShift
                                    ? kReconnectBackoffMaxShift
                                    : failures - 1;
    const auto scaled = kReconnectBackoffInitial * (1u << shift);
    return scaled > kReconnectBackoffMax ? kReconnectBackoffMax
                                         : std::chrono::duration_cast<std::chrono::milliseconds>(scaled);
}

}  // namespace RoboGo::io
