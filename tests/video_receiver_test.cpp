// video_receiver_test.cpp：UDP 分片重组计数、参数集资源和 FFmpeg 解码器能力的独立测试。
//
// 测试策略：按线上格式手工构造数据报，通过 Harness 同步驱动 handle_once，避免真实 UDP；
// 用进程计数器差值验证正常/重复/gap/坏包/abandoned/缓冲池路径；直接检查内嵌和外部
// HEVC 参数集；按当前 FFmpeg 实际能力打开解码器；大分片验证独立分配；最后检查
// libyuv 输出内存序和 UV 翻转幂等性。外部参数文件使用系统临时目录中的固定文件名，
// 下次运行会截断重写；本测试不主动删除它（既有清理行为，此处仅记录）。
//
// 锁死的契约：8 字节分片头的大端布局、按分片索引拼接、16bit 帧号回绕不产生 gap、
// 各类异常包只累加对应计数器、内嵌 HEVC 参数集恰好 94 字节、池化/大分片两条分配路径、
// libyuv ABGR 在小端平台的内存序（直接决定 Vulkan 纹理颜色是否正确）。
// 失败意味着：线上分片解析或渲染颜色链路的静默回归——面板数字看着正常但画面/统计已经错了。
#include <arpa/inet.h>  // htons/htonl：构造大端网络字节序分片头。
#include <cstdio>       // 断言、能力日志和统计输出。
#include <cstring>      // memcpy：把头部和负载写入数据报。
#include <fstream>      // 写外部 HEVC 参数集临时文件。
#include <iterator>     // 迭代器范围构造。
#include <vector>       // 数据报、帧和参数字节缓冲。

#include "app/perf_stats.hpp"  // 读取视频计数器。
#include "embedded_hevc_param_sets_2026.h"  // 被测内嵌 VPS/SPS/PPS 资源。
#include "ui/video_uv.hpp"     // 被测 UV 坐标翻转工具。
#include "video/video_decoder.hpp"  // 被测 FFmpeg 解码器配置、能力和 extradata。
#include "video/video_shards_manager.hpp"  // 被测 UDP 分片管理器。
// 验证 ABGR 在小端平台的内存字节序
#include <libyuv.h>  // I420ToABGR 颜色转换。
namespace {

// 单进程内的断言计数：本文件是独立可执行，不与其他测试共享状态。
int checks = 0;
// 失败计数。
int failures = 0;

// 布尔断言：失败只打印不中断，保证一次运行看到全部回归点。
void Check(bool condition, const char *what) {
    ++checks;  // 累计断言。
    // 条件不成立时累计失败并输出检查点。
    if (!condition) {
        ++failures;                     // 失败数加一。
        std::printf("FAIL %s\n", what);  // 输出失败检查点。
    }
}

// 整数断言：统一收窄成 long long，失败时同时打印期望与实际，便于一次定位偏移量。
void CheckEq(long long actual, long long expected, const char *what) {
    ++checks;  // 累计断言。
    // 数值不等时累计失败并打印期望与实际。
    if (actual != expected) {
        ++failures;  // 记录失败。
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected, actual);  // 打印期望和实际。
    }
}

using Bytes = std::vector<std::uint8_t>;  // 数据报、完整帧和参数集的统一字节容器。

/**
 * @brief 构造一个符合线上格式的 UDP 分片包。
 * @param frame 16bit 帧号；@param shard 分片索引；@param total 整帧总字节数。
 * @param payload 分片负载。
 * @return 8 字节头（frame/shard 大端 uint16，total 大端 uint32）后接 payload。
 * @note 这个布局就是协议契约本身：改线上格式必须同时改这里，否则测试会先红。
 */
Bytes MakePacket(const std::uint16_t frame, const std::uint16_t shard,
                 // 参数续行：总分片数与分片负载。
                 const std::uint32_t total, const Bytes &payload) {
    Bytes packet(8 + payload.size(), 0);  // 头 8 字节加分片数据，头部先清零。
    const std::uint16_t frame_be = htons(frame);  // 帧号转网络大端。
    const std::uint16_t shard_be = htons(shard);  // 分片索引转网络大端。
    const std::uint32_t total_be = htonl(total);  // 整帧长度转网络大端。
    std::memcpy(packet.data(), &frame_be, 2);       // 偏移 0..1：帧号。
    std::memcpy(packet.data() + 2, &shard_be, 2);   // 偏移 2..3：分片索引。
    std::memcpy(packet.data() + 4, &total_be, 4);   // 偏移 4..7：整帧总长度。
    std::memcpy(packet.data() + 8, payload.data(), payload.size());  // 偏移 8 起复制负载。
    return packet;  // 返回完整数据报。
}

// 测试夹具：管理一个真实 VideoShardsManager，并把重组完成的帧与时间戳收集起来。
// 全程单线程（入队 -> handle_once 在同一线程），因此不需要同步原语。
struct Harness {
    RoboGo::video::VideoShardsManager manager;  // 被测分片管理器。
    std::vector<Bytes> frames;                  // 按完成顺序保存重组帧。
    std::vector<RoboGo::video::VideoShardsManager::TimePoint> times;  // 保存每帧完成时间戳。

    // 注册完成回调：把结果存进成员，供用例直接断言。
    explicit Harness() {
        // 注册分片完成回调收集帧与时间戳。
        manager.set_timed_frame_callback(
            // lambda 参数续行：回调接收帧与重组完成时间。
            [this](const Bytes &frame, RoboGo::video::VideoShardsManager::TimePoint at) {
                frames.push_back(frame);  // 复制保存完整帧，便于逐字节比较。
                times.push_back(at);      // 同时保存时间戳。
            // 回调注册结束。
            });
    }

    // 投递一个数据报并立刻处理一次；handle_once 返回 false 说明被 wake 哨兵打断，
    // 那意味着前面的包没有真正被处理，所以这里直接断言它必须返回 true。
    void Send(const Bytes &packet) {
        manager.on_receive_shard(packet.data(), packet.size());  // 模拟 UDP 收包入队。
        Check(manager.handle_once(), "handle_once returns true without wake");  // 同步处理队列中的数据报。
    }
};

// 读取全局视频计数器（perf_stats 里的进程级原子量），用例内部用差值断言增量。
std::uint64_t Counter(RoboGo::video::VideoCounter counter) {
    return RoboGo::app::perf::GetVideoCounter(counter);  // 返回当前累计值。
}

/**
 * @brief 覆盖正常重组与各类异常计入项。
 * @note 断言重点是“每个异常都有专属计数器且互不串味”：重复分片计入 DuplicateShards
 *       （但它仍是合法数据报，同时计入 Packets/Bytes，见后面的 3 个包断言），
 *       帧号跨越计入 FrameGaps，坏包计入 BadPackets，未完成帧被挤出重排窗口时计入 AbandonedFrames。
 *       reset() 后队列必须排空，wake() 必须让 handle_once 返回 false（哨兵语义）。
 */
void TestReassemblyCounters() {
    // 引入视频计数器枚举。
    using RoboGo::video::VideoCounter;
    Harness h;  // 分片管理器和完成帧收集器。
    const Bytes part0{0x00, 0x00, 0x00, 0x01, 0x40};  // 第一片：起始码和 VPS 头片段。
    const Bytes part1{0x01, 0x0c, 0x01, 0xff};        // 第二片：剩余字节。
    const std::uint32_t total = static_cast<std::uint32_t>(part0.size() + part1.size());  // 完整帧共 9 字节。

    const auto packets_before = Counter(VideoCounter::Packets);  // 收包计数基线。
    const auto bytes_before = Counter(VideoCounter::Bytes);      // 字节计数基线。
    h.Send(MakePacket(10, 0, total, part0));  // 发送帧 10 的第 0 片。
    Check(h.frames.empty(), "first shard does not complete frame");  // 缺第 1 片时不能交付。
    h.Send(MakePacket(10, 0, total, part0));  // 重发同一分片。
    // 校验重复分片计入 DuplicateShards。
    CheckEq(static_cast<long long>(Counter(VideoCounter::DuplicateShards)),
            1, "duplicate shard counted");  // 重复分片计数为 1。
    h.Send(MakePacket(10, 1, total, part1));  // 发送第 1 片，补齐整帧。
    CheckEq(static_cast<long long>(h.frames.size()), 1, "frame completed after all shards");  // 应只完成一帧。
    // 校验分片按索引顺序拼接。
    Check(h.frames[0] == Bytes({0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff}),
          "shards concatenated in index order");  // 即使第 0 片重复，也只能按索引拼接一次。
    // 校验完成帧计数增加 1。
    CheckEq(static_cast<long long>(Counter(VideoCounter::CompleteFrames)),
            1, "complete frame counted");  // 完成帧计数增加 1。
    // 校验三个合法数据报都计入 Packets。
    CheckEq(static_cast<long long>(Counter(VideoCounter::Packets) - packets_before),
            3, "all valid datagrams counted including duplicate");  // 三个合法数据报都计入 Packets。
    const std::uint64_t expected_bytes = 2 * (8 + part0.size()) + (8 + part1.size());  // 两个 part0 包加一个 part1 包。
    // 校验字节计数包含 8 字节头。
    CheckEq(static_cast<long long>(Counter(VideoCounter::Bytes) - bytes_before),
            static_cast<long long>(expected_bytes), "byte counter matches datagram sizes");  // 字节数包含 8 字节 UDP 头。
    Check(!h.times.empty(), "completion timestamp supplied");  // 完成回调必须带时间戳。

    const Bytes next{0xaa, 0xbb};  // 下一帧的单片负载。
    h.Send(MakePacket(12, 0, 2, next));  // 帧号从 10 跳到 12，缺帧 11。
    // 校验帧号跳跃计入 FrameGaps。
    CheckEq(static_cast<long long>(Counter(VideoCounter::FrameGaps)), 1,
            "one missing frame counted as gap");  // 必须检测到一个帧号 gap。

    h.manager.on_receive_shard(nullptr, 4);  // 空指针但声称 4 字节，属于非法输入。
    // 校验空指针按坏包计数。
    CheckEq(static_cast<long long>(Counter(VideoCounter::BadPackets)), 1,
            "null/zero packet bad count");  // 空指针必须计坏包且不能崩溃。
    Bytes short_packet(7, 0);  // 不足 8 字节头部。
    h.Send(short_packet);      // 短包走同步处理。
    Bytes invalid_length = MakePacket(13, 0, 0, next);  // total=0 与实际负载矛盾。
    h.Send(invalid_length);                              // 非法长度包。
    Check(Counter(VideoCounter::BadPackets) >= 3, "short and zero-length packets bad count");  // 空指针、短头和零总长度都应计入坏包。

    // 未完成帧被新的超出窗口帧挤出时计为 abandoned。
    h.Send(MakePacket(100, 0, 8, Bytes{1, 2, 3}));  // 帧 100 只到部分数据，total=8 未完成。
    h.Send(MakePacket(101, 0, 2, next));            // 帧 101 完整，推进最新帧号。
    // 校验窗口内残留 1 个未完成帧。
    CheckEq(static_cast<long long>(h.manager.pending_frame_count()), 1,
            "incomplete frame remains inside reorder window");  // 窗口内的旧未完成帧仍保留。
    h.Send(MakePacket(140, 0, 2, next));  // 新帧 140 超出重排窗口，触发旧帧淘汰。
    Check(Counter(VideoCounter::AbandonedFrames) >= 1, "stale incomplete frame abandoned");  // 帧 100 应被放弃并计数。

    h.manager.reset();  // 清空重排表和队列。
    CheckEq(static_cast<long long>(h.manager.queue_depth()), 0, "reset drains packet queue");  // reset 后无待处理包。
    h.manager.wake();  // 投入唤醒哨兵。
    Check(!h.manager.handle_once(), "wake sentinel stops handler");  // handle_once 遇到 wake 应返回 false。
}

/**
 * @brief 16bit 帧号从 65535 回绕到 0 时仍应连续重组且不产生 gap。
 * @note 这是最容易写错的一处：帧号比较必须用无符号回绕语义，不能直接做整数相减。
 */
void TestWrappedFrameId() {
    Harness h;  // 独立管理器。
    const auto gaps_before = Counter(RoboGo::video::VideoCounter::FrameGaps);  // gap 基线，忽略此前用例累计。
    const Bytes payload{0x99};  // 每帧只有 1 字节，且 total=1，单片即可完成。
    h.Send(MakePacket(65534, 0, 1, payload));  // 回绕前两帧。
    h.Send(MakePacket(65535, 0, 1, payload));  // 16bit 最大值。
    h.Send(MakePacket(0, 0, 1, payload));      // 回绕到 0。
    h.Send(MakePacket(1, 0, 1, payload));       // 回绕后的下一帧。
    CheckEq(static_cast<long long>(h.frames.size()), 4, "16-bit frame ID wrap still reassembles");  // 四帧都应完成。
    // 校验帧号回绕不产生 gap。
    CheckEq(static_cast<long long>(Counter(RoboGo::video::VideoCounter::FrameGaps) - gaps_before),
            0, "wrap does not create frame gap");  // 65535→0 不得误报缺帧。
    h.manager.wake();  // 测试结束前投入唤醒。
    Check(!h.manager.handle_once(), "wake after wrap test");  // 验证退出哨兵仍有效。
}

/**
 * @brief 校验内嵌 HEVC 参数集资源本身（VPS/SPS/PPS）。
 * @note 长度锁死为 94 字节：这份内嵌资源一旦被重新导出/替换，这里先失败，
 *       而不是等到真机解码时才表现为“首帧黑屏”。
 */
void TestEmbeddedParamSets() {
    // 引入视频模块命名空间。
    using namespace RoboGo::video;
    // 用数组指针与长度构造字节视图。
    const std::span<const std::uint8_t> data(embedded_hevc_param_sets_2026_data,
                                             embedded_hevc_param_sets_2026_data_len);  // 数组指针+长度构造视图。
    // 校验内嵌参数集长度固定 94 字节。
    CheckEq(static_cast<long long>(embedded_hevc_param_sets_2026_data_len), 94,
            "embedded param sets exact 94 bytes");  // 内嵌资源长度固定 94。
    bool vps = false, sps = false, pps = false;  // 三类 NAL 标志。
    Check(ContainsHevcParameterSets(data, &vps, &sps, &pps), "embedded HEVC NALs recognized");  // 必须识别为 HEVC 参数集。
    Check(vps && sps && pps, "embedded vector has VPS/SPS/PPS");  // 三种参数集齐全。
    // 校验内嵌资源全部为参数 NAL。
    Check(ExtractHevcParameterSets(data).size() == data.size(),
          "all embedded bytes are parameter NALs");  // 资源中不能混入非参数 NAL 或垃圾字节。
}

/**
 * @brief 解码器能力探测与参数集注入路径。
 * @note HEVC 是硬性门禁：当前 FFmpeg 必须提供 HEVC 解码/解析器，否则整条视频链路不可用。
 *       同时验证“关闭内嵌参数集”与“外部参数集文件覆盖内嵌”两种配置真实生效，
 *       以及参数集文件缺失时必须报显式错误（不能静默回退到内嵌，否则很难排查）。
 */
void TestDecoderCapabilities() {
    // 引入视频模块命名空间。
    using namespace RoboGo::video;
    // 遍历三种 codec 探测能力。
    for (const auto codec : {VideoCodec::Hevc, VideoCodec::H264, VideoCodec::Jpeg}) {
        std::string detail;  // 不支持时的能力说明。
        const bool compiled = VideoDecoder::IsCodecCompiled(codec, &detail);  // 探测解码器/解析器是否编译进当前 FFmpeg。
        // 打印能力结果到 CTest 日志。
        std::printf("CAPABILITY %s=%s %s\n", ToString(codec), compiled ? "yes" : "no",
                    compiled ? "" : detail.c_str());  // 无论是否硬性要求，都把能力写入 CTest 日志。
        // HEVC 是硬性门禁必须可用。
        if (codec == VideoCodec::Hevc) {
            Check(compiled, "current FFmpeg must provide HEVC decoder/parser");  // HEVC 不可用直接失败。
        }
        // H264/JPEG 不做硬性 pass/fail：裁剪静态库可能未包含；结果由 CTest 日志如实列出。
    }

    VideoDecoderConfig config;  // 解码器配置。
    config.codec_mode = CodecMode::Hevc;  // 固定 HEVC，避免自动探测影响 extradata 断言。
    config.use_builtin_hevc_param_sets = false;  // 先关闭内嵌参数集。
    int frames = 0;  // 解码回调计数；本用例只打开/重置，不送帧。
    // 创建关闭内嵌参数集且回调忽略帧数据的解码器。
    VideoDecoder decoder([&frames](const AVFrame *, std::chrono::steady_clock::time_point) { ++frames; },
                         config);  // 创建解码器，回调忽略 AVFrame 数据。
    Check(decoder.is_available(), "HEVC decoder opens without param sets");  // 无 extradata 时也应能打开。
    Check(decoder.codec() == VideoCodec::Hevc, "fixed HEVC mode selected");  // 固定模式必须选择 HEVC。
    Check(decoder.active_extradata().empty(), "disabled switch means no injected extradata");  // 关闭开关不得注入 94 字节。
    Check(decoder.Reset(), "decoder/parser reset with injectable configuration");  // Reset 应成功并重建上下文。
    Check(decoder.active_extradata().empty(), "rebuild respects disabled switch");  // 重建后仍不得注入参数集。

    config.use_builtin_hevc_param_sets = true;  // 打开内嵌参数集。
    VideoDecoder with_params([](const AVFrame *, std::chrono::steady_clock::time_point) {}, config);  // 使用新配置创建第二实例。
    Check(with_params.is_available(), "HEVC decoder opens with embedded extradata");  // 带参数集也必须能打开。
    // 校验实际注入的 extradata 恰好 94 字节。
    CheckEq(static_cast<long long>(with_params.active_extradata().size()), 94,
            "avcodec_open2 context receives exact 94-byte extradata");  // 实际注入长度为 94。
    // 条件续行：校验内嵌 2026 参数集字节一致。
    Check(with_params.active_extradata() ==
              // 参数续行：内嵌参数集数据起始地址。
              Bytes(embedded_hevc_param_sets_2026_data,
                    // 参数续行：内嵌参数集数据结束地址。
                    embedded_hevc_param_sets_2026_data + embedded_hevc_param_sets_2026_data_len),
          "active extradata equals embedded VPS/SPS/PPS");  // 注入内容必须与资源逐字节一致。

    // 构造 24 字节外部 VPS/SPS/PPS 样本。
    const Bytes external{0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01,
                         // 参数续行：另一组参数集 NAL 字节。
                         0, 0, 0, 1, 0x42, 0x01, 0x01, 0x60,
                         0, 0, 0, 1, 0x44, 0x01, 0xc0, 0x4c};  // 24 字节外部 VPS/SPS/PPS 样本。
    // 外部参数集文件路径。
    const std::string external_path =
        (std::filesystem::temp_directory_path() / "robogo-test-hevc-params.h265").string();  // 固定临时文件名。
    {
        // 二进制截断写入外部参数集文件。
        std::ofstream out(external_path, std::ios::binary | std::ios::trunc);  // 二进制截断写入。
        // 写入外部参数集数据到临时文件。
        out.write(reinterpret_cast<const char *>(external.data()),
                  static_cast<std::streamsize>(external.size()));  // 写入全部 24 字节。
    }
    config.hevc_param_sets_file = external_path;  // 指定外部文件，应优先于内嵌资源。
    // lambda 参数续行：空帧回调。
    VideoDecoder external_decoder([](const AVFrame *, std::chrono::steady_clock::time_point) {},
                                  config);  // 创建使用外部参数集的解码器。
    Check(external_decoder.is_available(), "external param file opens");  // 文件存在且合法时应打开成功。
    // 校验外部参数集覆盖内嵌资源。
    Check(external_decoder.active_extradata() == external,
          "external file overrides built-in extradata");  // 实际 extradata 必须来自外部文件而非 94 字节内嵌资源。

    // 疑点：断言依赖这个固定路径确实不存在；若被其他进程预先创建，缺文件分支将不成立。
    const std::string invalid_path =
        (std::filesystem::temp_directory_path() / "robogo-definitely-missing-hevc-params.h265").string();  // 假定不存在的参数文件路径。
    std::vector<std::uint8_t> ignored;  // 读取失败时输出缓冲应被忽略。
    std::string error;                  // 接收显式错误说明。
    // 校验缺失参数文件返回显式错误。
    Check(!VideoDecoder::ReadHevcParamSetsFile(invalid_path, ignored, error) && !error.empty(),
          "missing external param set file is an explicit error");  // 缺文件必须失败并给出非空错误。
}

/**
 * @brief 分片缓冲池的命中/未命中计数。
 * @note 首帧必须发生未命中（新建固定块），后续帧应命中复用；两者同时断言，
 *       才能证明“池确实在复用”而不是碰巧数字对得上。
 */
void TestPacketPoolCounters() {
    // 引入视频计数器类型。
    using RoboGo::video::VideoCounter;
    const std::uint64_t hits_before = Counter(VideoCounter::PoolHits);      // 命中计数基线。
    const std::uint64_t misses_before = Counter(VideoCounter::PoolMisses);  // 未命中计数基线。
    Harness h;  // 管理器和帧收集。
    // 连续发送两帧，每帧两片。
    for (int frame = 1; frame <= 2; ++frame) {
        const Bytes part0(100, 0x11);  // 第 0 片 100 字节。
        const Bytes part1(100, 0x22);  // 第 1 片 100 字节，整帧 200。
        // 发送第 0 片。
        h.Send(MakePacket(static_cast<std::uint16_t>(frame), 0, 200, part0));  // 发送第 0 片。
        // 发送第 1 片并完成该帧。
        h.Send(MakePacket(static_cast<std::uint16_t>(frame), 1, 200, part1));  // 发送第 1 片并完成。
    }
    CheckEq(static_cast<long long>(h.frames.size()), 2, "pool test produces two frames");  // 两帧都应完成。
    // 统计本次池未命中增量。
    const std::uint64_t misses = Counter(VideoCounter::PoolMisses) - misses_before;  // 本次未命中增量。
    // 统计本次池命中增量。
    const std::uint64_t hits = Counter(VideoCounter::PoolHits) - hits_before;        // 本次命中增量。
    Check(misses >= 2, "first frame allocates pool blocks");  // 首帧两块缓冲需要新建，至少两次 miss。
    Check(hits >= 2, "second frame reuses pooled blocks");   // 第二帧应复用归还的两块，至少两次 hit。
}

/**
 * @brief 验证大分片（走独立分配路径）的重组内容与计数。
 * @note 断言 LargePacketAllocations 至少增加 2 次：若被错误塞进固定块池，这里会失败。
 */
void TestLargeShardBuffer() {
    // 引入视频计数器类型。
    using RoboGo::video::VideoCounter;
    const std::uint64_t large_before = Counter(VideoCounter::LargePacketAllocations);  // 大分片分配计数基线。
    // 超过固定块大小（2KB）的分片走独立分配路径，验证重组内容与长度仍然正确。
    // 独立 Harness 验证大分片。
    Harness h;
    // 第一片 3000 字节。
    Bytes part0(3000, 0xAA);  // 第一片 3000 字节。
    // 第二片 3000 字节。
    Bytes part1(3000, 0xBB);  // 第二片 3000 字节。
    const std::uint32_t total = static_cast<std::uint32_t>(part0.size() + part1.size());  // 总长度 6000。
    // 发送大分片 0。
    h.Send(MakePacket(1, 0, total, part0));  // 发送大分片 0。
    // 发送大分片 1 并完成该帧。
    h.Send(MakePacket(1, 1, total, part1));  // 发送大分片 1。
    CheckEq(static_cast<long long>(h.frames.size()), 1, "large shards produce one frame");  // 应完成一帧。
    // 校验大分片走独立分配路径。
    Check(Counter(VideoCounter::LargePacketAllocations) >= large_before + 2,
          "large shards use independent allocations");  // 两个大分片各触发至少一次独立分配。
    // 条件续行：仅当解码出单帧时校验。
    if (h.frames.size() == 1) {
        // 期望帧以 part0 开头。
        Bytes expected = part0;  // 期望帧以 part0 开头。
        // 后接 part1。
        expected.insert(expected.end(), part1.begin(), part1.end());  // 后接 part1。
        Check(h.frames[0] == expected, "large shards reassemble in order");  // 内容、长度和顺序必须完全一致。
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
    const std::uint8_t y[4] = {76, 76, 76, 76};  // 2×2 亮度平面。
    const std::uint8_t u[1] = {85};              // 2×2 图像只需一个色度 U。
    const std::uint8_t v[1] = {255};             // 一个色度 V。
    std::uint8_t abgr[16] = {};                  // 2×2 像素 ×4 字节输出。
    // 校验 libyuv 转换成功。
    Check(libyuv::I420ToABGR(y, 2, u, 1, v, 1, abgr, 8, 2, 2) == 0,
          "libyuv I420ToABGR succeeds");  // 转换返回 0 表示成功。
    // 校验 ABGR 在小端内存中为 RGBA 顺序。
    Check(abgr[0] > 200 && abgr[1] < 50 && abgr[2] < 50 && abgr[3] == 255,
          "libyuv ABGR memory order is RGBA");  // 首像素内存必须为 R 高、G/B 低、A=255。
}

/**
 * @brief 校验 UV 翻转工具的开关语义。
 * @note 除首尾对调外，重点是“翻转两次等价于没翻”：I 键来回切换不能累积偏移，
 *       否则反复按几次画面就会漂出可视区域。
 */
void TestVideoUvFlip() {
    // 引入 UV 翻转工具。
    using RoboGo::ui::FlipUv180;

    // 关闭翻转：UV 必须原样返回。
    // 左上角初始 UV。
    ImVec2 uv0(0.12f, 0.34f);  // 左上角初始 UV。
    // 右下角初始 UV。
    ImVec2 uv1(0.56f, 0.78f);  // 右下角初始 UV。
    // 关闭翻转。
    FlipUv180(false, uv0, uv1);  // 开关为 false。
    Check(uv0.x == 0.12f && uv0.y == 0.34f, "uv flip disabled keeps uv0");  // uv0 不变。
    Check(uv1.x == 0.56f && uv1.y == 0.78f, "uv flip disabled keeps uv1");  // uv1 不变。

    // 开启翻转：左上/右下坐标首尾对调，等价于画面旋转 180°。
    // 原地翻转两个 UV。
    FlipUv180(true, uv0, uv1);  // 原地翻转两个 UV。
    Check(uv0.x == 0.56f && uv0.y == 0.78f, "uv flip swaps uv0");  // uv0 取得原 uv1。
    Check(uv1.x == 0.12f && uv1.y == 0.34f, "uv flip swaps uv1");  // uv1 取得原 uv0。

    // 全幅 UV 翻转后仍覆盖全幅，只是两端对调。
    // 全幅左上。
    ImVec2 full0(0.0f, 0.0f);  // 全幅左上。
    // 全幅右下。
    ImVec2 full1(1.0f, 1.0f);  // 全幅右下。
    // 翻转全幅。
    FlipUv180(true, full0, full1);  // 翻转全幅。
    // 校验 U/V 平面翻转后的采样值。
    Check(full0.x == 1.0f && full0.y == 1.0f && full1.x == 0.0f && full1.y == 0.0f,
          "uv flip maps full frame to itself");  // (0,0)/(1,1) 对调后仍覆盖同一纹理区域。

    // 连续翻转两次应还原，保证 I 键来回切换不累积偏移。
    // 第二次翻转。
    FlipUv180(true, full0, full1);  // 第二次翻转。
    // 校验另一组 UV 翻转后的采样值。
    Check(full0.x == 0.0f && full0.y == 0.0f && full1.x == 1.0f && full1.y == 1.0f,
          "uv flip twice restores original");  // 必须恢复初始坐标。
}

}  // namespace

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败（CTest 据此判定）。
 */
int main() {
    TestReassemblyCounters();   // 正常重组和异常计数。
    TestWrappedFrameId();       // 16bit 帧号回绕。
    TestEmbeddedParamSets();    // 内嵌参数集资源。
    TestDecoderCapabilities();  // FFmpeg 能力和参数文件覆盖。
    TestPacketPoolCounters();    // 固定块缓冲池命中。
    TestLargeShardBuffer();     // 大分片独立分配。
    TestLibyuvAbgrOrder();      // 颜色转换内存序。
    TestVideoUvFlip();          // UV 翻转与幂等性。
    std::printf("video_receiver: %d checks, %d failed\n", checks, failures);  // 输出统计。
    return failures == 0 ? 0 : 1;  // 任一硬性断言失败返回非 0。
}
