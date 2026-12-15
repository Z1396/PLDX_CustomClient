// video_receiver_test.cpp：UDP 分片重组计数、参数集资源和 FFmpeg 解码器能力的独立测试。
//
// 锁死的契约：8 字节分片头的大端布局、按分片索引拼接、16bit 帧号回绕不产生 gap、
// 各类异常包只累加对应计数器、内嵌 HEVC 参数集恰好 94 字节、池化/大分片两条分配路径、
// libyuv ABGR 在小端平台的内存序（直接决定 Vulkan 纹理颜色是否正确）。
// 失败意味着：线上分片解析或渲染颜色链路的静默回归——面板数字看着正常但画面/统计已经错了。
#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "app/perf_stats.hpp"
#include "embedded_hevc_param_sets_2026.h"
#include "ui/video_uv.hpp"
#include "video/video_decoder.hpp"
#include "video/video_shards_manager.hpp"
// 验证 ABGR 在小端平台的内存字节序
#include <libyuv.h>
namespace {

// 单进程内的断言计数：本文件是独立可执行，不与其他测试共享状态。
int checks = 0;
int failures = 0;

// 布尔断言：失败只打印不中断，保证一次运行能看到全部回归点。
void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

// 整数断言：统一收窄成 long long，失败时同时打印期望与实际，便于一次定位偏移量。
void CheckEq(long long actual, long long expected, const char *what) {
    ++checks;
    if (actual != expected) {
        ++failures;
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected, actual);
    }
}

using Bytes = std::vector<std::uint8_t>;

/**
 * @brief 构造一个符合线上格式的 UDP 分片包。
 * @param frame 16bit 帧号；@param shard 分片索引；@param total 整帧总字节数。
 * @param payload 分片负载。
 * @return 8 字节头（frame/shard 大端 uint16，total 大端 uint32）后接 payload。
 * @note 这个布局就是协议契约本身：改线上格式必须同时改这里，否则测试会先红。
 */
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

// 测试夹具：管理一个真实 VideoShardsManager，并把重组完成的帧与时间戳收集起来。
// 全程单线程（入队 -> handle_once 在同一线程），因此不需要同步原语。
struct Harness {
    RoboGo::video::VideoShardsManager manager;
    std::vector<Bytes> frames;
    std::vector<RoboGo::video::VideoShardsManager::TimePoint> times;

    // 注册完成回调：把结果存进成员，供用例直接断言。
    explicit Harness() {
        manager.set_timed_frame_callback(
            [this](const Bytes &frame, RoboGo::video::VideoShardsManager::TimePoint at) {
                frames.push_back(frame);
                times.push_back(at);
            });
    }

    // 投递一个数据报并立刻处理一次；handle_once 返回 false 说明被 wake 哨兵打断，
    // 那意味着前面的包没有真正被处理，所以这里直接断言它必须返回 true。
    void Send(const Bytes &packet) {
        manager.on_receive_shard(packet.data(), packet.size());
        Check(manager.handle_once(), "handle_once returns true without wake");
    }
};

// 读取全局视频计数器（perf_stats 里的进程级原子量），用例内部用差值断言增量。
std::uint64_t Counter(RoboGo::video::VideoCounter counter) {
    return RoboGo::app::perf::GetVideoCounter(counter);
}

/**
 * @brief 覆盖正常重组与各类异常计入项。
 * @note 断言重点是“每个异常都有专属计数器且互不串味”：重复分片计入 DuplicateShards
 *       （但它仍是合法数据报，同时计入 Packets/Bytes，见后面的 3 个包断言），
 *       帧号跨越计入 FrameGaps，坏包计入 BadPackets，未完成帧被挤出重排窗口时计入 AbandonedFrames。
 *       reset() 后队列必须排空，wake() 必须让 handle_once 返回 false（哨兵语义）。
 */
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

/**
 * @brief 16bit 帧号从 65535 回绕到 0 时仍应连续重组且不产生 gap。
 * @note 这是最容易写错的一处：帧号比较必须用无符号回绕语义，不能直接做整数相减。
 */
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

/**
 * @brief 校验内嵌 HEVC 参数集资源本身（VPS/SPS/PPS）。
 * @note 长度锁死为 94 字节：这份内嵌资源一旦被重新导出/替换，这里先失败，
 *       而不是等到真机解码时才表现为“首帧黑屏”。
 */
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

/**
 * @brief 解码器能力探测与参数集注入路径。
 * @note HEVC 是硬性门禁：当前 FFmpeg 必须提供 HEVC 解码/解析器，否则整条视频链路不可用。
 *       同时验证“关闭内嵌参数集”与“外部参数集文件覆盖内嵌”两种配置真实生效，
 *       以及参数集文件缺失时必须报显式错误（不能静默回退到内嵌，否则很难排查）。
 */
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

/**
 * @brief 分片缓冲池的命中/未命中计数。
 * @note 首帧必须发生未命中（新建固定块），后续帧应命中复用；两者同时断言，
 *       才能证明“池确实在复用”而不是碰巧数字对得上。
 */
void TestPacketPoolCounters() {
    using RoboGo::video::VideoCounter;
    const std::uint64_t hits_before = Counter(VideoCounter::PoolHits);
    const std::uint64_t misses_before = Counter(VideoCounter::PoolMisses);
    Harness h;
    for (int frame = 1; frame <= 2; ++frame) {
        const Bytes part0(100, 0x11);
        const Bytes part1(100, 0x22);
        h.Send(MakePacket(static_cast<std::uint16_t>(frame), 0, 200, part0));
        h.Send(MakePacket(static_cast<std::uint16_t>(frame), 1, 200, part1));
    }
    CheckEq(static_cast<long long>(h.frames.size()), 2, "pool test produces two frames");
    const std::uint64_t misses = Counter(VideoCounter::PoolMisses) - misses_before;
    const std::uint64_t hits = Counter(VideoCounter::PoolHits) - hits_before;
    Check(misses >= 2, "first frame allocates pool blocks");
    Check(hits >= 2, "second frame reuses pooled blocks");
}

/**
 * @brief 验证大分片（走独立分配路径）的重组内容与计数。
 * @note 断言 LargePacketAllocations 至少增加 2 次：若被错误塞进固定块池，这里会失败。
 */
void TestLargeShardBuffer() {
    using RoboGo::video::VideoCounter;
    const std::uint64_t large_before = Counter(VideoCounter::LargePacketAllocations);
    // 超过固定块大小（2KB）的分片走独立分配路径，验证重组内容与长度仍然正确。
    Harness h;
    Bytes part0(3000, 0xAA);
    Bytes part1(3000, 0xBB);
    const std::uint32_t total = static_cast<std::uint32_t>(part0.size() + part1.size());
    h.Send(MakePacket(1, 0, total, part0));
    h.Send(MakePacket(1, 1, total, part1));
    CheckEq(static_cast<long long>(h.frames.size()), 1, "large shards produce one frame");
    Check(Counter(VideoCounter::LargePacketAllocations) >= large_before + 2,
          "large shards use independent allocations");
    if (h.frames.size() == 1) {
        Bytes expected = part0;
        expected.insert(expected.end(), part1.begin(), part1.end());
        Check(h.frames[0] == expected, "large shards reassemble in order");
    }
}

/**
 * @brief 校验 libyuv 输出的 ABGR 在小端平台的内存字节序。
 * @note 这条断言直接决定画面颜色：若内存序变成 BGRA，红色会显示成蓝色，
 *       而 Vulkan 纹理格式一旦配错很难从现象反推原因，所以必须在这一层锁死。
 */
void TestLibyuvAbgrOrder() {
    // BT.601 limited-range 红色：Y=76, U=85, V=255。
    // I420ToABGR 在小端平台应按 R,G,B,A 写入内存，才能直接作为 Vulkan R8G8B8A8 纹理。
    const std::uint8_t y[4] = {76, 76, 76, 76};
    const std::uint8_t u[1] = {85};
    const std::uint8_t v[1] = {255};
    std::uint8_t abgr[16] = {};
    Check(libyuv::I420ToABGR(y, 2, u, 1, v, 1, abgr, 8, 2, 2) == 0,
          "libyuv I420ToABGR succeeds");
    Check(abgr[0] > 200 && abgr[1] < 50 && abgr[2] < 50 && abgr[3] == 255,
          "libyuv ABGR memory order is RGBA");
}

/**
 * @brief 校验 UV 翻转工具的开关语义。
 * @note 除首尾对调外，重点是“翻转两次等价于没翻”：I 键来回切换不能累积偏移，
 *       否则反复按几次画面就会漂出可视区域。
 */
void TestVideoUvFlip() {
    using RoboGo::ui::FlipUv180;

    // 关闭翻转：UV 必须原样返回。
    ImVec2 uv0(0.12f, 0.34f);
    ImVec2 uv1(0.56f, 0.78f);
    FlipUv180(false, uv0, uv1);
    Check(uv0.x == 0.12f && uv0.y == 0.34f, "uv flip disabled keeps uv0");
    Check(uv1.x == 0.56f && uv1.y == 0.78f, "uv flip disabled keeps uv1");

    // 开启翻转：左上/右下坐标首尾对调，等价于画面旋转 180°。
    FlipUv180(true, uv0, uv1);
    Check(uv0.x == 0.56f && uv0.y == 0.78f, "uv flip swaps uv0");
    Check(uv1.x == 0.12f && uv1.y == 0.34f, "uv flip swaps uv1");

    // 全幅 UV 翻转后仍覆盖全幅，只是两端对调。
    ImVec2 full0(0.0f, 0.0f);
    ImVec2 full1(1.0f, 1.0f);
    FlipUv180(true, full0, full1);
    Check(full0.x == 1.0f && full0.y == 1.0f && full1.x == 0.0f && full1.y == 0.0f,
          "uv flip maps full frame to itself");

    // 连续翻转两次应还原，保证 I 键来回切换不累积偏移。
    FlipUv180(true, full0, full1);
    Check(full0.x == 0.0f && full0.y == 0.0f && full1.x == 1.0f && full1.y == 1.0f,
          "uv flip twice restores original");
}

}  // namespace

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败（CTest 据此判定）。
 */
int main() {
    TestReassemblyCounters();
    TestWrappedFrameId();
    TestEmbeddedParamSets();
    TestDecoderCapabilities();
    TestPacketPoolCounters();
    TestLargeShardBuffer();
    TestLibyuvAbgrOrder();
    TestVideoUvFlip();
    std::printf("video_receiver: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
