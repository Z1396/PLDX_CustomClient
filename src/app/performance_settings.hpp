// performance_settings.hpp：不依赖协议/ImGui 的性能与诊断配置。
//
// 来源：config.toml 的 [mqtt]/[video]/[render]/[metrics] 节；
//       LoadPerformanceSettings 会完成类型解析与范围校验。
// 线程模型：启动时加载，之后作为 LaunchOptions 的一部分只读传递。
#pragma once

// std::string：呈现模式、指标路径、零拷贝策略等文本值。
#include <string>

namespace RoboGo::app {

// 所有数值由 config/launch 加载层完成范围校验；协议常量与指令约束不得迁入。
struct PerformanceSettings {
    // 动态视频纹理环槽数；范围 3~6，默认 4，弱 GPU 可设为 3。
    int video_ring_size = 4;
    // 显示队列达到该深度时，在 YUV→RGBA 转换前丢帧；范围 1~3，默认 2。
    int video_drop_watermark = 2;
    // 上传槽时间线等待预算（毫秒）；0~1.0，默认 1.0；0 表示不等待。
    double upload_wait_ms = 1.0;
    // Vulkan 呈现模式：fifo/fifo_relaxed/mailbox/immediate；非法值回退 fifo。
    std::string present_mode = "fifo";
    // 交换链最小图像数；范围 2~4，默认 2；实际图像数由驱动决定。
    int swapchain_min_images = 2;
    // MQTT 下行队列容量；范围 1~65536，默认 4096。
    int mqtt_queue_capacity = 4096;
    // 每帧最多处理的下行消息条数；范围 1~65536，默认 2048。
    int mqtt_messages_per_frame = 2048;
    // 指标 JSONL 总开关；默认关闭，避免磁盘开销。
    bool metrics_jsonl = false;
    // JSONL 文件路径；空字符串在校验时回退 logs/metrics.jsonl。
    std::string metrics_path = "logs/metrics.jsonl";
    // 指标写入间隔（毫秒）；范围 200~60000，默认 1000。
    int metrics_interval_ms = 1000;
    // 单个指标文件字节上限；范围 1KB~1GB，默认 8MB，超过后轮转。
    int metrics_max_bytes = 8 * 1024 * 1024;
    // 保留的轮转备份数量；范围 0~10，默认 3。
    int metrics_backup_count = 3;
    // GPU timestamp 查询开关；默认关闭，避免额外查询/读回开销。
    bool gpu_timestamps = false;
    // 实验性：视频上传拷贝并入主渲染提交；默认关闭，fence 回退仍独立提交。
    bool merge_upload_render = false;
    // 零拷贝策略：auto/off/on；非法值回退 auto，不支持时仍安全回退 CPU 并记录原因。
    std::string video_zero_copy = "auto";
};

}  // namespace RoboGo::app
