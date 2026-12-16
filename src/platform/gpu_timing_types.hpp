// gpu_timing_types.hpp：跨渲染后端/纹理模块传递的可选 timestamp 查询参数。
//
// 该结构是非拥有型视图：查询池由 GpuTimestampPool 创建和销毁，纹理模块只在录制
// 上传命令期间使用句柄与起始编号，不能自行销毁查询池。
#pragma once

// std::uint32_t：查询编号使用固定宽度无符号整数。
#include <cstdint>
// Vulkan 类型：VkQueryPool 句柄。
#include <vulkan/vulkan.h>

// platform::detail：不对外暴露的渲染内部类型。
namespace RoboGo::platform::detail {

// 一次视频上传录制所需的 timestamp 查询上下文；池为空表示本次不记录上传耗时。
struct GpuTimingTargets {
    // 时间戳查询池；VK_NULL_HANDLE 表示未启用或初始化失败。
    VkQueryPool pool = VK_NULL_HANDLE;
    // 当前帧上传区间的起始 query；约定 first_query 为 begin，first_query + 1 为 end。
    std::uint32_t first_query = 0;
    // 物理设备报告的 timestampPeriod，单位为纳秒/tick；0 表示无法换算。
    float timestamp_period = 0.0f;
};

// 结束内部实现命名空间。
}  // namespace RoboGo::platform::detail
