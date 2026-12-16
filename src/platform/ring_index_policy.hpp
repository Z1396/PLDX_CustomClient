// ring_index_policy.hpp：视频纹理环索引推进的纯函数，便于越界回归测试。
//
// 这些函数不保存当前索引，也不接触 Vulkan；实际上传、等待与状态推进由纹理管理器维护。
// 上游是视频帧上传成功/合并 pending 的状态转换，下游是 current/next 槽位与描述符查询。
#pragma once

// std::size_t：索引、容量及取模运算使用的无符号大小类型。
#include <cstddef>

// 平台层命名空间：视频纹理环策略属于平台渲染实现的一部分。
namespace RoboGo::platform {

/**
 * @brief 计算环形缓冲区中的下一个槽位。
 * @param current 当前槽位索引。
 * @param capacity 环的槽位总数。
 * @return capacity 大于 0 时返回 (current + 1) % capacity；容量为 0 时返回 0。
 * @note 容量为 0 的返回值只是防御性约定；合法环容量还应通过 ValidVideoRingCapacity 校验。
 */
// 上传成功后才推进；跳过/失败时调用方不得调用本函数。
[[nodiscard]] inline std::size_t NextVideoRingIndex(const std::size_t current,
                                                    // 参数续行：环容量。
                                                    const std::size_t capacity) {
    // 仅在容量非零时取模回绕；零容量直接返回 0，避免除零。
    return capacity > 0 ? (current + 1) % capacity : 0;
}

/**
 * @brief 判断视频环容量是否处于支持范围。
 * @param capacity 待校验的槽位数。
 * @return true=容量在 3 到 6（含边界）之间；false=过小或过大。
 * @note 下限保证多帧并行时仍有可复用槽位，上限与描述符池预留的最大视频槽数一致。
 */
[[nodiscard]] inline bool ValidVideoRingCapacity(const std::size_t capacity) {
    // 同时检查下限和上限，避免只校验非零而分配出不受支持的环。
    return capacity >= 3 && capacity <= 6;
}

// 结束平台层命名空间。
}  // namespace RoboGo::platform
