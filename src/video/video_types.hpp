// video_types.hpp：视频 codec 模式、Annex-B 探测、关键帧判断与全链路计数。
// 该模块不依赖网络、UI 或硬件，可被独立单元测试直接链接。
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace RoboGo::video {

// 启动/运行时的 codec 选择。Auto 只在完整帧上做有把握的探测，探测失败保持原状态。
enum class CodecMode {
    Auto,
    Hevc,
    H264,
    Jpeg,
};

// 已确定的实际 codec；Unknown 表示尚无可靠探测结果。
enum class VideoCodec {
    Unknown,
    Hevc,
    H264,
    Jpeg,
};

// 解码链路累计计数。速率由 perf::Metrics 的快照另行计算，累计值本身不回退。
enum class VideoCounter : std::uint8_t {
    Packets = 0,
    Bytes,
    CompleteFrames,
    AbandonedFrames,
    DuplicateShards,
    BadPackets,
    FrameGaps,
    DecodedFrames,
    DecodeErrors,
    KeyframeWaits,
    DecoderResets,
    DisplayedFrames,
    QueueDroppedPackets,
    PoolHits,
    PoolMisses,
    LargePacketAllocations,
    Count,
};

[[nodiscard]] const char *ToString(CodecMode mode);
[[nodiscard]] const char *ToString(VideoCodec codec);
[[nodiscard]] bool ParseCodecMode(std::string_view text, CodecMode &out);

// 扫描 Annex-B NAL 与 JPEG 魔数。证据不足时返回 Unknown，绝不凭单字节猜测。
[[nodiscard]] VideoCodec DetectCodec(std::span<const std::uint8_t> frame);

// 判断完整访问单元是否可作为解码恢复点。JPEG 每一帧都是关键帧。
[[nodiscard]] bool IsRandomAccessPoint(std::span<const std::uint8_t> frame, VideoCodec codec);

// 提取 HEVC VPS/SPS/PPS NAL（保留起始码），用于解码器重建时优先沿用码流内参数。
[[nodiscard]] std::vector<std::uint8_t> ExtractHevcParameterSets(std::span<const std::uint8_t> frame);

// 校验 Annex-B 中是否至少含一个 HEVC VPS/SPS/PPS。found_vps/sps/pps 可为空。
[[nodiscard]] bool ContainsHevcParameterSets(std::span<const std::uint8_t> data,
                                             bool *found_vps = nullptr,
                                             bool *found_sps = nullptr,
                                             bool *found_pps = nullptr);

}  // namespace RoboGo::video
