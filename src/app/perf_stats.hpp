// perf_stats.hpp：运行期性能指标采集（渲染耗时、视频全链路计数/速率/帧龄、队列深度）。
// 设计原则：写入方只做原子计数或单次时间戳计算；UI 按固定间隔取快照。速率窗口的分桶
// 仅在 UI/测试快照调用中维护，视频热路径不加锁、不分配内存。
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
    double decode_ms = 0.0;      // 解码 send/receive 耗时（不含 YUV 转换）
    double convert_ms = 0.0;     // YUV->RGBA 转换耗时
    double upload_ms = 0.0;      // 纹理上传耗时（含等待拷贝完成的 GPU 时间）
    double ui_ms = 0.0;          // 界面构建耗时
    double frame_ms = 0.0;       // 整帧耗时
    double main_cpu_ms = 0.0;    // 主线程纯 CPU 耗时（事件泵 -> ImGui::Render，不含 Present 等待）
    float fps = 0.0f;            // 渲染帧率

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

    int udp_queue = 0;           // 待显示 RGBA 帧队列深度
    int mqtt_queue = 0;          // 本轮消费前 MQTT 下行队列积压
    int mqtt_queue_max = 0;      // 启动以来 MQTT 下行队列最大积压
    int video_pool_in_use = 0;   // 视频帧池已借出、尚未归还的缓冲数
    uint64_t dropped_frames = 0; // 显示队列累计丢弃的旧帧
    int recent_drops = 0;        // 最近 10 秒丢弃帧速率合计（沿用旧面板口径）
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
    uint64_t pool_hits = 0;                 // 分片缓冲池命中次数
    uint64_t pool_misses = 0;               // 分片缓冲池为空、新建固定块的次数
    uint64_t large_packet_allocations = 0;  // 超过固定块大小、走独立分配的次数
    double packet_handle_ms = 0.0;          // 视频 IO 线程处理单个分片的平均耗时
    double packet_rate_1s = 0.0;
    double packet_rate_5s = 0.0;
    double rx_fps_1s = 0.0;      // 完整重组帧/秒
    double rx_fps_5s = 0.0;
    double rx_mbps_1s = 0.0;     // UDP 全部数据报字节（含 8B 分片头）
    double rx_mbps_5s = 0.0;

    // 解码
    uint64_t decoded_frames = 0;
    uint64_t decode_errors = 0;
    uint64_t keyframe_waits = 0; // 因等待随机访问点而丢弃的完整帧
    uint64_t decoder_resets = 0;
    double decode_fps_1s = 0.0;
    double decode_fps_5s = 0.0;
    double decode_latency_ms = 0.0; // 最近一帧“重组完成→解码输出”耗时
    video::VideoCodec codec = video::VideoCodec::Unknown;
    video::CodecMode codec_mode = video::CodecMode::Hevc;
    bool decoder_available = false;
    bool waiting_keyframe = true;

    // 显示
    uint64_t displayed_frames = 0;
    double display_fps_1s = 0.0;
    double display_fps_5s = 0.0;
    double frame_age_ms = 0.0;   // 最近显示帧“重组完成→UI 取帧上传”耗时
};

void RecordDecode(double milliseconds);
void RecordConvert(double milliseconds);
void RecordUpload(double milliseconds);
void RecordUi(double milliseconds);
void RecordFrame(double milliseconds);
void RecordMainCpu(double milliseconds);
void RecordVideoSize(int width, int height);
void RecordQueues(int udp_queue_depth);
void RecordMqttQueue(int depth);
void RecordVideoPool(int in_use);
void RecordPacketHandle(double milliseconds);
void AddDroppedFrame();

// 视频计数。热路径只做 relaxed 原子加；index 由枚举边界检查。
void AddVideoCounter(video::VideoCounter counter, std::uint64_t delta = 1);
std::uint64_t GetVideoCounter(video::VideoCounter counter);

// 解码/显示事件同时推进计数并计算对应帧龄。时间点来自该 AU 重组完成时刻。
void RecordDecodedFrame(std::chrono::steady_clock::time_point reassembled_at);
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
