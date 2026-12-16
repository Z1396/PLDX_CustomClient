/**
 * @file reconnect_backoff.hpp
 * @brief MQTT 重连退避策略：把连续失败次数映射为下一次重连前的等待时间。
 *
 * 职责：
 * - 仅计算等待时长，不持有定时器、连接对象或失败计数；
 * - 纯函数、无状态、无 IO，可在 IO 线程调用，也可直接用于单元测试。
 *
 * 不变量：
 * - 首次失败等待 100ms，随后逐次翻倍；
 * - 最终等待时间不超过 5000ms；
 * - 调用方在连接并完成订阅后自行把失败计数复位，本文件不决定何时复位。
 */
// 头文件防重包含：预处理后同一翻译单元只展开一次。
#pragma once

// std::chrono::milliseconds：退避时长的类型。
#include <chrono>
// std::uint32_t：连续失败次数与移位上限的类型。
#include <cstdint>

// IO 层命名空间：MQTT、串口与指令服务均属于这一层。
namespace RoboGo::io {

/** @brief 第一次重连失败后的基础等待时间：100ms。 */
inline constexpr std::chrono::milliseconds kReconnectBackoffInitial{100};

/** @brief 退避上限：无论失败多少次，单次等待都不超过 5s。 */
inline constexpr std::chrono::milliseconds kReconnectBackoffMax{5000};

/**
 * @brief 指数移位的最大次数，避免失败次数过大导致无符号移位未定义。
 * @note failures=1 时 shift=0；failures>=7 时 shift 被钳制为 6。
 *       100ms × 2^6 = 6400ms，随后由 kReconnectBackoffMax 截断为 5000ms。
 */
inline constexpr std::uint32_t kReconnectBackoffMaxShift = 6;

/**
 * @brief 根据连续失败次数计算下一次重连等待时间。
 * @param failures 连续失败次数；按约定从 1 开始，0 也按首次失败处理。
 * @return 100ms 起指数增长、最大 5000ms 的等待时长。
 * @note 不修改任何外部计数；失败次数的累加、连接成功后的复位由调用方负责。
 */
[[nodiscard]] inline std::chrono::milliseconds ComputeReconnectDelay(std::uint32_t failures) {
    // 兼容调用方以 0 表示“尚未失败/第一次计算”的情况，统一按首次失败处理。
    if (failures == 0) failures = 1;
    // failures-1 是指数；达到上限后不再继续移位，防止溢出以及移位位数过宽。
    // 计算指数位移：失败次数减一后钳制到 [0, 6]，兼顾首次失败与极大计数。
    const std::uint32_t shift = failures - 1 >= kReconnectBackoffMaxShift
                                    // 条件续行：失败次数超过最大移位时取上限。
                                    ? kReconnectBackoffMaxShift
                                    // 条件续行：否则取 failures - 1。
                                    : failures - 1;
    // 基础时长乘以 2^shift；shift 最大为 6，当前类型不会发生移位溢出。
    const auto scaled = kReconnectBackoffInitial * (1u << shift);
    // 超过 5s 则截断到 5s；否则保持毫秒精度返回。
    // 三元表达式只选择上限值或换算后的时长，不改变调用方的失败计数。
    return scaled > kReconnectBackoffMax ? kReconnectBackoffMax
                                         // 条件续行：按指数缩放后转为毫秒。
                                         : std::chrono::duration_cast<std::chrono::milliseconds>(scaled);
}

}  // namespace RoboGo::io
