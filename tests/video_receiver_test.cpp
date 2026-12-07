// UDP 分片重组计数、参数集资源和 FFmpeg 解码器能力的独立测试。
#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "app/perf_stats.hpp"
#include "embedded_hevc_param_sets_2026.h"
#include "video/video_decoder.hpp"
#include "video/video_shards_manager.hpp"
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

using Bytes = std::vector<std::uint8_t>;

Bytes MakePacket(const std::uint16_t frame, const std::uint16_t shard,
                 const std::uint32_t total, const Bytes &payload) {
    Bytes packet(8 + payload.size(), 0);
    const std::uint16_t frame_be = htons(frame);
    const std::uint16_t shard_be = htons(shard);
    const std::uint32_t total_be = htonl(total);
    std::memcpy(packet.data(), &frame_be, 2);
    std::memcpy(packet.data() + 2, &shard_be, 2);
    std::memcpy(packet.data() + 4, &total_be, 4);
    std::memcpy(packet.data() + 8, payload.data(), payload.size());
    return packet;
}

struct Harness {
    RoboGo::video::VideoShardsManager manager;
    std::vector<Bytes> frames;
    std::vector<RoboGo::video::VideoShardsManager::TimePoint> times;

    explicit Harness() {
        manager.set_timed_frame_callback(
            [this](const Bytes &frame, RoboGo::video::VideoShardsManager::TimePoint at) {
                frames.push_back(frame);
                times.push_back(at);
            });
    }

    void Send(const Bytes &packet) {
        manager.on_receive_shard(packet.data(), packet.size());
        Check(manager.handle_once(), "handle_once returns true without wake");
    }
};

std::uint64_t Counter(RoboGo::video::VideoCounter counter) {
    return RoboGo::app::perf::GetVideoCounter(counter);
}

void TestReassemblyCounters() {
    using RoboGo::video::VideoCounter;
    Harness h;
    const Bytes part0{0x00, 0x00, 0x00, 0x01, 0x40};
    const Bytes part1{0x01, 0x0c, 0x01, 0xff};
    const std::uint32_t total = static_cast<std::uint32_t>(part0.size() + part1.size());

    const auto packets_before = Counter(VideoCounter::Packets);
    const auto bytes_before = Counter(VideoCounter::Bytes);
    h.Send(MakePacket(10, 0, total, part0));
    Check(h.frames.empty(), "first shard does not complete frame");
    h.Send(MakePacket(10, 0, total, part0));
    CheckEq(static_cast<long long>(Counter(VideoCounter::DuplicateShards)),
            1, "duplicate shard counted");
    h.Send(MakePacket(10, 1, total, part1));
    CheckEq(static_cast<long long>(h.frames.size()), 1, "frame completed after all shards");
    Check(h.frames[0] == Bytes({0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff}),
          "shards concatenated in index order");
    CheckEq(static_cast<long long>(Counter(VideoCounter::CompleteFrames)),
            1, "complete frame counted");
    CheckEq(static_cast<long long>(Counter(VideoCounter::Packets) - packets_before),
            3, "all valid datagrams counted including duplicate");
    const std::uint64_t expected_bytes = 2 * (8 + part0.size()) + (8 + part1.size());
    CheckEq(static_cast<long long>(Counter(VideoCounter::Bytes) - bytes_before),
            static_cast<long long>(expected_bytes), "byte counter matches datagram sizes");
    Check(!h.times.empty(), "completion timestamp supplied");

    const Bytes next{0xaa, 0xbb};
    h.Send(MakePacket(12, 0, 2, next));
    CheckEq(static_cast<long long>(Counter(VideoCounter::FrameGaps)), 1,
            "one missing frame counted as gap");

    h.manager.on_receive_shard(nullptr, 4);
    CheckEq(static_cast<long long>(Counter(VideoCounter::BadPackets)), 1,
            "null/zero packet bad count");
    Bytes short_packet(7, 0);
    h.Send(short_packet);
    Bytes invalid_length = MakePacket(13, 0, 0, next);
    h.Send(invalid_length);
    Check(Counter(VideoCounter::BadPackets) >= 3, "short and zero-length packets bad count");

    // 未完成帧被新的超出窗口帧挤出时计为 abandoned。
    h.Send(MakePacket(100, 0, 8, Bytes{1, 2, 3}));
    h.Send(MakePacket(101, 0, 2, next));
    CheckEq(static_cast<long long>(h.manager.pending_frame_count()), 1,
            "incomplete frame remains inside reorder window");
    h.Send(MakePacket(140, 0, 2, next));
    Check(Counter(VideoCounter::AbandonedFrames) >= 1, "stale incomplete frame abandoned");

    h.manager.reset();
    CheckEq(static_cast<long long>(h.manager.queue_depth()), 0, "reset drains packet queue");
    h.manager.wake();
    Check(!h.manager.handle_once(), "wake sentinel stops handler");
}

void TestWrappedFrameId() {
    Harness h;
    const auto gaps_before = Counter(RoboGo::video::VideoCounter::FrameGaps);
    const Bytes payload{0x99};
    h.Send(MakePacket(65534, 0, 1, payload));
    h.Send(MakePacket(65535, 0, 1, payload));
    h.Send(MakePacket(0, 0, 1, payload));
    h.Send(MakePacket(1, 0, 1, payload));
    CheckEq(static_cast<long long>(h.frames.size()), 4, "16-bit frame ID wrap still reassembles");
    CheckEq(static_cast<long long>(Counter(RoboGo::video::VideoCounter::FrameGaps) - gaps_before),
            0, "wrap does not create frame gap");
    h.manager.wake();
    Check(!h.manager.handle_once(), "wake after wrap test");
}

void TestEmbeddedParamSets() {
    using namespace RoboGo::video;
    const std::span<const std::uint8_t> data(embedded_hevc_param_sets_2026_data,
                                             embedded_hevc_param_sets_2026_data_len);
    CheckEq(static_cast<long long>(embedded_hevc_param_sets_2026_data_len), 94,
            "embedded param sets exact 94 bytes");
    bool vps = false, sps = false, pps = false;
    Check(ContainsHevcParameterSets(data, &vps, &sps, &pps), "embedded HEVC NALs recognized");
    Check(vps && sps && pps, "embedded vector has VPS/SPS/PPS");
    Check(ExtractHevcParameterSets(data).size() == data.size(),
          "all embedded bytes are parameter NALs");
}

void TestDecoderCapabilities() {
    using namespace RoboGo::video;
    for (const auto codec : {VideoCodec::Hevc, VideoCodec::H264, VideoCodec::Jpeg}) {
        std::string detail;
        const bool compiled = VideoDecoder::IsCodecCompiled(codec, &detail);
        std::printf("CAPABILITY %s=%s %s\n", ToString(codec), compiled ? "yes" : "no",
                    compiled ? "" : detail.c_str());
        if (codec == VideoCodec::Hevc) {
            Check(compiled, "current FFmpeg must provide HEVC decoder/parser");
        }
        // H264/JPEG 不做硬性 pass/fail：裁剪静态库可能未包含；结果由 CTest 日志如实列出。
    }

    VideoDecoderConfig config;
    config.codec_mode = CodecMode::Hevc;
    config.use_builtin_hevc_param_sets = false;
    int frames = 0;
    VideoDecoder decoder([&frames](const AVFrame *, std::chrono::steady_clock::time_point) { ++frames; },
                         config);
    Check(decoder.is_available(), "HEVC decoder opens without param sets");
    Check(decoder.codec() == VideoCodec::Hevc, "fixed HEVC mode selected");
    Check(decoder.active_extradata().empty(), "disabled switch means no injected extradata");
    Check(decoder.Reset(), "decoder/parser reset with injectable configuration");
    Check(decoder.active_extradata().empty(), "rebuild respects disabled switch");

    config.use_builtin_hevc_param_sets = true;
    VideoDecoder with_params([](const AVFrame *, std::chrono::steady_clock::time_point) {}, config);
    Check(with_params.is_available(), "HEVC decoder opens with embedded extradata");
    CheckEq(static_cast<long long>(with_params.active_extradata().size()), 94,
            "avcodec_open2 context receives exact 94-byte extradata");
    Check(with_params.active_extradata() ==
              Bytes(embedded_hevc_param_sets_2026_data,
                    embedded_hevc_param_sets_2026_data + embedded_hevc_param_sets_2026_data_len),
          "active extradata equals embedded VPS/SPS/PPS");

    const Bytes external{0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01,
                         0, 0, 0, 1, 0x42, 0x01, 0x01, 0x60,
                         0, 0, 0, 1, 0x44, 0x01, 0xc0, 0x4c};
    const std::string external_path =
        (std::filesystem::temp_directory_path() / "robogo-test-hevc-params.h265").string();
    {
        std::ofstream out(external_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(external.data()),
                  static_cast<std::streamsize>(external.size()));
    }
    config.hevc_param_sets_file = external_path;
    VideoDecoder external_decoder([](const AVFrame *, std::chrono::steady_clock::time_point) {},
                                  config);
    Check(external_decoder.is_available(), "external param file opens");
    Check(external_decoder.active_extradata() == external,
          "external file overrides built-in extradata");

    const std::string invalid_path =
        (std::filesystem::temp_directory_path() / "robogo-definitely-missing-hevc-params.h265").string();
    std::vector<std::uint8_t> ignored;
    std::string error;
    Check(!VideoDecoder::ReadHevcParamSetsFile(invalid_path, ignored, error) && !error.empty(),
          "missing external param set file is an explicit error");
}

}  // namespace

int main() {
    TestReassemblyCounters();
    TestWrappedFrameId();
    TestEmbeddedParamSets();
    TestDecoderCapabilities();
    std::printf("video_receiver: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
