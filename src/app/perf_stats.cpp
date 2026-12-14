// perf_stats.cpp：性能指标的原子存储、视频累计计数与 UI 线程滑动窗口快照。
#include "perf_stats.hpp"
#include <algorithm>
#include <array>
#include <bit>

namespace RoboGo::app::perf {

namespace {

constexpr double kSmoothing = 0.15;
using Counter = video::VideoCounter;
constexpr std::size_t kCounterCount = static_cast<std::size_t>(Counter::Count);

std::atomic<double> g_decode_ms{0.0};
std::atomic<double> g_convert_ms{0.0};
std::atomic<double> g_upload_ms{0.0};
std::atomic<double> g_ui_ms{0.0};
std::atomic<double> g_frame_ms{0.0};
std::atomic<double> g_main_cpu_ms{0.0};
std::atomic<double> g_packet_handle_ms{0.0};
std::atomic<int> g_udp_queue{0};
std::atomic<int> g_mqtt_queue{0};
std::atomic<int> g_mqtt_queue_max{0};
std::atomic<int> g_video_pool_in_use{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<bool> g_visible{false};
std::atomic<int> g_video_width{0};
std::atomic<int> g_video_height{0};

// 分位数采样环：写热路径只做一次 relaxed store，不分配、不加锁；
// 排序与拷贝只发生在 Snapshot（F12 打开时，UI 线程）。
struct StageSamples {
    static constexpr std::uint32_t kCapacity = 256;
    std::array<std::atomic<float>, kCapacity> samples{};
    // 单调写计数，用于判断有效样本数
    std::atomic<std::uint32_t> written{0};

    void Record(const double milliseconds) {
        const std::uint32_t index = written.fetch_add(1, std::memory_order_relaxed);
        samples[index % kCapacity].store(static_cast<float>(milliseconds),
                                         std::memory_order_relaxed);
    }
};

StageSamples g_decode_samples;
StageSamples g_convert_samples;
StageSamples g_upload_samples;
StageSamples g_ui_samples;
StageSamples g_frame_samples;
StageSamples g_main_cpu_samples;

std::array<std::atomic<std::uint64_t>, kCounterCount> g_video_counters{};
std::atomic<std::int64_t> g_decode_age_us{-1};
std::atomic<std::int64_t> g_display_age_us{-1};
std::atomic<int> g_codec{static_cast<int>(video::VideoCodec::Unknown)};
std::atomic<int> g_codec_mode{static_cast<int>(video::CodecMode::Hevc)};
std::atomic<bool> g_decoder_available{false};
std::atomic<bool> g_waiting_keyframe{true};

video::SlidingRate g_packet_rate;
video::SlidingRate g_byte_rate;
video::SlidingRate g_complete_rate;
video::SlidingRate g_decode_rate;
video::SlidingRate g_display_rate;

constexpr int kDropWindowSeconds = 10;
std::array<std::uint32_t, kDropWindowSeconds> g_drop_ring{};
int g_drop_ring_index = 0;
std::uint64_t g_drop_last_total = 0;
std::chrono::steady_clock::time_point g_drop_last_sample{};

void Blend(std::atomic<double> &target, const double sample) {
    if (sample < 0.0) return;
    const double previous = target.load(std::memory_order_relaxed);
    const double blended = previous <= 0.0 ? sample
                                           : previous * (1.0 - kSmoothing) + sample * kSmoothing;
    target.store(blended, std::memory_order_relaxed);
}

std::uint64_t CounterValue(const Counter counter) {
    return g_video_counters[static_cast<std::size_t>(counter)].load(std::memory_order_relaxed);
}

std::int64_t ElapsedMicros(const std::chrono::steady_clock::time_point start,
                           const std::chrono::steady_clock::time_point end) {
    if (start.time_since_epoch().count() == 0 || end <= start) return 0;
    return std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
}

// 取已排序样本的百分位：ceil(percent% × count) - 1，至少取第 0 个。
double PercentileOf(const std::array<float, StageSamples::kCapacity> &sorted,
                    const std::uint32_t count, const std::uint32_t percent) {
    const std::uint32_t rank = (count * percent + 99U) / 100U;
    const std::uint32_t index = rank > 0 ? rank - 1U : 0U;
    return sorted[index < count ? index : count - 1U];
}

struct StagePercentiles {
    double p95 = 0.0;
    double p99 = 0.0;
};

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

void RecordVideoSize(const int width, const int height) {
    g_video_width.store(width, std::memory_order_relaxed);
    g_video_height.store(height, std::memory_order_relaxed);
}

void RecordQueues(const int udp_queue_depth) {
    g_udp_queue.store(udp_queue_depth, std::memory_order_relaxed);

    const auto now = std::chrono::steady_clock::now();
    if (g_drop_last_sample.time_since_epoch().count() == 0) {
        g_drop_last_sample = now;
        g_drop_last_total = g_dropped.load(std::memory_order_relaxed);
        return;
    }
    const std::chrono::duration<double> elapsed = now - g_drop_last_sample;
    if (elapsed.count() < 1.0) return;
    const std::uint64_t total = g_dropped.load(std::memory_order_relaxed);
    const std::uint64_t delta = total - g_drop_last_total;
    const double seconds = std::max(elapsed.count(), 0.001);
    g_drop_ring[g_drop_ring_index] = static_cast<std::uint32_t>(delta / seconds);
    g_drop_ring_index = (g_drop_ring_index + 1) % kDropWindowSeconds;
    g_drop_last_total = total;
    g_drop_last_sample = now;
}

void AddDroppedFrame() { g_dropped.fetch_add(1, std::memory_order_relaxed); }

void RecordMqttQueue(const int depth) {
    g_mqtt_queue.store(depth, std::memory_order_relaxed);
    // 峰值用 CAS 更新：只有更深时才递增，避免覆盖历史峰值。
    int previous = g_mqtt_queue_max.load(std::memory_order_relaxed);
    while (depth > previous &&
           !g_mqtt_queue_max.compare_exchange_weak(previous, depth, std::memory_order_relaxed)) {
    }
}

void RecordVideoPool(const int in_use) {
    g_video_pool_in_use.store(in_use, std::memory_order_relaxed);
}

void AddVideoCounter(const Counter counter, const std::uint64_t delta) {
    const auto index = static_cast<std::size_t>(counter);
    if (index < kCounterCount && delta != 0) {
        g_video_counters[index].fetch_add(delta, std::memory_order_relaxed);
    }
}

std::uint64_t GetVideoCounter(const Counter counter) {
    const auto index = static_cast<std::size_t>(counter);
    return index < kCounterCount ? CounterValue(counter) : 0;
}

void RecordDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    AddVideoCounter(Counter::DecodedFrames);
    g_decode_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                          std::memory_order_relaxed);
}

void RecordDisplayedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    AddVideoCounter(Counter::DisplayedFrames);
    g_display_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                           std::memory_order_relaxed);
}

void RecordPipelineState(const video::VideoCodec codec, const video::CodecMode mode,
                         const bool available, const bool waiting_keyframe) {
    g_codec.store(static_cast<int>(codec), std::memory_order_relaxed);
    g_codec_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
    g_decoder_available.store(available, std::memory_order_relaxed);
    g_waiting_keyframe.store(waiting_keyframe, std::memory_order_relaxed);
}

void ToggleVisible() {
    g_visible.store(!g_visible.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

bool IsVisible() { return g_visible.load(std::memory_order_relaxed); }

Metrics Snapshot() { return SnapshotAt(std::chrono::steady_clock::now()); }

Metrics SnapshotAt(const std::chrono::steady_clock::time_point now) {
    // 速率采样只在本函数（UI/测试线程）推进，工作线程仅更新原子累计值。
    g_packet_rate.Observe(CounterValue(Counter::Packets), now);
    g_byte_rate.Observe(CounterValue(Counter::Bytes), now);
    g_complete_rate.Observe(CounterValue(Counter::CompleteFrames), now);
    g_decode_rate.Observe(CounterValue(Counter::DecodedFrames), now);
    g_display_rate.Observe(CounterValue(Counter::DisplayedFrames), now);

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
    std::uint32_t recent = 0;
    for (const std::uint32_t bucket : g_drop_ring) recent += bucket;
    m.recent_drops = static_cast<int>(recent);
    m.video_width = g_video_width.load(std::memory_order_relaxed);
    m.video_height = g_video_height.load(std::memory_order_relaxed);
    m.visible = g_visible.load(std::memory_order_relaxed);
    m.fps = m.frame_ms > 0.01 ? static_cast<float>(1000.0 / m.frame_ms) : 0.0f;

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
    return m;
}

ScopedTimer::~ScopedTimer() {
    if (sink_ == nullptr) return;
    const auto elapsed = std::chrono::steady_clock::now() - start_;
    sink_(std::chrono::duration<double, std::milli>(elapsed).count());
}

}  // namespace RoboGo::app::perf
