// gpu_timing_types.hpp：跨渲染后端/纹理模块传递的可选 timestamp 查询参数。
#pragma once

#include <cstdint>
#include <vulkan/vulkan.h>

namespace RoboGo::platform::detail {

struct GpuTimingTargets {
    VkQueryPool pool = VK_NULL_HANDLE;
    std::uint32_t first_query = 0;
    float timestamp_period = 0.0f;
};

}  // namespace RoboGo::platform::detail
