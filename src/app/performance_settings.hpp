// performance_settings.hpp：不依赖协议/ImGui 的性能与诊断配置。
#pragma once

#include <string>

namespace RoboGo::app {

// 所有数值由 config/launch 加载层完成范围校验；协议常量与指令约束不得迁入。
struct PerformanceSettings {
    // 动态视频纹理环槽数；默认 4，弱 GPU 可设为 3。
    int video_ring_size = 4;
    // 显示队列达到该深度时，在 YUV→RGBA 转换前丢帧。
    int video_drop_watermark = 2;
    // 上传槽时间线等待预算（毫秒）；0 表示不等待，最大 1ms。
    double upload_wait_ms = 1.0;
    // Vulkan 呈现模式：fifo/fifo_relaxed/mailbox/immediate。
    std::string present_mode = "fifo";
    // 交换链最小图像数；实际图像数由驱动决定。
    int swapchain_min_images = 2;
    // MQTT 下行队列上限与每帧最多处理条数。
    int mqtt_queue_capacity = 4096;
    int mqtt_messages_per_frame = 2048;
    // 指标 JSONL：默认关闭，后台线程写文件并按大小轮转。
    bool metrics_jsonl = false;
    std::string metrics_path = "logs/metrics.jsonl";
    int metrics_interval_ms = 1000;
    int metrics_max_bytes = 8 * 1024 * 1024;
    int metrics_backup_count = 3;
    // GPU timestamp 查询默认关闭，避免额外读回影响常规帧率。
    bool gpu_timestamps = false;
    // 实验性：视频上传拷贝并入主渲染提交；默认关闭，fence 回退不适用。
    bool merge_upload_render = false;
    // 零拷贝策略：auto/off/on；on 在不支持时仍必须安全回退并记录原因。
    std::string video_zero_copy = "auto";
};

}  // namespace RoboGo::app
