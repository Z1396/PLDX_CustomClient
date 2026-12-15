// video_stats_test.cpp：视频 codec 探测、HEVC 参数集解析、滑动速率和累计计数的独立测试。
//
// 锁死的契约：按 NAL 头前缀/id 判定 codec 的规则、CodecMode 文本解析（含大小写与别名）、
// 随机访问点判定、参数集识别与提取不丢字节、SlidingRate 的窗口过期语义、
// 以及 perf_stats 计数器的增量语义、TickRates 的窗口推进和快照只读性。
// 失败意味着：切到错误解码器、丢弃关键帧，或面板速率读数与实际流量不一致。
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "app/perf_stats.hpp"
#include "video/video_stats.hpp"
#include "video/video_types.hpp"
namespace {

int checks = 0;
int failures = 0;

// 布尔断言：失败只打印不中断，一次运行看全所有回归点。
void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

// 整数断言：失败时同时打印期望与实际值。
void CheckEq(long long actual, long long expected, const char *what) {
    ++checks;
    if (actual != expected) {
        ++failures;
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected, actual);
    }
}

// 手工挑的最小 NAL 样本：只有 4 字节起始码 + NAL 头，足够驱动前缀判定，
// 但它们并不是可解码码流，不能拿去喂解码器。
const std::vector<std::uint8_t> kHevcVps{0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01};
const std::vector<std::uint8_t> kHevcSps{0, 0, 0, 1, 0x42, 0x01, 0x01, 0x60};
const std::vector<std::uint8_t> kHevcPps{0, 0, 0, 1, 0x44, 0x01, 0xc0, 0x4c};
const std::vector<std::uint8_t> kHevcIdr{0, 0, 0, 1, 0x28, 0x01, 0xaf, 0x09};
const std::vector<std::uint8_t> kH264Sps{0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e};
const std::vector<std::uint8_t> kH264Idr{0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00};
const std::vector<std::uint8_t> kJpeg{0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F'};

// 把若干 NAL 段拼成一条码流，用来模拟“参数集 + IDR”这种真实 Annex-B 排列。
std::vector<std::uint8_t> Concat(std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> result;
    for (const auto &part : parts) result.insert(result.end(), part.begin(), part.end());
    return result;
}

/**
 * @brief 验证 codec 探测、模式解析、随机访问点与参数集识别/提取。
 * @note 断言重点是“未知输入必须返回 Unknown 而不是猜一个”：猜错会让后续解码器选择错误，
 *       表现为黑屏且没有明显报错。参数集提取还要求一字节不丢，否则注入解码器后仍无法解码。
 */
void TestDetectionAndNals() {
    using namespace RoboGo::video;
    Check(DetectCodec(kHevcVps) == VideoCodec::Hevc, "detect HEVC VPS");
    Check(DetectCodec(kHevcIdr) == VideoCodec::Hevc, "detect HEVC IDR");
    Check(DetectCodec(kH264Sps) == VideoCodec::H264, "detect H264 SPS");
    Check(DetectCodec(kH264Idr) == VideoCodec::H264, "detect H264 IDR");
    Check(DetectCodec(kJpeg) == VideoCodec::Jpeg, "detect JPEG magic");
    const std::vector<std::uint8_t> unknown_bytes{0x12, 0x34, 0x56, 0x78};
    const std::vector<std::uint8_t> empty_bytes;
    Check(DetectCodec(unknown_bytes) == VideoCodec::Unknown, "unknown bytes stay unknown");
    Check(DetectCodec(empty_bytes) == VideoCodec::Unknown, "empty bytes stay unknown");

    CodecMode mode = CodecMode::Auto;
    Check(ParseCodecMode("hevc", mode) && mode == CodecMode::Hevc, "parse hevc");
    Check(ParseCodecMode("H.264", mode) && mode == CodecMode::H264, "parse H.264");
    Check(ParseCodecMode("mjpeg", mode) && mode == CodecMode::Jpeg, "parse mjpeg");
    Check(ParseCodecMode("AUTO", mode) && mode == CodecMode::Auto, "parse AUTO");
    Check(!ParseCodecMode("vp9", mode), "reject unsupported mode");

    Check(IsRandomAccessPoint(kHevcIdr, VideoCodec::Hevc), "HEVC IDR is random access");
    Check(!IsRandomAccessPoint(kHevcVps, VideoCodec::H264), "wrong codec no random access");
    Check(IsRandomAccessPoint(kH264Idr, VideoCodec::H264), "H264 IDR is random access");
    Check(IsRandomAccessPoint(kJpeg, VideoCodec::Jpeg), "JPEG is random access");

    const auto params = Concat({kHevcVps, kHevcSps, kHevcPps});
    bool vps = false, sps = false, pps = false;
    Check(ContainsHevcParameterSets(params, &vps, &sps, &pps), "contains HEVC params");
    Check(vps && sps && pps, "all VPS/SPS/PPS flags");
    const auto extracted = ExtractHevcParameterSets(params);
    Check(extracted == params, "extract retains all parameter NAL bytes");
    Check(!ContainsHevcParameterSets(kHevcIdr), "IDR is not a parameter set");
}

/**
 * @brief 验证滑动速率在“有新流量 / 停止 / 空闲超过窗口 / 恢复”四种情况下的读数。
 * @note 时间点全部注入，读数不依赖真实时间。关键语义：首次 Observe 只建立基线（前后两点
 *       差值即速率）；窗口内无新样本时短窗口先归零，长窗口仍保留历史贡献；Reset 后归零。
 */
void TestSlidingRate() {
    using RoboGo::video::SlidingRate;
    using Clock = SlidingRate::Clock;
    SlidingRate rate;
    const auto t0 = Clock::time_point{} + std::chrono::seconds(1000);
    const auto t1 = t0 + std::chrono::seconds(1);

    rate.Observe(0, t0);
    rate.Observe(100, t1);
    Check(std::abs(rate.Rate(t1, 1.0) - 100.0) < 1e-6, "1s rate initial interval");
    Check(std::abs(rate.Rate(t1, 5.0) - 100.0) < 1e-6, "5s rate initial interval");

    const auto t2 = t0 + std::chrono::seconds(2);
    rate.Observe(100, t2);
    Check(rate.Rate(t2, 1.0) < 1e-6, "stopped traffic 1s rate falls to zero");
    Check(std::abs(rate.Rate(t2, 5.0) - 50.0) < 1e-6, "5s average retains earlier bytes");

    const auto t6 = t0 + std::chrono::seconds(6);
    rate.Observe(100, t6);
    Check(rate.Rate(t6, 1.0) < 1e-6, "after idle 1s still zero");
    Check(rate.Rate(t6, 5.0) < 1e-6, "after idle 5s expires");

    const auto t7 = t0 + std::chrono::seconds(7);
    rate.Observe(300, t7);
    Check(std::abs(rate.Rate(t7, 1.0) - 200.0) < 1e-6, "recovery reflected in 1s rate");
    Check(rate.Rate(t7, 5.0) > 20.0, "recovery reflected in 5s rate");

    // 回归：主循环约 60fps，若每次 Observe 都把最新点时间刷新为 now，
    // 采样点永远达不到 50ms，1s/5s 会错误相同且严重偏高。
    SlidingRate per_frame;
    const auto frame_t0 = t0 + std::chrono::seconds(10);
    per_frame.Observe(0, frame_t0);
    std::uint64_t frames = 0;
    for (int frame = 1; frame <= 300; ++frame) {
        ++frames;
        per_frame.Observe(frames, frame_t0 + std::chrono::milliseconds(frame * 16));
    }
    const auto frame_t5 = frame_t0 + std::chrono::milliseconds(4800);
    const double one_second = per_frame.Rate(frame_t5, 1.0);
    const double five_seconds = per_frame.Rate(frame_t5, 5.0);
    Check(one_second > 55.0 && one_second < 67.0,
          "per-frame Observe keeps a real 1s window");
    Check(five_seconds > 55.0 && five_seconds < 67.0,
          "per-frame Observe keeps a real 5s window");

    rate.Reset();
    Check(rate.Rate(t7, 1.0) == 0.0, "reset clears rate");
}

/**
 * @brief 验证 perf_stats 的计数器与快照基本契约。
 * @note 计数器用“增量”断言而非绝对值：全局原子量在同一进程内可能已被其他用例累加。
 *       快照只断言非负性，避免把速率/延迟的具体数值写死成易碎断言。
 */
void TestCounters() {
    using namespace RoboGo::app::perf;
    const auto before = GetVideoCounter(RoboGo::video::VideoCounter::BadPackets);
    AddVideoCounter(RoboGo::video::VideoCounter::BadPackets, 3);
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::BadPackets) - before),
            3, "atomic bad-packet counter increments by delta");
    const auto decoded_before = GetVideoCounter(RoboGo::video::VideoCounter::DecodedFrames);
    RecordDecodedFrame(std::chrono::steady_clock::now() - std::chrono::milliseconds(12));
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::DecodedFrames) -
                                   decoded_before), 1, "decoded event increments once");
    const auto displayed_before = GetVideoCounter(RoboGo::video::VideoCounter::DisplayedFrames);
    RecordDisplayedFrame(std::chrono::steady_clock::now() - std::chrono::milliseconds(8));
    CheckEq(static_cast<long long>(GetVideoCounter(RoboGo::video::VideoCounter::DisplayedFrames) -
                                   displayed_before), 1, "display event increments once");
    const Metrics snapshot = Snapshot();
    Check(snapshot.decode_fps_1s >= 0.0 && snapshot.rx_mbps_5s >= 0.0,
          "snapshot exposes nonnegative rates");
    Check(snapshot.decode_latency_ms >= 0.0, "snapshot exposes decode latency");
    Check(snapshot.frame_age_ms >= 0.0, "snapshot exposes display frame age");
    Check(snapshot.present_wait_ms >= 0.0, "snapshot exposes nonnegative present wait approximation");
}

/**
 * @brief 验证速率由 TickRates 每帧推进，而不是由 SnapshotAt 临时采样。
 * @note 时间点全部注入，并从当前时刻之后开始，避免与同进程内已有采样重叠。
 *       前 5 秒每 50ms 记 3 次渲染（约 60fps），最后 1 秒停止；第 6 秒时
 *       1s 窗口应归零，而 5s 窗口仍保留前 4 秒的流量。
 */
void TestPerfRateSampling() {
    using namespace RoboGo::app::perf;
    using Clock = std::chrono::steady_clock;
    constexpr auto kStep = std::chrono::milliseconds(50);
    constexpr int kTotalSteps = 120;
    constexpr int kActiveSteps = 100;

    // 留出 60 秒余量，确保首个注入时间晚于进程内可能存在的真实时钟采样。
    const auto t0 = Clock::now() + std::chrono::seconds(60);
    TickRates(t0);

    Metrics at_one_second;
    for (int step = 1; step <= kTotalSteps; ++step) {
        if (step <= kActiveSteps) {
            // 每个 50ms 步长 3 帧，对应约 60 次/秒。
            RecordRenderedFrame();
            RecordRenderedFrame();
            RecordRenderedFrame();
        }
        const auto now = t0 + kStep * step;
        TickRates(now);
        if (step == 20) at_one_second = SnapshotAt(now);
    }

    Check(at_one_second.render_fps_1s > 50.0 && at_one_second.render_fps_1s < 70.0,
          "render counter produces positive 1s rate after baseline");

    const auto t6 = t0 + kStep * kTotalSteps;
    const Metrics at_six_seconds = SnapshotAt(t6);
    Check(at_six_seconds.render_fps_1s < 1e-6,
          "stopped render traffic leaves 1s window at zero");
    Check(at_six_seconds.render_fps_5s > 40.0 && at_six_seconds.render_fps_5s < 55.0,
          "5s window retains earlier render traffic and differs from 1s window");

    // 快照必须只读：用一个很晚的时间点读取后，再读 t6，结果不能被上一次快照改变。
    const double expected_5s = at_six_seconds.render_fps_5s;
    (void)SnapshotAt(t6 + std::chrono::hours(1));
    const Metrics reread = SnapshotAt(t6);
    Check(std::abs(reread.render_fps_5s - expected_5s) < 1e-9,
          "SnapshotAt does not advance rate sampling");

    // 给 EMA 足够样本收敛：整帧 10ms、主线程 CPU 2ms 时，两者差值应接近 8ms。
    for (int i = 0; i < 80; ++i) {
        RecordFrame(10.0);
        RecordMainCpu(2.0);
    }
    const Metrics timing = Snapshot();
    Check(timing.present_wait_ms > 6.0,
          "present wait approximates frame EMA minus main-CPU EMA");
}

}  // namespace

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败。
 */
int main() {
    TestDetectionAndNals();
    TestSlidingRate();
    TestCounters();
    TestPerfRateSampling();
    std::printf("video_stats: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
