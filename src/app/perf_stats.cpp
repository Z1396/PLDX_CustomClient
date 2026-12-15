// perf_stats.cpp：性能指标的原子存储、视频累计计数与 UI 线程滑动窗口快照。
//
// 上游：渲染/视频 IO/解码等线程在热路径调用 Record* 与 AddVideoCounter；
// 下游：F12 性能面板按固定间隔调用 Snapshot() 取一帧一致的读数。
// 关键约束：热路径只做 relaxed 原子写或单次时间戳计算，不加锁、不分配；
// 排序、分位数只在 Snapshot（UI/测试线程）进行，速率采样由主线程每帧 TickRates 推进，
// 因此这些非原子状态只允许在约定的主线程/测试线程访问。
#include "perf_stats.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <mutex>

namespace RoboGo::app::perf {

namespace {

// 指数滑动平均系数：约 7 个样本后旧值权重降到不足 1/3，既能显示趋势又不被单帧尖峰带偏。
constexpr double kSmoothing = 0.15;
using Counter = video::VideoCounter;
// 计数器个数，用于数组容量与下标越界检查（枚举值可能被外部误用）。
constexpr std::size_t kCounterCount = static_cast<std::size_t>(Counter::Count);

// 以下均为进程级单例：写入方只做 relaxed 原子操作，读取方接受“稍微过期”的读数，
// 不需要跨变量顺序保证，因此是最低成本的一致性模型。
std::atomic<double> g_decode_ms{0.0};
std::atomic<double> g_convert_ms{0.0};
std::atomic<double> g_upload_ms{0.0};
std::atomic<double> g_ui_ms{0.0};
std::atomic<double> g_frame_ms{0.0};
std::atomic<double> g_main_cpu_ms{0.0};
// RenderFrame 成功提交的累计次数（实测渲染 fps 的计数源）。
std::atomic<std::uint64_t> g_rendered_frames{0};
std::atomic<double> g_packet_handle_ms{0.0};
std::atomic<int> g_udp_queue{0};
std::atomic<int> g_mqtt_queue{0};
std::atomic<int> g_mqtt_queue_max{0};
std::atomic<int> g_video_pool_in_use{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<uint64_t> g_upload_skipped{0};
std::atomic<uint64_t> g_upload_submits{0};
std::atomic<uint64_t> g_preconvert_dropped{0};
std::atomic<uint64_t> g_mqtt_merged{0};
std::atomic<uint64_t> g_mqtt_backpressure{0};
std::atomic<uint64_t> g_mqtt_stopped{0};
std::atomic<double> g_gpu_upload_ms{-1.0};
std::atomic<double> g_gpu_render_ms{-1.0};
std::atomic<uint32_t> g_swapchain_images{0};
std::atomic<bool> g_visible{false};
std::atomic<int> g_video_width{0};
std::atomic<int> g_video_height{0};
// present/zero-copy 是低频字符串状态，读写时用短锁，避免 atomic<string>。
std::mutex g_status_mutex;
std::string g_present_mode{"unknown"};
std::string g_zero_copy_status{"cpu"};

// 分位数采样环：写热路径只做一次 relaxed store，不分配、不加锁；
// 排序与拷贝只发生在 Snapshot（F12 打开时，UI 线程）。
// 容量 256 覆盖约 4 秒 @60fps，足以观察长尾而内存固定。
struct StageSamples {
    static constexpr std::uint32_t kCapacity = 256;
    // 环形缓冲；覆盖写，读到的可能是半新半旧的一轮，但统计上仍然有效。
    std::array<std::atomic<float>, kCapacity> samples{};
    // 单调写计数，用于判断有效样本数
    std::atomic<std::uint32_t> written{0};

    /**
     * @brief 记录一个阶段耗时样本。
     * @param milliseconds 毫秒数；负值由调用方（Blend）过滤，这里不再判断。
     * @note fetch_add 返回旧值，用它取模得到写位置，多线程并发写不会产生撕裂。
     */
    void Record(const double milliseconds) {
        const std::uint32_t index = written.fetch_add(1, std::memory_order_relaxed);
        samples[index % kCapacity].store(static_cast<float>(milliseconds),
                                         std::memory_order_relaxed);
    }
};

// 各阶段的采样环；与上面的 EMA 指标一一对应，但主要供 p95/p99 使用。
StageSamples g_decode_samples;
StageSamples g_convert_samples;
StageSamples g_upload_samples;
StageSamples g_ui_samples;
StageSamples g_frame_samples;
StageSamples g_main_cpu_samples;

// 视频累计计数：下标即 VideoCounter 枚举值，热路径 fetch_add，读取端直接 load。
std::array<std::atomic<std::uint64_t>, kCounterCount> g_video_counters{};
// 帧龄（微秒）：-1 表示尚未有样本，Snapshot 据此输出 0 而不是负数。
std::atomic<std::int64_t> g_decode_age_us{-1};
std::atomic<std::int64_t> g_display_age_us{-1};
// 管线状态以 int 存储，避免 std::atomic 对枚举的额外要求；读出时再 static_cast 回枚举。
std::atomic<int> g_codec{static_cast<int>(video::VideoCodec::Unknown)};
std::atomic<int> g_codec_mode{static_cast<int>(video::CodecMode::Hevc)};
std::atomic<bool> g_decoder_available{false};
std::atomic<bool> g_waiting_keyframe{true};

// 速率采样器：只在主线程 TickRates 中 Observe，故不需要原子保护；
// 每个采样器独立维护自己的 50ms 采样序列（容量见 video_stats.hpp）。
video::SlidingRate g_packet_rate;
video::SlidingRate g_byte_rate;
video::SlidingRate g_complete_rate;
video::SlidingRate g_decode_rate;
video::SlidingRate g_display_rate;
// 实测渲染提交速率；与 g_display_rate（视频上屏帧率）分开统计。
video::SlidingRate g_render_rate;

// 丢弃速率环形窗口：每秒一个桶，桶内存该秒的丢帧速率；
// 快照把 10 个桶相加即“最近 10 秒总丢帧数”（沿用旧面板口径）。
// 只在主循环每帧调用 RecordQueues，与 Snapshot 同线程（UI 线程），故无需原子。
constexpr int kDropWindowSeconds = 10;
std::array<std::uint32_t, kDropWindowSeconds> g_drop_ring{};
int g_drop_ring_index = 0;
std::uint64_t g_drop_last_total = 0;
std::chrono::steady_clock::time_point g_drop_last_sample{};

/**
 * @brief 把一次采样并入指数滑动平均。
 * @param target 目标指标（原子 double）。
 * @param sample 本次毫秒数；负值表示“无有效样本”，直接丢弃。
 * @note 首次有效值直接作为初值，避免从 0 缓慢爬升导致面板开局读数偏低。
 */
void Blend(std::atomic<double> &target, const double sample) {
    if (sample < 0.0) return;
    const double previous = target.load(std::memory_order_relaxed);
    const double blended = previous <= 0.0 ? sample
                                           : previous * (1.0 - kSmoothing) + sample * kSmoothing;
    target.store(blended, std::memory_order_relaxed);
}

// 读取单个视频计数器的当前值（relaxed 即可，用于速率差分与面板显示）。
std::uint64_t CounterValue(const Counter counter) {
    return g_video_counters[static_cast<std::size_t>(counter)].load(std::memory_order_relaxed);
}

/**
 * @brief 计算两个时间点之间的微秒数。
 * @param start 起点，通常是该 AU 重组完成时刻。
 * @param end 终点，通常是当前时刻。
 * @return 微秒数；start 为默认值（epoch 0，表示“没有时标”）或 end <= start 时返回 0。
 * @note 返回 0 而不是负数：调用方把负值当“无效”处理反而容易漏判。
 */
std::int64_t ElapsedMicros(const std::chrono::steady_clock::time_point start,
                           const std::chrono::steady_clock::time_point end) {
    if (start.time_since_epoch().count() == 0 || end <= start) return 0;
    return std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
}

// 取已排序样本的百分位：ceil(percent% × count) - 1，至少取第 0 个。
// 用整数向上取整避免浮点误差把 p95 算成第 94 百分位；索引再做一次上界钳制。
double PercentileOf(const std::array<float, StageSamples::kCapacity> &sorted,
                    const std::uint32_t count, const std::uint32_t percent) {
    const std::uint32_t rank = (count * percent + 99U) / 100U;
    const std::uint32_t index = rank > 0 ? rank - 1U : 0U;
    return sorted[index < count ? index : count - 1U];
}

// 仅在本文件内部传递 p95/p99，避免为两个 double 额外定义一套公共结构。
struct StagePercentiles {
    double p95 = 0.0;
    double p99 = 0.0;
};

/**
 * @brief 计算某阶段采样环的 p95/p99。
 * @param stage 采样环；只读取，不修改。
 * @return 分位数；无有效样本时返回全 0。
 * @note 快照会拷贝 min(written, capacity) 个样本后排序：written 超过容量时就是整环，
 *       此时样本是“最近一轮”，与写入顺序不再是时间序，但分位数不依赖时间顺序。
 */
StagePercentiles SnapshotPercentiles(const StageSamples &stage) {
    const std::uint32_t written = stage.written.load(std::memory_order_relaxed);
    const std::uint32_t count = std::min(written, StageSamples::kCapacity);
    if (count == 0) return {};
    std::array<float, StageSamples::kCapacity> sorted{};
    for (std::uint32_t i = 0; i < count; ++i) {
        sorted[i] = stage.samples[i].load(std::memory_order_relaxed);
    }
    std::sort(sorted.begin(), sorted.begin() + count);
    return {.p95 = PercentileOf(sorted, count, 95), .p99 = PercentileOf(sorted, count, 99)};
}

}  // namespace

// 以下 Record* 均为热路径写入：更新 EMA 指标，同时把样本投入对应分位数环。
// 一次调用只有两次 relaxed 原子操作，可在渲染/解码线程直接调用。
void RecordDecode(const double milliseconds) {
    Blend(g_decode_ms, milliseconds);
    g_decode_samples.Record(milliseconds);
}
void RecordConvert(const double milliseconds) {
    Blend(g_convert_ms, milliseconds);
    g_convert_samples.Record(milliseconds);
}
void RecordUpload(const double milliseconds) {
    Blend(g_upload_ms, milliseconds);
    g_upload_samples.Record(milliseconds);
}
void RecordUi(const double milliseconds) {
    Blend(g_ui_ms, milliseconds);
    g_ui_samples.Record(milliseconds);
}
void RecordFrame(const double milliseconds) {
    Blend(g_frame_ms, milliseconds);
    g_frame_samples.Record(milliseconds);
}
void RecordMainCpu(const double milliseconds) {
    Blend(g_main_cpu_ms, milliseconds);
    g_main_cpu_samples.Record(milliseconds);
}
void RecordPacketHandle(const double milliseconds) { Blend(g_packet_handle_ms, milliseconds); }

// 视频流分辨率：只在探测到/切换码流时更新，面板按需读取。
void RecordVideoSize(const int width, const int height) {
    g_video_width.store(width, std::memory_order_relaxed);
    g_video_height.store(height, std::memory_order_relaxed);
}

/**
 * @brief 记录待显示队列深度，并按秒采样“丢帧速率”。
 * @param udp_queue_depth 当前队列中待显示的帧数。
 * @note 丢帧速率用“累计丢帧数差分 / 实际经过秒数”得到，因此这里承担了状态推进；
 *       首次调用只建立基线，两次采样间隔不足 1 秒时直接返回，避免短间隔放大尖峰。
 */
void RecordQueues(const int udp_queue_depth) {
    g_udp_queue.store(udp_queue_depth, std::memory_order_relaxed);

    const auto now = std::chrono::steady_clock::now();
    // 首次调用：epoch 为 0 说明还没建立基线，只记下当前累计值。
    if (g_drop_last_sample.time_since_epoch().count() == 0) {
        g_drop_last_sample = now;
        g_drop_last_total = g_dropped.load(std::memory_order_relaxed);
        return;
    }
    const std::chrono::duration<double> elapsed = now - g_drop_last_sample;
    if (elapsed.count() < 1.0) return;
    const std::uint64_t total = g_dropped.load(std::memory_order_relaxed);
    // 无符号差分：累计值单调递增，即使并发 AddDroppedFrame 也只会多算不会为负。
    const std::uint64_t delta = total - g_drop_last_total;
    // 下限 1ms：防止极端调度下 elapsed 接近 0 导致速率溢出。
    const double seconds = std::max(elapsed.count(), 0.001);
    g_drop_ring[g_drop_ring_index] = static_cast<std::uint32_t>(delta / seconds);
    g_drop_ring_index = (g_drop_ring_index + 1) % kDropWindowSeconds;
    g_drop_last_total = total;
    g_drop_last_sample = now;
}

// 显示队列丢弃一帧时自增；与 RecordQueues 的差分采样配合得到丢帧速率。
void AddDroppedFrame() { g_dropped.fetch_add(1, std::memory_order_relaxed); }

// MQTT 下行队列深度：存当前值，并用 CAS 维护历史峰值。
void RecordMqttQueue(const int depth) {
    g_mqtt_queue.store(depth, std::memory_order_relaxed);
    // 峰值用 CAS 更新：只有更深时才递增，避免覆盖历史峰值。
    int previous = g_mqtt_queue_max.load(std::memory_order_relaxed);
    while (depth > previous &&
           !g_mqtt_queue_max.compare_exchange_weak(previous, depth, std::memory_order_relaxed)) {
    }
}

// 帧池已借出缓冲数：用于判断“池是否被长期占满”。
void RecordVideoPool(const int in_use) {
    g_video_pool_in_use.store(in_use, std::memory_order_relaxed);
}

void AddUploadSkipped() { g_upload_skipped.fetch_add(1, std::memory_order_relaxed); }
void AddUploadSubmit() { g_upload_submits.fetch_add(1, std::memory_order_relaxed); }
void AddPreconvertDropped() { g_preconvert_dropped.fetch_add(1, std::memory_order_relaxed); }

void RecordMqttQueueStats(const std::uint64_t merged, const std::uint64_t backpressure,
                          const std::uint64_t stopped) {
    g_mqtt_merged.store(merged, std::memory_order_relaxed);
    g_mqtt_backpressure.store(backpressure, std::memory_order_relaxed);
    g_mqtt_stopped.store(stopped, std::memory_order_relaxed);
}

void RecordGpuTiming(const double upload_ms, const double render_ms) {
    // -1 表示本帧无上传或查询未就绪，允许覆盖旧值，避免显示陈旧的 GPU 时间。
    g_gpu_upload_ms.store(upload_ms, std::memory_order_relaxed);
    g_gpu_render_ms.store(render_ms, std::memory_order_relaxed);
}

void RecordPresentInfo(const std::string_view mode, const std::uint32_t image_count) {
    {
        std::lock_guard lock(g_status_mutex);
        g_present_mode.assign(mode);
    }
    g_swapchain_images.store(image_count, std::memory_order_relaxed);
}

void RecordZeroCopyStatus(const std::string_view status) {
    std::lock_guard lock(g_status_mutex);
    g_zero_copy_status.assign(status);
}

/**
 * @brief 累加一个视频计数器。
 * @param counter 计数器枚举；越界下标直接忽略，避免误用枚举时越界写。
 * @param delta 增量，默认 1；为 0 时跳过（省一次原子操作）。
 */
void AddVideoCounter(const Counter counter, const std::uint64_t delta) {
    const auto index = static_cast<std::size_t>(counter);
    if (index < kCounterCount && delta != 0) {
        g_video_counters[index].fetch_add(delta, std::memory_order_relaxed);
    }
}

// 读取视频计数器；越界返回 0，保持与 AddVideoCounter 相同的容错口径。
std::uint64_t GetVideoCounter(const Counter counter) {
    const auto index = static_cast<std::size_t>(counter);
    return index < kCounterCount ? CounterValue(counter) : 0;
}

/**
 * @brief 记录一次解码输出，并更新“重组完成 -> 解码输出”的帧龄。
 * @param reassembled_at 该 AU 重组完成的时刻；为默认值时帧龄按 0 处理。
 * @note 帧龄用稳态时钟之差，故不受系统时间调整影响。
 */
void RecordDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    AddVideoCounter(Counter::DecodedFrames);
    g_decode_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                          std::memory_order_relaxed);
}

// 记录一次新视频帧的显示事件，并更新“重组完成 -> 主循环完成 RenderFrame 调用”的帧龄。
void RecordDisplayedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    AddVideoCounter(Counter::DisplayedFrames);
    g_display_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                           std::memory_order_relaxed);
}

// 每轮主循环完成 RenderFrame 调用时累计一次；速率由主循环每帧 TickRates 计算。
// 交换链过期时后端可能在内部跳过提交，因此这里统计的是渲染调用次数的近似值。
void RecordRenderedFrame() {
    g_rendered_frames.fetch_add(1, std::memory_order_relaxed);
}

/**
 * @brief 每帧推进所有滑动速率采样器（必须由主线程调用）。
 * @param now 本帧统一时间基准。
 * @note 旧实现只在 F12 快照里 Observe，面板刚打开时 1s/5s 窗口没有历史，两个数值会相同；
 *       现在与面板是否可见解耦。SnapshotAt 不再推进采样，只读当前窗口。
 */
void TickRates(const std::chrono::steady_clock::time_point now) {
    g_packet_rate.Observe(CounterValue(Counter::Packets), now);
    g_byte_rate.Observe(CounterValue(Counter::Bytes), now);
    g_complete_rate.Observe(CounterValue(Counter::CompleteFrames), now);
    g_decode_rate.Observe(CounterValue(Counter::DecodedFrames), now);
    g_display_rate.Observe(CounterValue(Counter::DisplayedFrames), now);
    g_render_rate.Observe(g_rendered_frames.load(std::memory_order_relaxed), now);
}

/**
 * @brief 一次性发布解码管线状态，供面板显示“当前用的是什么解码器/是否在等关键帧”。
 * @param codec 实际使用的编码格式。
 * @param mode 码流模式（Hevc/H264/Jpeg/Auto 解析结果）。
 * @param available 解码器是否成功打开。
 * @param waiting_keyframe 是否处于等待随机访问点的丢弃状态。
 */
void RecordPipelineState(const video::VideoCodec codec, const video::CodecMode mode,
                         const bool available, const bool waiting_keyframe) {
    g_codec.store(static_cast<int>(codec), std::memory_order_relaxed);
    g_codec_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
    g_decoder_available.store(available, std::memory_order_relaxed);
    g_waiting_keyframe.store(waiting_keyframe, std::memory_order_relaxed);
}

// F12 面板可见性开关：按键切换后由面板绘制入口读取，决定这一帧是否画性能页。
void ToggleVisible() {
    g_visible.store(!g_visible.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// 面板是否可见；可见性本身也参与快照，供绘制侧决定是否跳过统计。
bool IsVisible() { return g_visible.load(std::memory_order_relaxed); }

// 以当前单调时钟取快照（面板常规入口）。
Metrics Snapshot() { return SnapshotAt(std::chrono::steady_clock::now()); }

/**
 * @brief 在指定时间点生成一帧完整指标。
 * @param now 采样时间；测试可注入固定时间以断言速率窗口行为。
 * @return Metrics 值对象，所有字段在本次调用内集中读取，面板绘制期间不会跳变。
 * @note 非线程安全：只读滑动速率窗口与原子量，只能由 UI/测试线程调用；采样由 TickRates 推进。
 */
Metrics SnapshotAt(const std::chrono::steady_clock::time_point now) {
    // 速率采样由主循环 TickRates 推进；快照只读，避免"打开面板才开始统计"。
    Metrics m;
    m.decode_ms = g_decode_ms.load(std::memory_order_relaxed);
    m.convert_ms = g_convert_ms.load(std::memory_order_relaxed);
    m.upload_ms = g_upload_ms.load(std::memory_order_relaxed);
    m.ui_ms = g_ui_ms.load(std::memory_order_relaxed);
    m.frame_ms = g_frame_ms.load(std::memory_order_relaxed);
    m.main_cpu_ms = g_main_cpu_ms.load(std::memory_order_relaxed);
    const StagePercentiles decode = SnapshotPercentiles(g_decode_samples);
    m.decode_p95 = decode.p95;
    m.decode_p99 = decode.p99;
    const StagePercentiles convert = SnapshotPercentiles(g_convert_samples);
    m.convert_p95 = convert.p95;
    m.convert_p99 = convert.p99;
    const StagePercentiles upload = SnapshotPercentiles(g_upload_samples);
    m.upload_p95 = upload.p95;
    m.upload_p99 = upload.p99;
    m.ui_p95 = SnapshotPercentiles(g_ui_samples).p95;
    m.frame_p95 = SnapshotPercentiles(g_frame_samples).p95;
    m.main_cpu_p95 = SnapshotPercentiles(g_main_cpu_samples).p95;
    m.udp_queue = g_udp_queue.load(std::memory_order_relaxed);
    m.mqtt_queue = g_mqtt_queue.load(std::memory_order_relaxed);
    m.mqtt_queue_max = g_mqtt_queue_max.load(std::memory_order_relaxed);
    m.video_pool_in_use = g_video_pool_in_use.load(std::memory_order_relaxed);
    m.dropped_frames = g_dropped.load(std::memory_order_relaxed);
    // 丢帧窗口合计：桶内是每秒丢帧数，求和即最近 10 秒总丢帧，与旧面板口径一致。
    std::uint32_t recent = 0;
    for (const std::uint32_t bucket : g_drop_ring) recent += bucket;
    m.recent_drops = static_cast<int>(recent);
    m.video_width = g_video_width.load(std::memory_order_relaxed);
    m.video_height = g_video_height.load(std::memory_order_relaxed);
    m.visible = g_visible.load(std::memory_order_relaxed);
    // 帧率由整帧耗时的 EMA 反推；低于 0.01ms 视为无效样本，避免除出荒谬的巨大值。
    m.fps = m.frame_ms > 0.01 ? static_cast<float>(1000.0 / m.frame_ms) : 0.0f;
    // 实测渲染提交速率：由 TickRates 每帧采样，与 EMA 估算的 fps 并列展示。
    m.render_fps_1s = g_render_rate.Rate(now, 1.0);
    m.render_fps_5s = g_render_rate.Rate(now, 5.0);
    // 近似 Present/驱动等待：整帧与主线程 CPU 的差值；负值钳到 0（计时口径/调度噪声）。
    m.present_wait_ms = std::max(0.0, m.frame_ms - m.main_cpu_ms);

    m.packets = CounterValue(Counter::Packets);
    m.bytes = CounterValue(Counter::Bytes);
    m.complete_frames = CounterValue(Counter::CompleteFrames);
    m.abandoned_frames = CounterValue(Counter::AbandonedFrames);
    m.duplicate_shards = CounterValue(Counter::DuplicateShards);
    m.bad_packets = CounterValue(Counter::BadPackets);
    m.frame_gaps = CounterValue(Counter::FrameGaps);
    m.queue_dropped_packets = CounterValue(Counter::QueueDroppedPackets);
    m.pool_hits = CounterValue(Counter::PoolHits);
    m.pool_misses = CounterValue(Counter::PoolMisses);
    m.large_packet_allocations = CounterValue(Counter::LargePacketAllocations);
    m.packet_handle_ms = g_packet_handle_ms.load(std::memory_order_relaxed);
    m.packet_rate_1s = g_packet_rate.Rate(now, 1.0);
    m.packet_rate_5s = g_packet_rate.Rate(now, 5.0);
    m.rx_fps_1s = g_complete_rate.Rate(now, 1.0);
    m.rx_fps_5s = g_complete_rate.Rate(now, 5.0);
    m.rx_mbps_1s = g_byte_rate.Rate(now, 1.0) * 8.0 / 1'000'000.0;
    m.rx_mbps_5s = g_byte_rate.Rate(now, 5.0) * 8.0 / 1'000'000.0;

    m.decoded_frames = CounterValue(Counter::DecodedFrames);
    m.decode_errors = CounterValue(Counter::DecodeErrors);
    m.keyframe_waits = CounterValue(Counter::KeyframeWaits);
    m.decoder_resets = CounterValue(Counter::DecoderResets);
    m.decode_fps_1s = g_decode_rate.Rate(now, 1.0);
    m.decode_fps_5s = g_decode_rate.Rate(now, 5.0);
    const auto decode_age_us = g_decode_age_us.load(std::memory_order_relaxed);
    m.decode_latency_ms = decode_age_us >= 0 ? static_cast<double>(decode_age_us) / 1000.0 : 0.0;
    m.codec = static_cast<video::VideoCodec>(g_codec.load(std::memory_order_relaxed));
    m.codec_mode = static_cast<video::CodecMode>(g_codec_mode.load(std::memory_order_relaxed));
    m.decoder_available = g_decoder_available.load(std::memory_order_relaxed);
    m.waiting_keyframe = g_waiting_keyframe.load(std::memory_order_relaxed);

    m.displayed_frames = CounterValue(Counter::DisplayedFrames);
    m.display_fps_1s = g_display_rate.Rate(now, 1.0);
    m.display_fps_5s = g_display_rate.Rate(now, 5.0);
    const auto display_age_us = g_display_age_us.load(std::memory_order_relaxed);
    m.frame_age_ms = display_age_us >= 0 ? static_cast<double>(display_age_us) / 1000.0 : 0.0;

    m.upload_skipped = g_upload_skipped.load(std::memory_order_relaxed);
    m.upload_submits = g_upload_submits.load(std::memory_order_relaxed);
    m.preconvert_dropped = g_preconvert_dropped.load(std::memory_order_relaxed);
    m.mqtt_merged = g_mqtt_merged.load(std::memory_order_relaxed);
    m.mqtt_backpressure = g_mqtt_backpressure.load(std::memory_order_relaxed);
    m.mqtt_stopped = g_mqtt_stopped.load(std::memory_order_relaxed);
    m.gpu_upload_ms = g_gpu_upload_ms.load(std::memory_order_relaxed);
    m.gpu_render_ms = g_gpu_render_ms.load(std::memory_order_relaxed);
    m.swapchain_images = g_swapchain_images.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(g_status_mutex);
        m.present_mode = g_present_mode;
        m.zero_copy_status = g_zero_copy_status;
    }
    return m;
}

/**
 * @brief RAII 计时器析构：把作用域内耗时（毫秒）交给 sink_。
 * @note sink_ 为空时直接跳过，便于按编译期/运行期开关关闭统计而不改调用点。
 */
ScopedTimer::~ScopedTimer() {
    if (sink_ == nullptr) return;
    const auto elapsed = std::chrono::steady_clock::now() - start_;
    sink_(std::chrono::duration<double, std::milli>(elapsed).count());
}

}  // namespace RoboGo::app::perf
