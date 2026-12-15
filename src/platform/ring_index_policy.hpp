// ring_index_policy.hpp：视频纹理环索引推进的纯函数，便于越界回归测试。
#pragma once

#include <cstddef>

namespace RoboGo::platform {

// 上传成功后才推进；跳过/失败时调用方不得调用本函数。
[[nodiscard]] inline std::size_t NextVideoRingIndex(const std::size_t current,
                                                    const std::size_t capacity) {
    return capacity > 0 ? (current + 1) % capacity : 0;
}

[[nodiscard]] inline bool ValidVideoRingCapacity(const std::size_t capacity) {
    return capacity >= 3 && capacity <= 6;
}

}  // namespace RoboGo::platform
