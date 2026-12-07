// 视频 codec 探测、HEVC 参数集解析、滑动速率和累计计数的独立测试。
#include <cstdio>
#include <vector>

#include "app/perf_stats.hpp"
#include "video/video_stats.hpp"
#include "video/video_types.hpp"
namespace {

int checks = 0;
int failures = 0;

void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

void CheckEq(long long actual, long long expected, const char *what) {
    ++checks;
    if (actual != expected) {
        ++failures;
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected, actual);
    }
}

const std::vector<std::uint8_t> kHevcVps{0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01};
const std::vector<std::uint8_t> kHevcSps{0, 0, 0, 1, 0x42, 0x01, 0x01, 0x60};
const std::vector<std::uint8_t> kHevcPps{0, 0, 0, 1, 0x44, 0x01, 0xc0, 0x4c};
const std::vector<std::uint8_t> kHevcIdr{0, 0, 0, 1, 0x28, 0x01, 0xaf, 0x09};
const std::vector<std::uint8_t> kH264Sps{0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e};
const std::vector<std::uint8_t> kH264Idr{0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00};
const std::vector<std::uint8_t> kJpeg{0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F'};

std::vector<std::uint8_t> Concat(std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> result;
    for (const auto &part : parts) result.insert(result.end(), part.begin(), part.end());
    return result;
}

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

    rate.Reset();
    Check(rate.Rate(t7, 1.0) == 0.0, "reset clears rate");
}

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
    const Metrics snapshot = Snapshot();
    Check(snapshot.decode_fps_1s >= 0.0 && snapshot.rx_mbps_5s >= 0.0,
          "snapshot exposes nonnegative rates");
    Check(snapshot.decode_latency_ms >= 0.0, "snapshot exposes decode latency");
}

}  // namespace

int main() {
    TestDetectionAndNals();
    TestSlidingRate();
    TestCounters();
    std::printf("video_stats: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
