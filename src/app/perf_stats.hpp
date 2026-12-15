// perf_stats.hpp：运行期性能指标采集（渲染耗时、视频全链路计数/速率/帧龄、队列深度）。
// 设计原则：写入方只做原子计数或单次时间戳计算；主循环每帧推进速率采样，UI 按固定间隔取快照。
// 速率窗口的分桶只在 TickRates（主线程）中维护，快照只读；视频热路径不加锁、不分配内存。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]
#include "video/video_stats.hpp"
#include "video/video_types.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>

namespace RoboGo::app::perf {

// 一次快照：供性能面板一次性读取，避免面板绘制期间数值跳变。
struct Metrics {
    // 解码 send/receive 耗时（不含 YUV 转换）
    double decode_ms = 0.0;
    // YUV->RGBA 转换耗时
    double convert_ms = 0.0;
    // 纹理上传耗时（含等待拷贝完成的 GPU 时间）
    double upload_ms = 0.0;
    // 界面构建耗时
    double ui_ms = 0.0;
    // 整帧耗时
    double frame_ms = 0.0;
    // 主线程纯 CPU 耗时（事件泵 -> ImGui::Render，不含 Present 等待）
    double main_cpu_ms = 0.0;
    // 渲染帧率（由整帧 EMA 反推，保留用于兼容旧展示）
    float fps = 0.0f;
    // 实测 RenderFrame 提交次数/秒（1s/5s 窗口，每帧推进采样，不依赖面板是否打开）
    double render_fps_1s = 0.0;
    double render_fps_5s = 0.0;
    // Present/驱动等待的近似值：frame_ms - main_cpu_ms，可能包含 GPU 与窗口系统等待，
    // 不是精确的 Present 函数耗时。
    double present_wait_ms = 0.0;

    // 最近 256 个样本的分位数：滑动平均值会被偶发尖峰/低负载稀释，长尾必须看 P95/P99。
    double decode_p95 = 0.0;
    double decode_p99 = 0.0;
    double convert_p95 = 0.0;
    double convert_p99 = 0.0;
    double upload_p95 = 0.0;
    double upload_p99 = 0.0;
    double ui_p95 = 0.0;
    double frame_p95 = 0.0;
    double main_cpu_p95 = 0.0;

    // 待显示 RGBA 帧队列深度
    int udp_queue = 0;
    // 本轮消费前 MQTT 下行队列积压
    int mqtt_queue = 0;
    // 启动以来 MQTT 下行队列最大积压
    int mqtt_queue_max = 0;
    // 视频帧池已借出、尚未归还的缓冲数
    int video_pool_in_use = 0;
    // 显示队列累计丢弃的旧帧
    uint64_t dropped_frames = 0;
    // 最近 10 秒丢弃帧速率合计（沿用旧面板口径）
    int recent_drops = 0;
    int video_width = 0;
    int video_height = 0;
    bool visible = false;

    // 网络—重组
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t complete_frames = 0;
    uint64_t abandoned_frames = 0;
    uint64_t duplicate_shards = 0;
    uint64_t bad_packets = 0;
    uint64_t frame_gaps = 0;
    uint64_t queue_dropped_packets = 0;
    // 分片缓冲池命中次数
    uint64_t pool_hits = 0;
    // 分片缓冲池为空、新建固定块的次数
    uint64_t pool_misses = 0;
    // 超过固定块大小、走独立分配的次数
    uint64_t large_packet_allocations = 0;
    // 视频 IO 线程处理单个分片的平均耗时
    double packet_handle_ms = 0.0;
    double packet_rate_1s = 0.0;
    double packet_rate_5s = 0.0;
    // 完整重组帧/秒
    double rx_fps_1s = 0.0;
    double rx_fps_5s = 0.0;
    // UDP 全部数据报字节（含 8B 分片头）
    double rx_mbps_1s = 0.0;
    double rx_mbps_5s = 0.0;

    // 解码
    uint64_t decoded_frames = 0;
    uint64_t decode_errors = 0;
    // 因等待随机访问点而丢弃的完整帧
    uint64_t keyframe_waits = 0;
    uint64_t decoder_resets = 0;
    double decode_fps_1s = 0.0;
    double decode_fps_5s = 0.0;
    // 最近一帧“重组完成→解码输出”耗时
    double decode_latency_ms = 0.0;
    video::VideoCodec codec = video::VideoCodec::Unknown;
    video::CodecMode codec_mode = video::CodecMode::Hevc;
    bool decoder_available = false;
    bool waiting_keyframe = true;

    // 显示
    uint64_t displayed_frames = 0;
    double display_fps_1s = 0.0;
    double display_fps_5s = 0.0;
    // 最近显示帧“重组完成→主循环完成 RenderFrame 调用”耗时
    double frame_age_ms = 0.0;

    // 上传槽忙而跳过的新帧数；不是上传错误。
    uint64_t upload_skipped = 0;
    // 实际独立 vkQueueSubmit 的动态视频上传次数；合并路径应保持 0。
    uint64_t upload_submits = 0;
    // Convert 之前因显示队列超过高水位而丢弃的解码帧数。
    uint64_t preconvert_dropped = 0;
    // MQTT 可覆盖状态合并、可靠消息背压等待和停止拒绝次数。
    uint64_t mqtt_merged = 0;
    uint64_t mqtt_backpressure = 0;
    uint64_t mqtt_stopped = 0;
    // 可选 GPU timestamp；不可用时为 -1，避免把“没有数据”显示成 0。
    double gpu_upload_ms = -1.0;
    double gpu_render_ms = -1.0;
    // 实际呈现模式、交换链图像数和零拷贝路径状态（由平台/视频层发布）。
    std::string present_mode = "unknown";
    uint32_t swapchain_images = 0;
    std::string zero_copy_status = "cpu";
};

void RecordDecode(double milliseconds);
void RecordConvert(double milliseconds);
void RecordUpload(double milliseconds);
void RecordUi(double milliseconds);
void RecordFrame(double milliseconds);
void RecordMainCpu(double milliseconds);
// 主循环每帧调用：推进速率窗口采样，使 F12 打开时 1s/5s 速率已有完整历史。
void TickRates(std::chrono::steady_clock::time_point now);
// 每次主循环完成 RenderFrame 调用时调用：累计实测渲染帧数（交换链内部跳过时为近似口径）。
void RecordRenderedFrame();
void RecordVideoSize(int width, int height);
void RecordQueues(int udp_queue_depth);
void RecordMqttQueue(int depth);
void RecordVideoPool(int in_use);
void RecordPacketHandle(double milliseconds);
void AddDroppedFrame();
// 性能路径事件：只做 relaxed 原子计数，可在视频/IO/主线程调用。
void AddUploadSkipped();
void AddUploadSubmit();
void AddPreconvertDropped();
void RecordMqttQueueStats(std::uint64_t merged, std::uint64_t backpressure,
                          std::uint64_t stopped);
void RecordGpuTiming(double upload_ms, double render_ms);
void RecordPresentInfo(std::string_view mode, std::uint32_t image_count);
void RecordZeroCopyStatus(std::string_view status);

// 视频计数。热路径只做 relaxed 原子加；index 由枚举边界检查。
void AddVideoCounter(video::VideoCounter counter, std::uint64_t delta = 1);
std::uint64_t GetVideoCounter(video::VideoCounter counter);

// 解码/显示事件同时推进计数并计算对应帧龄。时间点来自该 AU 重组完成时刻。
void RecordDecodedFrame(std::chrono::steady_clock::time_point reassembled_at);
// 本次上传的新视频帧走完 RenderFrame 调用后记录；旧的"取帧即显示"口径已废弃。
void RecordDisplayedFrame(std::chrono::steady_clock::time_point reassembled_at);
void RecordPipelineState(video::VideoCodec codec, video::CodecMode mode,
                         bool available, bool waiting_keyframe);

void ToggleVisible();
bool IsVisible();

// Snapshot() 使用当前单调时钟；SnapshotAt() 供可控时间源单元测试。
Metrics Snapshot();
Metrics SnapshotAt(std::chrono::steady_clock::time_point now);

class ScopedTimer {
public:
    explicit ScopedTimer(void (*sink)(double)) : sink_(sink), start_(std::chrono::steady_clock::now()) {}
    ScopedTimer(const ScopedTimer &) = delete;
    ScopedTimer &operator=(const ScopedTimer &) = delete;
    ~ScopedTimer();

private:
    void (*sink_)(double);
    std::chrono::steady_clock::time_point start_;
};

}  // namespace RoboGo::app::perf
