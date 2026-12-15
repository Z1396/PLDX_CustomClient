// video_flow_policy.hpp：视频热路径的无副作用队列/上传判定。
#pragma once

#include <cstddef>

namespace RoboGo::app {

// 已排队帧数达到高水位时，新解码帧应在 YUV→RGBA 转换前丢弃。
// 使用 >=：水位 2 表示队列里已有 2 帧时，第 3 帧不再做昂贵转换。
[[nodiscard]] inline bool ShouldDropBeforeConvert(const std::size_t queued_frames,
                                                  const std::size_t drop_watermark) {
    return drop_watermark > 0 && queued_frames >= drop_watermark;
}

// 时间线等待结果：超时是正常背压，设备错误不能被当成“忙”吞掉。
enum class UploadWaitResult {
    Ready,
    Timeout,
    DeviceError,
    NotSupported,
};

// 把 Vulkan 等待结果映射为三态；传入的 vulkan_result 保持为 int，避免头文件依赖 Vulkan。
// 0=VK_SUCCESS，2=VK_TIMEOUT；调用方在其他负值/错误时进入设备错误分支。
[[nodiscard]] inline UploadWaitResult ClassifyUploadWait(const int vulkan_result,
                                                         const bool timeline_supported) {
    if (!timeline_supported) return UploadWaitResult::NotSupported;
    if (vulkan_result == 0) return UploadWaitResult::Ready;
    if (vulkan_result == 2) return UploadWaitResult::Timeout;
    return UploadWaitResult::DeviceError;
}

}  // namespace RoboGo::app
