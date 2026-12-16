// perf_stats.cpp：性能指标的原子存储、视频累计计数与 UI 线程滑动窗口快照。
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

// 匿名命名空间：进程级累计状态、采样环和纯计算辅助函数只在本翻译单元可见。
namespace {

// 指数滑动平均系数：约 7 个样本后旧值权重降到不足 1/3，既能显示趋势又不被单帧尖峰带偏。
constexpr double kSmoothing = 0.15;
// 视频计数器枚举别名，缩短数组下标转换。
using Counter = video::VideoCounter;
// 计数器个数，用于数组容量与下标越界检查（枚举值可能被外部误用）。
constexpr std::size_t kCounterCount = static_cast<std::size_t>(Counter::Count);

// 以下均为进程级单例：写入方只做 relaxed 原子操作，读取方接受“稍微过期”的读数，
// 不需要跨变量顺序保证，因此是最低成本的一致性模型。
// 解码耗时指数滑动平均值（毫秒），由解码线程原子写。
std::atomic<double> g_decode_ms{0.0};
// YUV→RGBA 转换耗时 EMA（毫秒）。
std::atomic<double> g_convert_ms{0.0};
// 纹理上传耗时 EMA（毫秒）。
std::atomic<double> g_upload_ms{0.0};
// 界面构建耗时 EMA（毫秒）。
std::atomic<double> g_ui_ms{0.0};
// 整帧耗时 EMA（毫秒）。
std::atomic<double> g_frame_ms{0.0};
// 主线程纯 CPU 耗时 EMA（毫秒）。
std::atomic<double> g_main_cpu_ms{0.0};
// RenderFrame 成功提交的累计次数（实测渲染 fps 的计数源）。
std::atomic<std::uint64_t> g_rendered_frames{0};
// 单个视频分片处理耗时 EMA（毫秒）。
std::atomic<double> g_packet_handle_ms{0.0};
// 当前待显示视频队列深度。
std::atomic<int> g_udp_queue{0};
// 最近一次记录的 MQTT 下行队列深度。
std::atomic<int> g_mqtt_queue{0};
// MQTT 下行队列历史峰值深度。
std::atomic<int> g_mqtt_queue_max{0};
// 视频帧池已借出且未归还的缓冲数。
std::atomic<int> g_video_pool_in_use{0};
// 显示队列累计丢弃帧数。
std::atomic<uint64_t> g_dropped{0};
// 上传槽忙导致跳过的新帧数。
std::atomic<uint64_t> g_upload_skipped{0};
// 独立视频上传提交次数。
std::atomic<uint64_t> g_upload_submits{0};
// 转换前高水位丢帧数。
std::atomic<uint64_t> g_preconvert_dropped{0};
// MQTT 同 topic 状态消息合并次数。
std::atomic<uint64_t> g_mqtt_merged{0};
// MQTT 可靠消息满队列等待次数。
std::atomic<uint64_t> g_mqtt_backpressure{0};
// MQTT 队列停止后的拒绝入队次数。
std::atomic<uint64_t> g_mqtt_stopped{0};
// GPU 上传时间戳（毫秒）；-1 表示尚无可用结果。
std::atomic<double> g_gpu_upload_ms{-1.0};
// GPU 渲染时间戳（毫秒）；-1 表示尚无可用结果。
std::atomic<double> g_gpu_render_ms{-1.0};
// 交换链实际图像数。
std::atomic<uint32_t> g_swapchain_images{0};
// F12 性能浮层是否可见。
std::atomic<bool> g_visible{false};
// 当前视频宽度，0 表示尚未记录。
std::atomic<int> g_video_width{0};
// 当前视频高度，0 表示尚未记录。
std::atomic<int> g_video_height{0};
// present/zero-copy 是低频字符串状态，读写时用短锁，避免 atomic<string>。
std::mutex g_status_mutex;
// 实际呈现模式，低频字符串，受 g_status_mutex 保护。
std::string g_present_mode{"unknown"};
// 零拷贝策略或 CPU 回退原因文本，受 g_status_mutex 保护。
std::string g_zero_copy_status{"cpu"};

// 分位数采样环：写热路径只做一次 relaxed store，不分配、不加锁；
// 排序与拷贝只发生在 Snapshot（F12 打开时，UI 线程）。
// 容量 256 覆盖约 4 秒 @60fps，足以观察长尾而内存固定。
struct StageSamples {
    // 采样环容量：覆盖约 4 秒 @60fps 的长尾样本。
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
        // 原子取得本帧的写位置序号；多线程同时记录也不会使用同一序号。
        const std::uint32_t index = written.fetch_add(1, std::memory_order_relaxed);
        // 序号对容量取模得到环形下标，并以宽松序写入浮点样本。
        samples[index % kCapacity].store(static_cast<float>(milliseconds),
                                         // 原子写回显示帧龄（宽松内存序）。
                                         std::memory_order_relaxed);
    }
};

// 各阶段的采样环；与上面的 EMA 指标一一对应，但主要供 p95/p99 使用。
StageSamples g_decode_samples;
// YUV→RGBA 转换耗时采样环。
StageSamples g_convert_samples;
// 纹理上传耗时采样环。
StageSamples g_upload_samples;
// 界面构建耗时采样环。
StageSamples g_ui_samples;
// 整帧耗时采样环。
StageSamples g_frame_samples;
// 主线程纯 CPU 耗时采样环。
StageSamples g_main_cpu_samples;

// 视频累计计数：下标即 VideoCounter 枚举值，热路径 fetch_add，读取端直接 load。
std::array<std::atomic<std::uint64_t>, kCounterCount> g_video_counters{};
// 帧龄（微秒）：-1 表示尚未有样本，Snapshot 据此输出 0 而不是负数。
std::atomic<std::int64_t> g_decode_age_us{-1};
// 显示帧龄（微秒）：-1 表示尚无显示样本。
std::atomic<std::int64_t> g_display_age_us{-1};
// 管线状态以 int 存储，避免 std::atomic 对枚举的额外要求；读出时再 static_cast 回枚举。
std::atomic<int> g_codec{static_cast<int>(video::VideoCodec::Unknown)};
// 当前码流模式的原子镜像（存储为 int，读出时转回枚举）。
std::atomic<int> g_codec_mode{static_cast<int>(video::CodecMode::Hevc)};
// 解码器是否成功打开。
std::atomic<bool> g_decoder_available{false};
// 是否正在等待关键帧（随机访问点）。
std::atomic<bool> g_waiting_keyframe{true};

// 速率采样器：只在主线程 TickRates 中 Observe，故不需要原子保护；
// 每个采样器独立维护自己的 50ms 采样序列（容量见 video_stats.hpp）。
video::SlidingRate g_packet_rate;
// UDP 载荷字节数速率采样器。
video::SlidingRate g_byte_rate;
// 完整重组帧数速率采样器。
video::SlidingRate g_complete_rate;
// 解码输出帧数速率采样器。
video::SlidingRate g_decode_rate;
// 视频显示帧数速率采样器。
video::SlidingRate g_display_rate;
// 实测渲染提交速率；与 g_display_rate（视频上屏帧率）分开统计。
video::SlidingRate g_render_rate;

// 丢弃速率环形窗口：每秒一个桶，桶内存该秒的丢帧速率；
// 快照把 10 个桶相加即“最近 10 秒总丢帧数”（沿用旧面板口径）。
// 只在主循环每帧调用 RecordQueues，与 Snapshot 同线程（UI 线程），故无需原子。
constexpr int kDropWindowSeconds = 10;
// 最近 10 个一秒桶的丢帧速率。
std::array<std::uint32_t, kDropWindowSeconds> g_drop_ring{};
// 当前待更新的丢帧速率桶下标。
int g_drop_ring_index = 0;
// 上一次一秒采样时的累计丢帧总数。
std::uint64_t g_drop_last_total = 0;
// 上一次丢帧速率采样时刻。
std::chrono::steady_clock::time_point g_drop_last_sample{};

/**
 * @brief 把一次采样并入指数滑动平均。
 * @param target 目标指标（原子 double）。
 * @param sample 本次毫秒数；负值表示“无有效样本”，直接丢弃。
 * @note 首次有效值直接作为初值，避免从 0 缓慢爬升导致面板开局读数偏低。
 */
void Blend(std::atomic<double> &target, const double sample) {
    // 负值表示无效耗时或未就绪，不参与平均。
    if (sample < 0.0) return;
    // 宽松读取旧 EMA；允许不同写入线程看到略旧值。
    const double previous = target.load(std::memory_order_relaxed);
    // 首个有效样本直接作为初值，后续按平滑系数融合。
    const double blended = previous <= 0.0 ? sample
                                           // 上一行的三元表达式续行：计算新旧样本加权值。
                                           : previous * (1.0 - kSmoothing) + sample * kSmoothing;
    // 将融合后的 EMA 写回原子变量。
    target.store(blended, std::memory_order_relaxed);
}

// 读取单个视频计数器的当前值（relaxed 即可，用于速率差分与面板显示）。
std::uint64_t CounterValue(const Counter counter) {
    // 按枚举下标宽松读取累计值，供差分速率和快照使用。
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
                           // 函数参数续行：区间结束时间点。
                           const std::chrono::steady_clock::time_point end) {
    // 无时标或终点不晚于起点时返回 0，避免把无效时间显示成巨大/负帧龄。
    if (start.time_since_epoch().count() == 0 || end <= start) return 0;
    // 计算起止时间差并转换为整数微秒。
    return std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
}

// 取已排序样本的百分位：ceil(percent% × count) - 1，至少取第 0 个。
// 用整数向上取整避免浮点误差把 p95 算成第 94 百分位；索引再做一次上界钳制。
double PercentileOf(const std::array<float, StageSamples::kCapacity> &sorted,
                    // 函数参数续行：样本数量与百分位。
                    const std::uint32_t count, const std::uint32_t percent) {
    // 由百分比计算向上取整的样本名次，避免浮点误差导致档位偏低。
    const std::uint32_t rank = (count * percent + 99U) / 100U;
    // 名次转零基下标；第 0 名至少对应下标 0。
    const std::uint32_t index = rank > 0 ? rank - 1U : 0U;
    // 下标钳制到有效范围并返回排序后的样本值。
    return sorted[index < count ? index : count - 1U];
}

// 仅在本文件内部传递 p95/p99，避免为两个 double 额外定义一套公共结构。
struct StagePercentiles {
    // P95 结果，无样本时保持 0。
    double p95 = 0.0;
    // P99 结果，无样本时保持 0。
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
    // 读取累计写入序号，用于确定本次可拷贝的样本数。
    const std::uint32_t written = stage.written.load(std::memory_order_relaxed);
    // 有效样本数不超过环容量；超过容量后只统计最近一轮。
    const std::uint32_t count = std::min(written, StageSamples::kCapacity);
    // 没有任何样本时直接返回全零分位数。
    if (count == 0) return {};
    // 本地排序数组只在快照线程使用，避免排序影响热路径。
    std::array<float, StageSamples::kCapacity> sorted{};
    // 逐个读取有效样本；环写并发可能带来新旧混合，但不会破坏数组。
    for (std::uint32_t i = 0; i < count; ++i) {
        // 将原子浮点样本复制到本地数组。
        sorted[i] = stage.samples[i].load(std::memory_order_relaxed);
    }
    // 只排序前 count 个有效元素。
    std::sort(sorted.begin(), sorted.begin() + count);
    // 由排序结果计算 P95/P99，并以聚合值返回。
    return {.p95 = PercentileOf(sorted, count, 95), .p99 = PercentileOf(sorted, count, 99)};
}

}  // namespace

// 以下 Record* 均为热路径写入：更新 EMA 指标，同时把样本投入对应分位数环。
// 一次调用只有两次 relaxed 原子操作，可在渲染/解码线程直接调用。
void RecordDecode(const double milliseconds) {
    // 更新解码耗时 EMA。
    Blend(g_decode_ms, milliseconds);
    // 写入解码耗时样本环，供分位数统计。
    g_decode_samples.Record(milliseconds);
}
// 记录视频帧转换耗时（毫秒）并更新分位数样本。
void RecordConvert(const double milliseconds) {
    // 更新转换耗时 EMA。
    Blend(g_convert_ms, milliseconds);
    // 写入转换耗时样本环。
    g_convert_samples.Record(milliseconds);
}
// 记录纹理上传耗时（毫秒）并更新分位数样本。
void RecordUpload(const double milliseconds) {
    // 更新上传耗时 EMA。
    Blend(g_upload_ms, milliseconds);
    // 写入上传耗时样本环。
    g_upload_samples.Record(milliseconds);
}
// 记录界面构建耗时（毫秒）并更新分位数样本。
void RecordUi(const double milliseconds) {
    // 更新界面构建耗时 EMA。
    Blend(g_ui_ms, milliseconds);
    // 写入界面耗时样本环。
    g_ui_samples.Record(milliseconds);
}
// 记录整帧耗时（毫秒）并更新分位数样本。
void RecordFrame(const double milliseconds) {
    // 更新整帧耗时 EMA。
    Blend(g_frame_ms, milliseconds);
    // 写入整帧耗时样本环。
    g_frame_samples.Record(milliseconds);
}
// 记录主线程 CPU 耗时（毫秒）并更新分位数样本。
void RecordMainCpu(const double milliseconds) {
    // 更新主线程 CPU 耗时 EMA。
    Blend(g_main_cpu_ms, milliseconds);
    // 写入主线程 CPU 耗时样本环。
    g_main_cpu_samples.Record(milliseconds);
}
// 分片处理耗时只更新 EMA，不进入分位数采样环。
void RecordPacketHandle(const double milliseconds) { Blend(g_packet_handle_ms, milliseconds); }

// 视频流分辨率：只在探测到/切换码流时更新，面板按需读取。
void RecordVideoSize(const int width, const int height) {
    // 原子记录视频宽度。
    g_video_width.store(width, std::memory_order_relaxed);
    // 原子记录视频高度。
    g_video_height.store(height, std::memory_order_relaxed);
}

/**
 * @brief 记录待显示队列深度，并按秒采样“丢帧速率”。
 * @param udp_queue_depth 当前队列中待显示的帧数。
 * @note 丢帧速率用“累计丢帧数差分 / 实际经过秒数”得到，因此这里承担了状态推进；
 *       首次调用只建立基线，两次采样间隔不足 1 秒时直接返回，避免短间隔放大尖峰。
 */
void RecordQueues(const int udp_queue_depth) {
    // 更新当前 UDP 队列深度。
    g_udp_queue.store(udp_queue_depth, std::memory_order_relaxed);

    // 取本次队列统计的稳态时钟时刻。
    const auto now = std::chrono::steady_clock::now();
    // 首次调用：epoch 为 0 说明还没建立基线，只记下当前累计值。
    if (g_drop_last_sample.time_since_epoch().count() == 0) {
        // 建立首个丢帧速率采样的时间基线。
        g_drop_last_sample = now;
        // 同时记录当前累计丢帧数，作为后续差分起点。
        g_drop_last_total = g_dropped.load(std::memory_order_relaxed);
        // 首次调用不生成速率桶。
        return;
    }
    // 计算距上次丢帧采样的实际时长。
    const std::chrono::duration<double> elapsed = now - g_drop_last_sample;
    // 不足一秒不更新，避免短窗口把速率放大。
    if (elapsed.count() < 1.0) return;
    // 读取当前累计丢帧总数。
    const std::uint64_t total = g_dropped.load(std::memory_order_relaxed);
    // 无符号差分：累计值单调递增，即使并发 AddDroppedFrame 也只会多算不会为负。
    // 计算自上次采样以来的新增丢帧数。
    const std::uint64_t delta = total - g_drop_last_total;
    // 下限 1ms：防止极端调度下 elapsed 接近 0 导致速率溢出。
    const double seconds = std::max(elapsed.count(), 0.001);
    // 将每秒丢帧数写入当前环形桶。
    g_drop_ring[g_drop_ring_index] = static_cast<std::uint32_t>(delta / seconds);
    // 推进桶下标并在 10 秒后回绕。
    g_drop_ring_index = (g_drop_ring_index + 1) % kDropWindowSeconds;
    // 保存本次累计总数，供下次差分。
    g_drop_last_total = total;
    // 保存本次采样时刻，供下次计算经过秒数。
    g_drop_last_sample = now;
}

// 显示队列丢弃一帧时自增；与 RecordQueues 的差分采样配合得到丢帧速率。
// 原子自增累计丢帧数。
void AddDroppedFrame() { g_dropped.fetch_add(1, std::memory_order_relaxed); }

// MQTT 下行队列深度：存当前值，并用 CAS 维护历史峰值。
void RecordMqttQueue(const int depth) {
    // 先发布当前队列深度。
    g_mqtt_queue.store(depth, std::memory_order_relaxed);
    // 峰值用 CAS 更新：只有更深时才递增，避免覆盖历史峰值。
    // 读取历史峰值，作为 CAS 初始比较值。
    int previous = g_mqtt_queue_max.load(std::memory_order_relaxed);
    // 仅当当前深度更大时尝试更新；CAS 失败会把 previous 更新为最新峰值。
    while (depth > previous && 
        // 空循环体：compare_exchange_weak 已完成重试所需的全部工作。
        !g_mqtt_queue_max.compare_exchange_weak(previous, depth, std::memory_order_relaxed)) {
    }
}

// 帧池已借出缓冲数：用于判断“池是否被长期占满”。
void RecordVideoPool(const int in_use) {
    // 发布帧池借出计数快照。
    g_video_pool_in_use.store(in_use, std::memory_order_relaxed);
}

// 上传跳过事件计数加一。
void AddUploadSkipped() { g_upload_skipped.fetch_add(1, std::memory_order_relaxed); }
// 独立上传提交事件计数加一。
void AddUploadSubmit() { g_upload_submits.fetch_add(1, std::memory_order_relaxed); }
// 转换前丢帧事件计数加一。
void AddPreconvertDropped() { g_preconvert_dropped.fetch_add(1, std::memory_order_relaxed); }

// 发布 MQTT 队列累计统计（合并、背压、停止拒绝次数）。
void RecordMqttQueueStats(const std::uint64_t merged, const std::uint64_t backpressure,
                          // 函数参数续行：停止拒绝计数。
                          const std::uint64_t stopped) {
    // 用队列累计快照覆盖合并次数。
    g_mqtt_merged.store(merged, std::memory_order_relaxed);
    // 覆盖满队列等待次数。
    g_mqtt_backpressure.store(backpressure, std::memory_order_relaxed);
    // 覆盖停止拒绝次数。
    g_mqtt_stopped.store(stopped, std::memory_order_relaxed);
}

// 发布本帧 GPU 上传与渲染耗时（毫秒）。
void RecordGpuTiming(const double upload_ms, const double render_ms) {
    // -1 表示本帧无上传或查询未就绪，允许覆盖旧值，避免显示陈旧的 GPU 时间。
    // 发布本帧 GPU 上传耗时。
    g_gpu_upload_ms.store(upload_ms, std::memory_order_relaxed);
    // 发布本帧 GPU 渲染耗时。
    g_gpu_render_ms.store(render_ms, std::memory_order_relaxed);
}

// 发布呈现模式文本与交换链图像数。
void RecordPresentInfo(const std::string_view mode, const std::uint32_t image_count) {
    {
        // 短锁保护 present 字符串的 assign，避免与快照复制并发。
        std::lock_guard lock(g_status_mutex);
        // 更新实际呈现模式文本。
        g_present_mode.assign(mode);
    }
    // 原子发布交换链图像数，无需进入字符串锁。
    g_swapchain_images.store(image_count, std::memory_order_relaxed);
}

// 发布零拷贝状态文本。
void RecordZeroCopyStatus(const std::string_view status) {
    // 锁定状态字符串后再更新零拷贝说明。
    std::lock_guard lock(g_status_mutex);
    // 保存零拷贝策略或回退原因。
    g_zero_copy_status.assign(status);
}

/**
 * @brief 累加一个视频计数器。
 * @param counter 计数器枚举；越界下标直接忽略，避免误用枚举时越界写。
 * @param delta 增量，默认 1；为 0 时跳过（省一次原子操作）。
 */
void AddVideoCounter(const Counter counter, const std::uint64_t delta) {
    // 将枚举转换为数组下标。
    const auto index = static_cast<std::size_t>(counter);
    // 同时检查枚举边界和非零增量，防止越界写和无意义原子操作。
    if (index < kCounterCount && delta != 0) {
        // 对合法计数器累加 delta。
        g_video_counters[index].fetch_add(delta, std::memory_order_relaxed);
    }
}

// 读取视频计数器；越界返回 0，保持与 AddVideoCounter 相同的容错口径。
std::uint64_t GetVideoCounter(const Counter counter) {
    // 将枚举转换为下标。
    const auto index = static_cast<std::size_t>(counter);
    // 合法枚举读取计数器，非法枚举返回 0。
    return index < kCounterCount ? CounterValue(counter) : 0;
}

/**
 * @brief 记录一次解码输出，并更新“重组完成 -> 解码输出”的帧龄。
 * @param reassembled_at 该 AU 重组完成的时刻；为默认值时帧龄按 0 处理。
 * @note 帧龄用稳态时钟之差，故不受系统时间调整影响。
 */
void RecordDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    // 解码输出帧累计数加一。
    AddVideoCounter(Counter::DecodedFrames);
    // 计算重组到解码输出的微秒帧龄并原子发布。
    g_decode_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                          // 原子写入当前码流模式（宽松内存序）。
                          std::memory_order_relaxed);
}

// 记录一次新视频帧的显示事件，并更新“重组完成 -> 主循环完成 RenderFrame 调用”的帧龄。
void RecordDisplayedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    // 已显示的新视频帧计数加一。
    AddVideoCounter(Counter::DisplayedFrames);
    // 计算重组到本次显示记录的帧龄并发布。
    g_display_age_us.store(ElapsedMicros(reassembled_at, std::chrono::steady_clock::now()),
                           // 原子写入是否等待关键帧（宽松内存序）。
                           std::memory_order_relaxed);
}

// 每轮主循环完成 RenderFrame 调用时累计一次；速率由主循环每帧 TickRates 计算。
// 交换链过期时后端可能在内部跳过提交，因此这里统计的是渲染调用次数的近似值。
void RecordRenderedFrame() {
    // 每完成一次 RenderFrame 调用就累加渲染次数。
    g_rendered_frames.fetch_add(1, std::memory_order_relaxed);
}

/**
 * @brief 每帧推进所有滑动速率采样器（必须由主线程调用）。
 * @param now 本帧统一时间基准。
 * @note 旧实现只在 F12 快照里 Observe，面板刚打开时 1s/5s 窗口没有历史，两个数值会相同；
 *       现在与面板是否可见解耦。SnapshotAt 不再推进采样，只读当前窗口。
 */
void TickRates(const std::chrono::steady_clock::time_point now) {
    // 用当前 Packets 累计值更新收包速率窗口。
    g_packet_rate.Observe(CounterValue(Counter::Packets), now);
    // 用当前 Bytes 累计值更新字节速率窗口。
    g_byte_rate.Observe(CounterValue(Counter::Bytes), now);
    // 用完整重组帧累计值更新重组速率窗口。
    g_complete_rate.Observe(CounterValue(Counter::CompleteFrames), now);
    // 用解码帧累计值更新解码速率窗口。
    g_decode_rate.Observe(CounterValue(Counter::DecodedFrames), now);
    // 用显示帧累计值更新视频显示速率窗口。
    g_display_rate.Observe(CounterValue(Counter::DisplayedFrames), now);
    // 用实测渲染累计值更新渲染速率窗口。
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
                         // 函数参数续行：可用性与等待关键帧标记。
                         const bool available, const bool waiting_keyframe) {
    // 发布实际视频编码类型。
    g_codec.store(static_cast<int>(codec), std::memory_order_relaxed);
    // 发布启动时选择的 codec 模式。
    g_codec_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
    // 发布解码器可用状态。
    g_decoder_available.store(available, std::memory_order_relaxed);
    // 发布是否仍在等待关键帧。
    g_waiting_keyframe.store(waiting_keyframe, std::memory_order_relaxed);
}

// F12 面板可见性开关：按键切换后由面板绘制入口读取，决定这一帧是否画性能页。
void ToggleVisible() {
    // 读取旧可见性并写回相反值。
    g_visible.store(!g_visible.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// 面板是否可见；可见性本身也参与快照，供绘制侧决定是否跳过统计。
// 返回 F12 浮层的原子可见状态。
bool IsVisible() { return g_visible.load(std::memory_order_relaxed); }

// 以当前单调时钟取快照（面板常规入口）。
// 以当前稳态时钟生成快照。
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
    // 读取解码耗时 EMA。
    m.decode_ms = g_decode_ms.load(std::memory_order_relaxed);
    // 读取转换耗时 EMA。
    m.convert_ms = g_convert_ms.load(std::memory_order_relaxed);
    // 读取上传耗时 EMA。
    m.upload_ms = g_upload_ms.load(std::memory_order_relaxed);
    // 读取界面耗时 EMA。
    m.ui_ms = g_ui_ms.load(std::memory_order_relaxed);
    // 读取整帧耗时 EMA。
    m.frame_ms = g_frame_ms.load(std::memory_order_relaxed);
    // 读取主线程 CPU 耗时 EMA。
    m.main_cpu_ms = g_main_cpu_ms.load(std::memory_order_relaxed);
    // 复制并排序解码样本，计算分位数。
    const StagePercentiles decode = SnapshotPercentiles(g_decode_samples);
    // 保存解码 P95。
    m.decode_p95 = decode.p95;
    // 保存解码 P99。
    m.decode_p99 = decode.p99;
    // 计算转换阶段分位数。
    const StagePercentiles convert = SnapshotPercentiles(g_convert_samples);
    // 保存转换 P95。
    m.convert_p95 = convert.p95;
    // 保存转换 P99。
    m.convert_p99 = convert.p99;
    // 计算上传阶段分位数。
    const StagePercentiles upload = SnapshotPercentiles(g_upload_samples);
    // 保存上传 P95。
    m.upload_p95 = upload.p95;
    // 保存上传 P99。
    m.upload_p99 = upload.p99;
    // 计算并保存界面构建 P95。
    m.ui_p95 = SnapshotPercentiles(g_ui_samples).p95;
    // 计算并保存整帧耗时 P95。
    m.frame_p95 = SnapshotPercentiles(g_frame_samples).p95;
    // 计算并保存主线程 CPU P95。
    m.main_cpu_p95 = SnapshotPercentiles(g_main_cpu_samples).p95;
    // 读取 UDP 队列深度。
    m.udp_queue = g_udp_queue.load(std::memory_order_relaxed);
    // 读取 MQTT 当前队列深度。
    m.mqtt_queue = g_mqtt_queue.load(std::memory_order_relaxed);
    // 读取 MQTT 队列历史峰值。
    m.mqtt_queue_max = g_mqtt_queue_max.load(std::memory_order_relaxed);
    // 读取帧池借出数量。
    m.video_pool_in_use = g_video_pool_in_use.load(std::memory_order_relaxed);
    // 读取累计丢帧数。
    m.dropped_frames = g_dropped.load(std::memory_order_relaxed);
    // 丢帧窗口合计：桶内是每秒丢帧数，求和即最近 10 秒总丢帧，与旧面板口径一致。
    // 初始化最近 10 秒丢帧合计。
    std::uint32_t recent = 0;
    // 遍历所有一秒桶并累加丢帧速率。
    for (const std::uint32_t bucket : g_drop_ring) recent += bucket;
    // 转为 int 供既有面板字段使用。
    m.recent_drops = static_cast<int>(recent);
    // 读取视频宽度。
    m.video_width = g_video_width.load(std::memory_order_relaxed);
    // 读取视频高度。
    m.video_height = g_video_height.load(std::memory_order_relaxed);
    // 读取性能浮层可见性。
    m.visible = g_visible.load(std::memory_order_relaxed);
    // 帧率由整帧耗时的 EMA 反推；低于 0.01ms 视为无效样本，避免除出荒谬的巨大值。
    // 由整帧毫秒数换算 FPS；异常小或无效值输出 0。
    m.fps = m.frame_ms > 0.01 ? static_cast<float>(1000.0 / m.frame_ms) : 0.0f;
    // 实测渲染提交速率：由 TickRates 每帧采样，与 EMA 估算的 fps 并列展示。
    // 查询最近 1 秒实测渲染帧率。
    m.render_fps_1s = g_render_rate.Rate(now, 1.0);
    // 查询最近 5 秒实测渲染帧率。
    m.render_fps_5s = g_render_rate.Rate(now, 5.0);
    // 近似 Present/驱动等待：整帧与主线程 CPU 的差值；负值钳到 0（计时口径/调度噪声）。
    // 整帧与主线程 CPU 的差值近似为呈现等待，并钳制负值。
    m.present_wait_ms = std::max(0.0, m.frame_ms - m.main_cpu_ms);

    // 读取 UDP 数据报累计数。
    m.packets = CounterValue(Counter::Packets);
    // 读取 UDP 载荷字节累计数。
    m.bytes = CounterValue(Counter::Bytes);
    // 读取完整重组帧累计数。
    m.complete_frames = CounterValue(Counter::CompleteFrames);
    // 读取放弃帧累计数。
    m.abandoned_frames = CounterValue(Counter::AbandonedFrames);
    // 读取重复分片累计数。
    m.duplicate_shards = CounterValue(Counter::DuplicateShards);
    // 读取坏包累计数。
    m.bad_packets = CounterValue(Counter::BadPackets);
    // 读取帧序号缺口累计数。
    m.frame_gaps = CounterValue(Counter::FrameGaps);
    // 读取接收队列满导致的丢包数。
    m.queue_dropped_packets = CounterValue(Counter::QueueDroppedPackets);
    // 读取分片缓冲池命中数。
    m.pool_hits = CounterValue(Counter::PoolHits);
    // 读取分片缓冲池未命中数。
    m.pool_misses = CounterValue(Counter::PoolMisses);
    // 读取大块独立分配次数。
    m.large_packet_allocations = CounterValue(Counter::LargePacketAllocations);
    // 读取分片处理耗时 EMA。
    m.packet_handle_ms = g_packet_handle_ms.load(std::memory_order_relaxed);
    // 查询 1 秒收包速率。
    m.packet_rate_1s = g_packet_rate.Rate(now, 1.0);
    // 查询 5 秒收包速率。
    m.packet_rate_5s = g_packet_rate.Rate(now, 5.0);
    // 查询 1 秒完整重组帧率。
    m.rx_fps_1s = g_complete_rate.Rate(now, 1.0);
    // 查询 5 秒完整重组帧率。
    m.rx_fps_5s = g_complete_rate.Rate(now, 5.0);
    // 字节速率换算为 Mbps：乘 8 后除以 1,000,000。
    m.rx_mbps_1s = g_byte_rate.Rate(now, 1.0) * 8.0 / 1'000'000.0;
    // 查询 5 秒平均吞吐量并换算 Mbps。
    m.rx_mbps_5s = g_byte_rate.Rate(now, 5.0) * 8.0 / 1'000'000.0;

    // 读取成功解码帧累计数。
    m.decoded_frames = CounterValue(Counter::DecodedFrames);
    // 读取解码错误累计数。
    m.decode_errors = CounterValue(Counter::DecodeErrors);
    // 读取等待关键帧丢弃计数。
    m.keyframe_waits = CounterValue(Counter::KeyframeWaits);
    // 读取解码器重置次数。
    m.decoder_resets = CounterValue(Counter::DecoderResets);
    // 查询 1 秒解码帧率。
    m.decode_fps_1s = g_decode_rate.Rate(now, 1.0);
    // 查询 5 秒解码帧率。
    m.decode_fps_5s = g_decode_rate.Rate(now, 5.0);
    // 读取最近解码帧龄（微秒）。
    const auto decode_age_us = g_decode_age_us.load(std::memory_order_relaxed);
    // 非负帧龄换算为毫秒，负值按尚无样本输出 0。
    m.decode_latency_ms = decode_age_us >= 0 ? static_cast<double>(decode_age_us) / 1000.0 : 0.0;
    // 将原子 int 还原为视频编码枚举。
    m.codec = static_cast<video::VideoCodec>(g_codec.load(std::memory_order_relaxed));
    // 将原子 int 还原为 codec 模式枚举。
    m.codec_mode = static_cast<video::CodecMode>(g_codec_mode.load(std::memory_order_relaxed));
    // 读取解码器可用状态。
    m.decoder_available = g_decoder_available.load(std::memory_order_relaxed);
    // 读取等待关键帧状态。
    m.waiting_keyframe = g_waiting_keyframe.load(std::memory_order_relaxed);

    // 读取已显示新视频帧累计数。
    m.displayed_frames = CounterValue(Counter::DisplayedFrames);
    // 查询 1 秒视频显示帧率。
    m.display_fps_1s = g_display_rate.Rate(now, 1.0);
    // 查询 5 秒视频显示帧率。
    m.display_fps_5s = g_display_rate.Rate(now, 5.0);
    // 读取最近显示帧龄（微秒）。
    const auto display_age_us = g_display_age_us.load(std::memory_order_relaxed);
    // 非负显示帧龄换算为毫秒，无样本时为 0。
    m.frame_age_ms = display_age_us >= 0 ? static_cast<double>(display_age_us) / 1000.0 : 0.0;

    // 读取上传跳过累计数。
    m.upload_skipped = g_upload_skipped.load(std::memory_order_relaxed);
    // 读取独立上传提交累计数。
    m.upload_submits = g_upload_submits.load(std::memory_order_relaxed);
    // 读取转换前丢帧累计数。
    m.preconvert_dropped = g_preconvert_dropped.load(std::memory_order_relaxed);
    // 读取 MQTT 合并累计数。
    m.mqtt_merged = g_mqtt_merged.load(std::memory_order_relaxed);
    // 读取 MQTT 背压等待累计数。
    m.mqtt_backpressure = g_mqtt_backpressure.load(std::memory_order_relaxed);
    // 读取 MQTT 停止拒绝累计数。
    m.mqtt_stopped = g_mqtt_stopped.load(std::memory_order_relaxed);
    // 读取 GPU 上传耗时，-1 表示无效。
    m.gpu_upload_ms = g_gpu_upload_ms.load(std::memory_order_relaxed);
    // 读取 GPU 渲染耗时，-1 表示无效。
    m.gpu_render_ms = g_gpu_render_ms.load(std::memory_order_relaxed);
    // 读取交换链图像数。
    m.swapchain_images = g_swapchain_images.load(std::memory_order_relaxed);
    // 字符串状态使用独立作用域加锁，缩短锁持有时间。
    {
        // 锁定 present/zero_copy 字符串。
        std::lock_guard lock(g_status_mutex);
        // 复制当前呈现模式到快照。
        m.present_mode = g_present_mode;
        // 复制零拷贝状态文本到快照。
        m.zero_copy_status = g_zero_copy_status;
    }
    // 返回集中读取的指标值对象。
    return m;
}

/**
 * @brief RAII 计时器析构：把作用域内耗时（毫秒）交给 sink_。
 * @note sink_ 为空时直接跳过，便于按编译期/运行期开关关闭统计而不改调用点。
 */
ScopedTimer::~ScopedTimer() {
    // 未提供耗时接收函数时不采集，直接返回。
    if (sink_ == nullptr) return;
    // 读取当前时刻并减去构造时的起点。
    const auto elapsed = std::chrono::steady_clock::now() - start_;
    // 将经过时间转换为毫秒并交给 sink。
    sink_(std::chrono::duration<double, std::milli>(elapsed).count());
}

}  // namespace RoboGo::app::perf
