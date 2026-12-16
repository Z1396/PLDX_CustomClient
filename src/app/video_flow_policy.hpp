// video_flow_policy.hpp：视频热路径的无副作用队列/上传判定。
// 职责：把“转换前是否丢帧”和“Vulkan 等待结果如何分类”提炼为纯函数与枚举。
// 线程模型：不保存共享状态，可被解码线程、主线程或测试并发调用。
// 关键不变量：函数只依据入参返回结果，不修改队列、不等待 GPU、不访问 Vulkan 类型；
//   高水位为 0 时显式关闭提前丢帧，时间线不支持时优先返回 NotSupported。
// 上下游：上游为视频解码线程的队列深度和平台等待结果，下游为转换/上传流程的分支决策；不直接操作队列或 GPU。

#pragma once

// std::size_t：队列深度与高水位的无符号计数类型。
#include <cstddef>

namespace RoboGo::app {

/**
 * @brief 判断新解码帧是否应在 YUV→RGBA 转换前丢弃。
 * @param queued_frames 当前队列近似积压帧数。
 * @param drop_watermark 开始提前丢帧的高水位；0 表示禁用该策略。
 * @return true=达到启用条件，应跳过本帧转换；false=水位为 0 或积压尚未达到阈值。
 * @note 使用 >=：水位 2 表示队列已有 2 帧时，第 3 帧不再做昂贵转换。
 *       本函数只做判定，不执行丢帧、不修改解码器，也不更新性能计数。
 */
[[nodiscard]] inline bool ShouldDropBeforeConvert(const std::size_t queued_frames,
                                                  // 参数续行：丢帧水位阈值。
                                                  const std::size_t drop_watermark) {
    // 第一项区分“禁用”与启用；第二项在达到高水位时成立。
    // && 短路保证水位为 0 时不会把任何非负队列深度误判为达到丢帧条件。
    return drop_watermark > 0 && queued_frames >= drop_watermark;
}

/**
 * @brief GPU 上传时间线等待结果的应用层分类。
 * @note Timeout 是正常背压；DeviceError 必须与“忙”区分，不能被静默当成超时或跳过。
 */
enum class UploadWaitResult {
    /// @brief 等待满足，可继续后续上传/同步流程。
    Ready,
    /// @brief 在预算时间内未完成，属于可恢复的忙/背压状态。
    Timeout,
    /// @brief Vulkan 返回了未映射的错误或其他失败状态。
    DeviceError,
    /// @brief 当前不支持时间线等待，调用方应走其他同步路径。
    NotSupported,
};

/**
 * @brief 将 Vulkan 等待结果映射为应用层枚举。
 * @param vulkan_result 原始 VkResult 的整数值，避免头文件依赖 Vulkan。
 * @param timeline_supported 是否支持并启用了时间线等待。
 * @return 不支持时间线时返回 NotSupported；否则 0 返回 Ready、2 返回 Timeout，
 *         其他值返回 DeviceError。
 * @note 常量 0 对应 VK_SUCCESS，2 对应 VK_TIMEOUT。
 *       即使 vulkan_result 为 0，只要 timeline_supported=false，也优先报告 NotSupported。
 */
[[nodiscard]] inline UploadWaitResult ClassifyUploadWait(const int vulkan_result,
                                                         // 参数续行：是否支持 timeline 信号量。
                                                         const bool timeline_supported) {
    // 同步路径不可用是首要事实：不解释等待结果，交由调用方选择回退方案。
    if (!timeline_supported) return UploadWaitResult::NotSupported;
    // VK_SUCCESS：等待已完成。
    if (vulkan_result == 0) return UploadWaitResult::Ready;
    // VK_TIMEOUT：预算内未完成，按正常背压处理。
    if (vulkan_result == 2) return UploadWaitResult::Timeout;
    // 其余值包括错误及未识别结果，统一进入设备错误分支，避免被当成“忙”吞掉。
    return UploadWaitResult::DeviceError;
}

}  // namespace RoboGo::app
