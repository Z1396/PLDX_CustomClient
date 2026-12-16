// video_stats_test.cpp：视频 codec 探测、HEVC 参数集解析、滑动速率和累计计数的独立测试。
//
// 测试策略：用最小 NAL 样本验证字节前缀和参数集提取，用注入时间点驱动 SlidingRate，
// 避免真实 sleep；计数器采用前后差值，避免同进程其他用例的累计值造成干扰；
// TickRates 用固定步长推进，验证速率由主循环采样而非 SnapshotAt 临时修改。
// 锁死的契约：按 NAL 头前缀/id 判定 codec 的规则、CodecMode 文本解析（含大小写与别名）、
// 随机访问点判定、参数集识别与提取不丢字节、SlidingRate 的窗口过期语义、
// 以及 perf_stats 计数器的增量语义、TickRates 的窗口推进和快照只读性。
// 失败意味着：切到错误解码器、丢弃关键帧，或面板速率读数与实际流量不一致。
#include <chrono>  // 注入时间点、帧龄与 EMA 测试耗时。
#include <cmath>   // std::abs 与浮点误差比较。
#include <cstdio>  // 断言失败和测试汇总输出。
#include <vector>  // NAL 字节序列及拼接结果。

#include "app/perf_stats.hpp"  // 被测性能计数器、TickRates、SnapshotAt 和 EMA。
#include "video/video_stats.hpp"  // codec 探测、参数集工具和 SlidingRate。
#include "video/video_types.hpp"  // VideoCodec、VideoCounter 等枚举。
namespace {

int checks = 0;    // 断言总数。
int failures = 0;  // 失败数。

// 布尔断言：失败只打印不中断，一次运行看全所有回归点。
void Check(bool condition, const char *what) {
    ++checks;  // 累计检查。
    // 条件不成立时记录失败并输出检查点。
    if (!condition) {
        ++failures;                     // 记录失败。
        std::printf("FAIL %s\n", what);  // 输出失败检查点。
    }
}

// 整数断言：失败时同时打印期望与实际值。
void CheckEq(long long actual, long long expected, const char *what) {
    ++checks;  // 累计检查。
    // 数值不等时记录失败并打印期望与实际。
    if (actual != expected) {
        ++failures;  // 记录失败。
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected, actual);  // 打印两个数值便于定位差一错误。
    }
}

// 手工挑的最小 NAL 样本：只有 4 字节起始码 + NAL 头，足够驱动前缀判定，
// 但它们并不是可解码码流，不能拿去喂解码器。
const std::vector<std::uint8_t> kHevcVps{0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01};  // HEVC VPS NAL 头。
const std::vector<std::uint8_t> kHevcSps{0, 0, 0, 1, 0x42, 0x01, 0x01, 0x60};  // HEVC SPS NAL 头。
const std::vector<std::uint8_t> kHevcPps{0, 0, 0, 1, 0x44, 0x01, 0xc0, 0x4c};  // HEVC PPS NAL 头。
const std::vector<std::uint8_t> kHevcIdr{0, 0, 0, 1, 0x28, 0x01, 0xaf, 0x09};  // HEVC IDR 随机访问 NAL。
const std::vector<std::uint8_t> kH264Sps{0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e};  // H264 SPS。
const std::vector<std::uint8_t> kH264Idr{0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00};  // H264 IDR。
const std::vector<std::uint8_t> kJpeg{0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F'};  // JPEG SOI/JFIF 魔数。

// 把若干 NAL 段拼成一条码流，用来模拟“参数集 + IDR”这种真实 Annex-B 排列。
std::vector<std::uint8_t> Concat(std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> result;  // 拼接结果。
    for (const auto &part : parts) result.insert(result.end(), part.begin(), part.end());  // 逐段追加，保留起始码和全部字节。
    return result;  // 返回完整码流。
}

/**
 * @brief 验证 codec 探测、模式解析、随机访问点与参数集识别/提取。
 * @note 断言重点是“未知输入必须返回 Unknown 而不是猜一个”：猜错会让后续解码器选择错误，
 *       表现为黑屏且没有明显报错。参数集提取还要求一字节不丢，否则注入解码器后仍无法解码。
 */
void TestDetectionAndNals() {
    // 引入视频模块命名空间。
    using namespace RoboGo::video;
    Check(DetectCodec(kHevcVps) == VideoCodec::Hevc, "detect HEVC VPS");  // VPS 前缀应识别为 HEVC。
    Check(DetectCodec(kHevcIdr) == VideoCodec::Hevc, "detect HEVC IDR");  // IDR 也应识别为 HEVC。
    Check(DetectCodec(kH264Sps) == VideoCodec::H264, "detect H264 SPS");  // H264 SPS 识别。
    Check(DetectCodec(kH264Idr) == VideoCodec::H264, "detect H264 IDR");  // H264 IDR 识别。
    Check(DetectCodec(kJpeg) == VideoCodec::Jpeg, "detect JPEG magic");  // JPEG 魔数识别。
    const std::vector<std::uint8_t> unknown_bytes{0x12, 0x34, 0x56, 0x78};  // 不匹配任何已知 codec 的载荷。
    const std::vector<std::uint8_t> empty_bytes;                            // 空输入边界。
    Check(DetectCodec(unknown_bytes) == VideoCodec::Unknown, "unknown bytes stay unknown");  // 未知字节不得猜测 codec。
    Check(DetectCodec(empty_bytes) == VideoCodec::Unknown, "empty bytes stay unknown");  // 空输入必须安全返回 Unknown。

    CodecMode mode = CodecMode::Auto;  // 从 Auto 开始，验证每次成功解析都会覆盖。
    Check(ParseCodecMode("hevc", mode) && mode == CodecMode::Hevc, "parse hevc");  // 小写 hevc。
    Check(ParseCodecMode("H.264", mode) && mode == CodecMode::H264, "parse H.264");  // 带点别名 H.264。
    Check(ParseCodecMode("mjpeg", mode) && mode == CodecMode::Jpeg, "parse mjpeg");  // mjpeg 映射 Jpeg。
    Check(ParseCodecMode("AUTO", mode) && mode == CodecMode::Auto, "parse AUTO");  // 大写 AUTO 不区分大小写。
    Check(!ParseCodecMode("vp9", mode), "reject unsupported mode");  // 不支持的 VP9 必须拒绝。

    Check(IsRandomAccessPoint(kHevcIdr, VideoCodec::Hevc), "HEVC IDR is random access");  // HEVC IDR 可作为随机访问点。
    Check(!IsRandomAccessPoint(kHevcVps, VideoCodec::H264), "wrong codec no random access");  // codec 不匹配时不能按 HEVC 判定。
    Check(IsRandomAccessPoint(kH264Idr, VideoCodec::H264), "H264 IDR is random access");  // H264 IDR 是随机访问点。
    Check(IsRandomAccessPoint(kJpeg, VideoCodec::Jpeg), "JPEG is random access");  // 每张 JPEG 都可独立解码。

    const auto params = Concat({kHevcVps, kHevcSps, kHevcPps});  // 连续拼接 VPS/SPS/PPS。
    bool vps = false, sps = false, pps = false;                 // 输出各参数集是否出现。
    Check(ContainsHevcParameterSets(params, &vps, &sps, &pps), "contains HEVC params");  // 至少识别到参数集。
    Check(vps && sps && pps, "all VPS/SPS/PPS flags");  // 三个独立标志都必须置位。
    const auto extracted = ExtractHevcParameterSets(params);  // 提取参数集 NAL。
    Check(extracted == params, "extract retains all parameter NAL bytes");  // 全为参数集时提取结果必须逐字节相同。
    Check(!ContainsHevcParameterSets(kHevcIdr), "IDR is not a parameter set");  // IDR 不能误报为参数集。
}

/**
 * @brief 验证滑动速率在“有新流量 / 停止 / 空闲超过窗口 / 恢复”四种情况下的读数。
 * @note 时间点全部注入，读数不依赖真实时间。关键语义：首次 Observe 只建立基线（前后两点
 *       差值即速率）；窗口内无新样本时短窗口先归零，长窗口仍保留历史贡献；Reset 后归零。
 */
void TestSlidingRate() {
    // 简化滑动速率类型引用。
    using RoboGo::video::SlidingRate;
    // 复用速率窗口使用的时钟类型。
    using Clock = SlidingRate::Clock;
    SlidingRate rate;  // 默认空窗口。
    const auto t0 = Clock::time_point{} + std::chrono::seconds(1000);  // 非零起点，避免与默认时间点混淆。
    const auto t1 = t0 + std::chrono::seconds(1);                      // 第一个有效区间结束于 1s。

    rate.Observe(0, t0);    // 建立字节计数基线。
    rate.Observe(100, t1);  // 1 秒新增 100 字节。
    Check(std::abs(rate.Rate(t1, 1.0) - 100.0) < 1e-6, "1s rate initial interval");  // 1s 窗口为 100 B/s。
    Check(std::abs(rate.Rate(t1, 5.0) - 100.0) < 1e-6, "5s rate initial interval");  // 5s 窗口按实际 1s 区间归一化也为 100。

    const auto t2 = t0 + std::chrono::seconds(2);  // 距基线 2s。
    rate.Observe(100, t2);                         // 计数不增长，表示这一秒没有新流量。
    Check(rate.Rate(t2, 1.0) < 1e-6, "stopped traffic 1s rate falls to zero");  // 最近 1s 无增量，速率归零。
    Check(std::abs(rate.Rate(t2, 5.0) - 50.0) < 1e-6, "5s average retains earlier bytes");  // 5s 仍含前 100 字节，按 2s 有效跨度为 50。

    const auto t6 = t0 + std::chrono::seconds(6);  // 距首次样本 6s，已超过 5s 窗口。
    rate.Observe(100, t6);                         // 计数仍未增长，只更新观察点。
    Check(rate.Rate(t6, 1.0) < 1e-6, "after idle 1s still zero");  // 短窗口仍为 0。
    Check(rate.Rate(t6, 5.0) < 1e-6, "after idle 5s expires");  // 旧流量完全滑出 5s 窗口。

    const auto t7 = t0 + std::chrono::seconds(7);  // 恢复流量后的观察时刻。
    rate.Observe(300, t7);                         // 从 100 增至 300，新增 200 字节。
    Check(std::abs(rate.Rate(t7, 1.0) - 200.0) < 1e-6, "recovery reflected in 1s rate");  // 恢复增量应准确进入 1s 窗口。
    Check(rate.Rate(t7, 5.0) > 20.0, "recovery reflected in 5s rate");  // 长窗口也应反映恢复流量。

    // 回归：主循环约 60fps，若每次 Observe 都把最新点时间刷新为 now，
    // 采样点永远达不到 50ms，1s/5s 会错误相同且严重偏高。
    SlidingRate per_frame;  // 独立速率窗口，验证逐帧高频采样。
    const auto frame_t0 = t0 + std::chrono::seconds(10);  // 使用不同时间段，避免与上面的样本混合。
    per_frame.Observe(0, frame_t0);                       // 建立帧计数基线。
    std::uint64_t frames = 0;                             // 已观察的累计帧数。
    // 以约 62.5fps 连续观察 300 帧。
    for (int frame = 1; frame <= 300; ++frame) {
        ++frames;  // 每帧计数加一。
        per_frame.Observe(frames, frame_t0 + std::chrono::milliseconds(frame * 16));  // 约 62.5fps 的连续采样。
    }
    const auto frame_t5 = frame_t0 + std::chrono::milliseconds(4800);  // 第 300 帧附近的评估时刻。
    const double one_second = per_frame.Rate(frame_t5, 1.0);  // 计算 1s 窗口帧率。
    const double five_seconds = per_frame.Rate(frame_t5, 5.0);  // 计算 5s 窗口帧率。
    // 校验 1s 窗口读数接近实际 60fps。
    Check(one_second > 55.0 && one_second < 67.0,
          "per-frame Observe keeps a real 1s window");  // 1s 读数应接近实际 60fps，而非异常高。
    // 校验 5s 窗口读数接近平均帧率。
    Check(five_seconds > 55.0 && five_seconds < 67.0,
          "per-frame Observe keeps a real 5s window");  // 5s 读数同样接近平均帧率。

    rate.Reset();  // 清空采样历史。
    Check(rate.Rate(t7, 1.0) == 0.0, "reset clears rate");  // Reset 后不得残留旧速率。
}

/**
 * @brief 验证 perf_stats 的计数器与快照基本契约。
 * @note 计数器用“增量”断言而非绝对值：全局原子量在同一进程内可能已被其他用例累加。
 *       快照只断言非负性，避免把速率/延迟的具体数值写死成易碎断言。
 */
void TestCounters() {
    // 引入性能统计命名空间。
    using namespace RoboGo::app::perf;
    const auto before = GetVideoCounter(RoboGo::video::VideoCounter::BadPackets);  // 读取操作前基线。
    AddVideoCounter(RoboGo::video::VideoCounter::BadPackets, 3);                  // 人为增加 3 个坏包计数。
    // 校验坏包计数按增量精确增加 3。
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::BadPackets) - before),
            3, "atomic bad-packet counter increments by delta");  // 只断言本次增量为 3。
    const auto decoded_before = GetVideoCounter(RoboGo::video::VideoCounter::DecodedFrames);  // 解码计数基线。
    RecordDecodedFrame(std::chrono::steady_clock::now() - std::chrono::milliseconds(12));     // 记录一帧，解码耗时约 12ms。
    // 校验解码事件每次只计数一次。
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::DecodedFrames) -
                                   decoded_before), 1, "decoded event increments once");  // 每次事件只增加 1。
    const auto displayed_before = GetVideoCounter(RoboGo::video::VideoCounter::DisplayedFrames);  // 显示计数基线。
    RecordDisplayedFrame(std::chrono::steady_clock::now() - std::chrono::milliseconds(8));       // 记录一帧显示及帧龄样本。
    // 校验显示事件每次只计数一次。
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::DisplayedFrames) -
                                   displayed_before), 1, "display event increments once");  // 显示事件恰好计数一次。
    const Metrics snapshot = Snapshot();  // 获取当前性能指标快照。
    // 校验快照未初始化速率不为负。
    Check(snapshot.decode_fps_1s >= 0.0 && snapshot.rx_mbps_5s >= 0.0,
          "snapshot exposes nonnegative rates");  // 速率不能为负或包含未初始化垃圾值。
    Check(snapshot.decode_latency_ms >= 0.0, "snapshot exposes decode latency");  // 解码延迟非负。
    Check(snapshot.frame_age_ms >= 0.0, "snapshot exposes display frame age");  // 帧龄非负。
    Check(snapshot.present_wait_ms >= 0.0, "snapshot exposes nonnegative present wait approximation");  // 呈现等待近似值非负。
}

/**
 * @brief 验证速率由 TickRates 每帧推进，而不是由 SnapshotAt 临时采样。
 * @note 时间点全部注入，并从当前时刻之后开始，避免与同进程内已有采样重叠。
 *       前 5 秒每 50ms 记 3 次渲染（约 60fps），最后 1 秒停止；第 6 秒时
 *       1s 窗口应归零，而 5s 窗口仍保留前 4 秒的流量。
 */
void TestPerfRateSampling() {
    // 引入性能统计命名空间。
    using namespace RoboGo::app::perf;
    // 使用与采样器一致的时钟类型。
    using Clock = std::chrono::steady_clock;
    constexpr auto kStep = std::chrono::milliseconds(50);  // 固定采样步长 50ms。
    constexpr int kTotalSteps = 120;                       // 共推进 6 秒。
    constexpr int kActiveSteps = 100;                      // 前 5 秒产生渲染事件，后 1 秒停止。

    // 留出 60 秒余量，确保首个注入时间晚于进程内可能存在的真实时钟采样。
    const auto t0 = Clock::now() + std::chrono::seconds(60);
    TickRates(t0);  // 建立速率采样基线。

    Metrics at_one_second;  // 保存第 1 秒快照供循环结束后断言。
    // 按 50ms 步长推进共 6 秒。
    for (int step = 1; step <= kTotalSteps; ++step) {
        // 前 5 秒模拟渲染流量。
        if (step <= kActiveSteps) {
            // 每个 50ms 步长 3 帧，对应约 60 次/秒。
            RecordRenderedFrame();  // 第 1 次渲染。
            RecordRenderedFrame();  // 第 2 次渲染。
            RecordRenderedFrame();  // 第 3 次渲染。
        }
        const auto now = t0 + kStep * step;  // 计算当前注入时间。
        TickRates(now);                      // 由主循环节拍推进窗口，而非快照时才采样。
        if (step == 20) at_one_second = SnapshotAt(now);  // 第 20 步即 1s 时保存只读快照。
    }

    // 校验活跃期 1s 渲染帧率约 60fps。
    Check(at_one_second.render_fps_1s > 50.0 && at_one_second.render_fps_1s < 70.0,
          "render counter produces positive 1s rate after baseline");  // 活跃期 1s 速率应约 60fps。

    const auto t6 = t0 + kStep * kTotalSteps;  // 第 6 秒评估点。
    const Metrics at_six_seconds = SnapshotAt(t6);  // 只读取，不推进采样。
    // 校验停止渲染后 1s 窗口归零。
    Check(at_six_seconds.render_fps_1s < 1e-6,
          "stopped render traffic leaves 1s window at zero");  // 最后 1 秒无渲染，短窗口归零。
    // 校验 5s 窗口保留早期流量且不同于 1s 窗口。
    Check(at_six_seconds.render_fps_5s > 40.0 && at_six_seconds.render_fps_5s < 55.0,
          "5s window retains earlier render traffic and differs from 1s window");  // 5s 窗口仍含前 4 秒流量，平均值约 48fps。

    // 快照必须只读：用一个很晚的时间点读取后，再读 t6，结果不能被上一次快照改变。
    const double expected_5s = at_six_seconds.render_fps_5s;  // 保存第一次读取的 5s 速率。
    (void)SnapshotAt(t6 + std::chrono::hours(1));              // 用超晚时间触发可能的窗口计算，但不得写回状态。
    const Metrics reread = SnapshotAt(t6);                     // 再按 t6 读取。
    // 校验两次快照读取结果一致（无副作用）。
    Check(std::abs(reread.render_fps_5s - expected_5s) < 1e-9,
          "SnapshotAt does not advance rate sampling");  // 两次结果必须一致，证明快照无副作用。

    // 给 EMA 足够样本收敛：整帧 10ms、主线程 CPU 2ms 时，两者差值应接近 8ms。
    for (int i = 0; i < 80; ++i) {
        RecordFrame(10.0);    // 输入整帧耗时样本 10ms。
        RecordMainCpu(2.0);   // 输入主线程 CPU 样本 2ms。
    }
    const Metrics timing = Snapshot();  // 读取 EMA 派生指标。
    // 校验收敛后 present_wait 近似为整帧耗时减主线程 CPU。
    Check(timing.present_wait_ms > 6.0,
          "present wait approximates frame EMA minus main-CPU EMA");  // 收敛后的差值应明显大于 6ms。
}

}  // namespace

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败。
 */
int main() {
    TestDetectionAndNals();  // codec 与 NAL 解析。
    TestSlidingRate();       // 滑动窗口边界与高频 Observe 回归。
    TestCounters();          // 原子计数和快照非负性。
    TestPerfRateSampling();  // TickRates 推进、窗口差异和快照只读。
    std::printf("video_stats: %d checks, %d failed\n", checks, failures);  // 输出统计。
    return failures == 0 ? 0 : 1;  // 任一失败返回非 0。
}
