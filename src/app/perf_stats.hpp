// perf_stats.hpp：运行期性能指标采集（渲染耗时、视频全链路计数/速率/帧龄、队列深度）。
// 上游：主线程、视频 IO/解码/自测线程与平台后端的 Record*/Add* 调用；下游：F12 面板、MetricsWriter 和测试。
// 线程模型：写入方只做 relaxed 原子计数或单次时间戳计算；主循环每帧推进速率采样，快照由 UI/测试线程读取。
// 不变量：速率窗口分桶只在 TickRates 所在主线程维护，SnapshotAt 只读；字符串状态由互斥量保护。
// 分位数排序与拷贝只发生在快照路径，视频热路径不加锁、不排序、不分配采样内存。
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
    // 实测 RenderFrame 提交次数/秒（1s/5s 窗口，每帧推进采样，不依赖面板是否打开）。
    double render_fps_1s = 0.0;
    // 5 秒滑动窗口内的实测渲染帧率。
    double render_fps_5s = 0.0;
    // Present/驱动等待的近似值：frame_ms - main_cpu_ms，可能包含 GPU 与窗口系统等待，
    // 不是精确的 Present 函数耗时。
    double present_wait_ms = 0.0;

    // 最近 256 个样本的分位数：滑动平均值会被偶发尖峰/低负载稀释，长尾必须看 P95/P99。
    // 解码耗时 P95/P99。
    double decode_p95 = 0.0;
    // 解码耗时 P99。
    double decode_p99 = 0.0;
    // YUV→RGBA 转换耗时 P95/P99。
    double convert_p95 = 0.0;
    // 转换耗时 P99。
    double convert_p99 = 0.0;
    // 纹理上传耗时 P95/P99。
    double upload_p95 = 0.0;
    // 上传耗时 P99。
    double upload_p99 = 0.0;
    // 界面构建耗时 P95。
    double ui_p95 = 0.0;
    // 整帧耗时 P95。
    double frame_p95 = 0.0;
    // 主线程纯 CPU 耗时 P95。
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
    // 最近 10 秒丢弃帧速率合计（沿用旧面板口径）。
    int recent_drops = 0;
    // 当前视频纹理宽度；0 表示尚未收到帧。
    int video_width = 0;
    // 当前视频纹理高度。
    int video_height = 0;
    // F12 性能浮层是否可见。
    bool visible = false;

    // 网络—重组：累计 UDP 数据报数。
    uint64_t packets = 0;
    // 累计 UDP 载荷字节数。
    uint64_t bytes = 0;
    // 成功重组的完整帧数。
    uint64_t complete_frames = 0;
    // 因缺口/超时等原因放弃的帧数。
    uint64_t abandoned_frames = 0;
    // 重复分片数。
    uint64_t duplicate_shards = 0;
    // 坏包数（长度、头部或校验不合法）。
    uint64_t bad_packets = 0;
    // 帧序号缺口数。
    uint64_t frame_gaps = 0;
    // 因接收队列满而丢弃的 UDP 包数。
    uint64_t queue_dropped_packets = 0;
    // 分片缓冲池命中次数
    uint64_t pool_hits = 0;
    // 分片缓冲池为空、新建固定块的次数
    uint64_t pool_misses = 0;
    // 超过固定块大小、走独立分配的次数
    uint64_t large_packet_allocations = 0;
    // 视频 IO 线程处理单个分片的平均耗时。
    double packet_handle_ms = 0.0;
    // 收包速率 1 秒/5 秒窗口。
    double packet_rate_1s = 0.0;
    // 收包速率 5 秒窗口。
    double packet_rate_5s = 0.0;
    // 完整重组帧/秒（1 秒/5 秒窗口）。
    double rx_fps_1s = 0.0;
    // 完整重组帧率 5 秒窗口。
    double rx_fps_5s = 0.0;
    // UDP 全部数据报吞吐（含 8B 分片头），1 秒/5 秒窗口，单位 Mbps。
    double rx_mbps_1s = 0.0;
    // UDP 吞吐 5 秒窗口。
    double rx_mbps_5s = 0.0;

    // 解码：累计成功输出的帧数。
    uint64_t decoded_frames = 0;
    // 累计解码错误次数。
    uint64_t decode_errors = 0;
    // 因等待随机访问点而丢弃的完整帧。
    uint64_t keyframe_waits = 0;
    // 解码器重建/重置次数。
    uint64_t decoder_resets = 0;
    // 解码输出帧率 1 秒/5 秒窗口。
    double decode_fps_1s = 0.0;
    // 解码帧率 5 秒窗口。
    double decode_fps_5s = 0.0;
    // 最近一帧“重组完成→解码输出”耗时。
    double decode_latency_ms = 0.0;
    // 实际解码器类型（hevc/h264/jpeg/unknown）。
    video::VideoCodec codec = video::VideoCodec::Unknown;
    // 启动时选择的解码模式（可能为 auto）。
    video::CodecMode codec_mode = video::CodecMode::Hevc;
    // 解码器当前是否可用。
    bool decoder_available = false;
    // 是否仍在等待关键帧/随机访问点。
    bool waiting_keyframe = true;

    // 显示：已完成 RenderFrame 调用的新视频帧累计数。
    uint64_t displayed_frames = 0;
    // 显示帧率 1 秒/5 秒窗口；同一纹理重复绘制不重复计数。
    double display_fps_1s = 0.0;
    // 显示帧率 5 秒窗口。
    double display_fps_5s = 0.0;
    // 最近显示帧“重组完成→主循环完成 RenderFrame 调用”耗时
    double frame_age_ms = 0.0;

    // 上传槽忙而跳过的新帧数；不是上传错误。
    uint64_t upload_skipped = 0;
    // 实际独立 vkQueueSubmit 的动态视频上传次数；合并路径应保持 0。
    uint64_t upload_submits = 0;
    // Convert 之前因显示队列超过高水位而丢弃的解码帧数。
    uint64_t preconvert_dropped = 0;
    // MQTT 可覆盖状态合并次数。
    uint64_t mqtt_merged = 0;
    // 可靠消息遇到满队列并发生等待的次数。
    uint64_t mqtt_backpressure = 0;
    // 因队列停止而被拒绝的入队次数。
    uint64_t mqtt_stopped = 0;
    // 可选 GPU timestamp：上传/渲染毫秒；不可用时为 -1，避免把“没有数据”显示成 0。
    double gpu_upload_ms = -1.0;
    // GPU 渲染时间戳；-1 表示尚无有效结果。
    double gpu_render_ms = -1.0;
    // 实际呈现模式、交换链图像数和零拷贝路径状态（由平台/视频层发布）。
    std::string present_mode = "unknown";
    // 交换链实际图像数，不是请求的 min_images。
    uint32_t swapchain_images = 0;
    // 零拷贝/CPU 回退原因文本。
    std::string zero_copy_status = "cpu";
};

// 记录一次解码 send/receive 耗时（毫秒），由解码线程调用。
void RecordDecode(double milliseconds);
// 记录一次 YUV→RGBA 转换耗时。
void RecordConvert(double milliseconds);
// 记录一次纹理上传 CPU 侧耗时。
void RecordUpload(double milliseconds);
// 记录一次界面构建耗时，只覆盖 ShowMainWindow。
void RecordUi(double milliseconds);
// 记录一次完整帧耗时（事件泵到 RenderFrame 返回）。
void RecordFrame(double milliseconds);
// 记录主线程纯 CPU 耗时（事件泵到 ImGui::Render 完成）。
void RecordMainCpu(double milliseconds);
// 主循环每帧调用：推进速率窗口采样，使 F12 打开时 1s/5s 速率已有完整历史。
void TickRates(std::chrono::steady_clock::time_point now);
// 每次主循环完成 RenderFrame 调用时调用：累计实测渲染帧数（交换链内部跳过时为近似口径）。
void RecordRenderedFrame();
// 记录当前视频纹理尺寸，供 F12 显示。
void RecordVideoSize(int width, int height);
// 记录待显示 RGBA 帧队列深度。
void RecordQueues(int udp_queue_depth);
// 记录本轮消费前 MQTT 队列深度。
void RecordMqttQueue(int depth);
// 记录帧池已借出、尚未归还的缓冲数。
void RecordVideoPool(int in_use);
// 记录视频 IO 线程处理一个分片的耗时。
void RecordPacketHandle(double milliseconds);
// 累计显示队列主动丢弃的旧帧。
void AddDroppedFrame();
// 性能路径事件：只做 relaxed 原子计数，可在视频/IO/主线程调用。
// 上传槽忙而跳过新帧时 +1；不是上传错误。
void AddUploadSkipped();
// 实际发生一次独立视频上传 vkQueueSubmit 时 +1。
void AddUploadSubmit();
// 转换前因队列超过高水位而丢帧时 +1。
void AddPreconvertDropped();
// 用队列累计值更新 MQTT 合并/背压/停止计数。
void RecordMqttQueueStats(std::uint64_t merged, std::uint64_t backpressure,
                          // 参数续行：停止拒绝计数。
                          std::uint64_t stopped);
// 发布最近一次 GPU timestamp 上传/渲染毫秒；-1 表示尚无可用结果。
void RecordGpuTiming(double upload_ms, double render_ms);
// 发布实际 present 模式与交换链图像数。
void RecordPresentInfo(std::string_view mode, std::uint32_t image_count);
// 发布零拷贝策略/回退原因。
void RecordZeroCopyStatus(std::string_view status);

// 视频计数。热路径只做 relaxed 原子加；index 由枚举边界检查。
void AddVideoCounter(video::VideoCounter counter, std::uint64_t delta = 1);
// 读取某个视频累计计数；非法枚举返回 0。
std::uint64_t GetVideoCounter(video::VideoCounter counter);

// 解码/显示事件同时推进计数并计算对应帧龄。时间点来自该 AU 重组完成时刻。
void RecordDecodedFrame(std::chrono::steady_clock::time_point reassembled_at);
// 本次上传的新视频帧走完 RenderFrame 调用后记录；旧的"取帧即显示"口径已废弃。
void RecordDisplayedFrame(std::chrono::steady_clock::time_point reassembled_at);
// 更新解码器类型、可用状态和是否等待关键帧。
void RecordPipelineState(video::VideoCodec codec, video::CodecMode mode,
                         // 参数续行：可用性与等待关键帧标记。
                         bool available, bool waiting_keyframe);

// 切换 F12 性能浮层可见性。
void ToggleVisible();
// 查询 F12 浮层是否可见。
bool IsVisible();

// Snapshot() 使用当前单调时钟；SnapshotAt() 供可控时间源单元测试。
Metrics Snapshot();
// 在指定时刻生成一致快照；速率窗口和分位数均按该时刻计算。
Metrics SnapshotAt(std::chrono::steady_clock::time_point now);

// RAII 耗时记录器：构造时开始计时，析构时把毫秒数交给 sink。
class ScopedTimer {
// sink 通常是 RecordDecode/RecordUpload/RecordUi 等函数指针。
public:
    // sink 通常是 RecordDecode/RecordUpload/RecordUi 等函数指针。
    explicit ScopedTimer(void (*sink)(double)) : sink_(sink), start_(std::chrono::steady_clock::now()) {}
    // 计时器不可拷贝，避免重复记录同一段时间。
    ScopedTimer(const ScopedTimer &) = delete;
    // 禁止拷贝赋值，避免同一耗时被两个析构对象重复记录。
    ScopedTimer &operator=(const ScopedTimer &) = delete;
    // 析构时计算经过时间并调用 sink。
    ~ScopedTimer();

// 私有状态：只保存接收函数与构造时刻，不拥有任何资源。
private:
    // 耗时接收函数。
    void (*sink_)(double);
    // 构造时刻（steady_clock）。
    std::chrono::steady_clock::time_point start_;
};

}  // namespace RoboGo::app::perf
