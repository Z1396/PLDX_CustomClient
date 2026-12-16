// video_types.hpp：视频 codec 模式、Annex-B 探测、关键帧判断与全链路计数。
// 该模块不依赖网络、UI 或硬件，可被独立单元测试直接链接。
//
// 线程模型：本头文件只声明无状态纯函数和枚举；函数实现不持有跨调用可变状态，
// 因此可在 IO 之外的解码线程、主线程诊断或测试线程中并发调用。
// 关键约定：所有检测都只读取调用方提供的字节区间；返回的 vector 是拥有所有权的副本，
// 不保留输入 span 的指针。探测证据不足统一返回 Unknown，而不是猜测格式。
#pragma once

// 固定宽度整数：VideoCodec 计数底层类型及 NAL 字节。
#include <cstdint>
// 只读字节区间：避免把 vector/array 的具体类型绑定到检测函数。
#include <span>
// codec 名称、错误文本和参数集提取结果使用的字符串/动态数组。
#include <string>
#include <vector>

namespace RoboGo::video {

/**
 * @brief 启动/运行时的 codec 选择模式。
 * @note Auto 只在完整 AU 上做有把握的探测；固定模式只校验明确的格式不匹配，不自动切换。
 */
enum class CodecMode {
    // 自动探测 HEVC/H264/JPEG；证据不足时维持当前解码器状态。
    Auto,
    // 固定使用 HEVC/H.265 解码器。
    Hevc,
    // 固定使用 H.264/AVC 解码器。
    H264,
    // 固定使用 JPEG/MJPEG 解码器。
    Jpeg,
};

/**
 * @brief 已确定的实际 codec。
 * @note Unknown 表示尚无可靠探测结果，不代表任何一种受支持格式。
 */
enum class VideoCodec {
    // 未知或证据不足；不能用于打开解码器。
    Unknown,
    // HEVC/H.265。
    Hevc,
    // H.264/AVC。
    H264,
    // JPEG/Motion-JPEG。
    Jpeg,
};

/**
 * @brief 解码链路累计计数；底层 uint8_t 用于紧凑存储和映射。
 * @note 速率由 perf::Metrics 的快照另行计算，累计值本身不回退；
 *       各计数器的增量口径并不相同，可能按包、帧、字节或缺口数累计。
 */
enum class VideoCounter : std::uint8_t {
    // 收到的非空 UDP 数据报数量；通过基础入参检查后即计数。
    Packets = 0,
    // 收到的 UDP 数据报字节数，包含 8 字节分片头。
    Bytes,
    // 通过长度与分片连续性检查、成功拼出的完整 AU 数。
    CompleteFrames,
    // 因滑出重组窗口或主动放弃而丢弃的未完成帧数。
    AbandonedFrames,
    // 同一帧内重复 shard_id 的数据报数量。
    DuplicateShards,
    // 空包、非法长度、异常帧长、超长累计或异常分片序列等坏包/错误数量。
    BadPackets,
    // 根据相邻完整帧号计算出的缺失帧号数量总和。
    FrameGaps,
    // 成功由 avcodec_receive_frame 输出的帧数。
    DecodedFrames,
    // 解析、发送、接收错误及明确的 codec 不匹配次数。
    DecodeErrors,
    // 未就绪或错误后等待关键帧/恢复点的次数。
    KeyframeWaits,
    // 解码器成功重建或重组窗口因序号大幅倒退而重置的次数。
    DecoderResets,
    // 显示侧完成 RenderFrame 调用的计数，不等于物理呈现次数。
    DisplayedFrames,
    // 队列积压时主动丢弃的旧分片数据报数量。
    QueueDroppedPackets,
    // 从空闲缓冲池成功取得块的次数。
    PoolHits,
    // 池为空而新建固定块的次数。
    PoolMisses,
    // 大于固定块阈值、需要单独 new[] 的数据报分配次数。
    LargePacketAllocations,
    // 枚举哨兵：计数器总数，不作为实际指标使用。
    Count,
};

// 把 CodecMode 转为静态小写名称；未知枚举值也回退为 "auto"。
[[nodiscard]] const char *ToString(CodecMode mode);
// 把 VideoCodec 转为静态小写名称；Unknown 返回 "unknown"。
[[nodiscard]] const char *ToString(VideoCodec codec);
/**
 * @brief 解析命令行/配置中的 codec 名称。
 * @param text 原始名称，允许大小写及空格、点、横线、下划线分隔。
 * @param out 成功时输出解析结果；失败时保持原值不变。
 * @return true=识别成功，false=无法识别。
 */
[[nodiscard]] bool ParseCodecMode(std::string_view text, CodecMode &out);

/**
 * @brief 扫描 Annex-B NAL 与 JPEG 魔数以推断 codec。
 * @param frame 完整 AU、完整 JPEG 或参数集数据。
 * @return 严格领先的候选格式；证据不足或 HEVC/H264 得分打平时返回 Unknown。
 */
[[nodiscard]] VideoCodec DetectCodec(std::span<const std::uint8_t> frame);

/**
 * @brief 判断完整访问单元是否可作为解码恢复点。
 * @param frame 完整 AU；JPEG 通过 SOI 魔数判断。
 * @param codec 当前 codec；Unknown 恒返回 false。
 * @return true=发现实现认可的恢复起点（HEVC IRAP/参数集、H264 IDR/SPS 等或 JPEG）。
 */
[[nodiscard]] bool IsRandomAccessPoint(std::span<const std::uint8_t> frame, VideoCodec codec);

/**
 * @brief 提取 HEVC VPS/SPS/PPS NAL（保留起始码），供解码器重建时作为 extradata。
 * @param frame 完整 AU 或参数集字节串。
 * @return 类型 32/33/34 的 NAL 原始字节拼接；没有命中时为空 vector。
 */
[[nodiscard]] std::vector<std::uint8_t> ExtractHevcParameterSets(std::span<const std::uint8_t> frame);

/**
 * @brief 校验 Annex-B 数据中是否至少含一个 HEVC VPS/SPS/PPS。
 * @param data 待扫描的参数集、AU 或其他 Annex-B 字节。
 * @param found_vps 可选输出：是否发现类型 32。
 * @param found_sps 可选输出：是否发现类型 33。
 * @param found_pps 可选输出：是否发现类型 34。
 * @return true=三类中至少出现一类；false=三类均未出现。
 */
[[nodiscard]] bool ContainsHevcParameterSets(std::span<const std::uint8_t> data,
                                             bool *found_vps = nullptr,  // found_vps 为可选 VPS 标志出参，默认空。
                                             bool *found_sps = nullptr,  // found_sps 为可选 SPS 标志出参，默认空。
                                             bool *found_pps = nullptr);  // found_pps 为可选 PPS 标志出参，默认空。

}  // namespace RoboGo::video
