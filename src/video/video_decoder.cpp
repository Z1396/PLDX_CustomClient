// video_decoder.cpp：FFmpeg 解码器生命周期、Annex-B parser 驱动与软解回退。
//
// 上游：VideoStreamManager 在解码线程把完整 AU 交给 decode_frame_at；
// 下游：解出的 AVFrame 通过回调交给显示侧，回调返回后立即 unref 回收。
// 线程约束：本类不带锁；构造/析构发生在创建 VideoStreamManager 的线程，其余方法
// 都在解码线程调用，生命周期内不会出现两个线程同时访问。
// 资源生命周期：AVCodecContext/AVParserContext/AVPacket/AVFrame 全部由本类独占，
// 统一在 CloseCodec() 释放；重建解码器时先关后开，不留半初始化状态。
#include "video_decoder.hpp"
#include "app/perf_stats.hpp"
#include <libavutil/hwcontext.h>

// 由 CMake add_embedded_resource 生成；94B 原始 Annex-B VPS/SPS/PPS。
// 资源来源：BUAA-Transistor-alg/RM2027-CustomTerminal-CommunicationBackend
// 的 assets/param_sets_2026.h265（Copyright (c) 2026 huhu233，MIT）。
// 该向量来自一次 2026 流启动，和原分辨率/编码器参数绑定，仅用于晚启动兜底；
// 码流内参数优先，官方流分辨率变化后必须用 --hevc-param-sets 重新抓取替换。
#include "embedded_hevc_param_sets_2026.h"

namespace RoboGo::video {
namespace perf = RoboGo::app::perf;

namespace {

// 把 FFmpeg 负错误码转成可读文本，用于日志；返回的字符串带 FFmpeg 的错误描述。
std::string FfError(const int code) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buffer, sizeof(buffer));
    return buffer;
}

// VideoCodec → FFmpeg 的 AVCodecID；Unknown 映射为 NONE（调用方需先过滤）。
AVCodecID CodecId(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return AV_CODEC_ID_HEVC;
        case VideoCodec::H264: return AV_CODEC_ID_H264;
        case VideoCodec::Jpeg: return AV_CODEC_ID_MJPEG;
        case VideoCodec::Unknown: break;
    }
    return AV_CODEC_ID_NONE;
}

// VideoCodec → FFmpeg 解码器名称（hevc/h264/mjpeg），供按名查找使用；Unknown 返回 nullptr。
const char *DecoderName(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::H264: return "h264";
        case VideoCodec::Jpeg: return "mjpeg";
        case VideoCodec::Unknown: break;
    }
    return nullptr;
}

}  // namespace

/**
 * @brief 构造解码器：确定 HEVC 参数集兜底来源，并在固定 codec 模式下立即打开解码器。
 * @param frame_callback 解码成功后的帧回调；回调返回后解码器会 unref 该帧。
 * @param config 启动配置（codec 模式、参数集来源、软解线程数）。
 * @note 构造即可能失败：参数集文件读失败或 codec 未编译进 FFmpeg 时只置 last_error_
 *       并返回，对象仍可析构，但 is_available() 为 false。
 * @note Auto 模式不在构造期打开解码器，而是等首个完整帧探测后再建，避免猜错 codec。
 */
VideoDecoder::VideoDecoder(const FrameCallback &frame_callback,
                           const VideoDecoderConfig &config)
    : frame_callback(frame_callback), config_(config) {
    // HEVC 参数集兜底来源优先级：外部文件 > 程序化注入 > 内嵌 2026 测试向量；
    // 三者都不可用时退化为只依赖码流内 VPS/SPS/PPS（晚启动可能等不到关键帧）。
    if (!config_.hevc_param_sets_file.empty()) {
        std::vector<std::uint8_t> external;
        std::string error;
        if (!ReadHevcParamSetsFile(config_.hevc_param_sets_file, external, error)) {
            SetError(error);
            SPDLOG_ERROR("{}", error);
            return;
        }
        config_.injected_hevc_param_sets = std::move(external);
        SPDLOG_INFO("HEVC 参数集使用外部文件 path={} bytes={}",
                    config_.hevc_param_sets_file, config_.injected_hevc_param_sets.size());
    } else if (!config_.injected_hevc_param_sets.empty()) {
        SPDLOG_INFO("HEVC 参数集使用程序化注入 bytes={}", config_.injected_hevc_param_sets.size());
    } else if (config_.use_builtin_hevc_param_sets) {
        config_.injected_hevc_param_sets.assign(
            embedded_hevc_param_sets_2026_data,
            embedded_hevc_param_sets_2026_data + embedded_hevc_param_sets_2026_data_len);
        bool vps = false;
        bool sps = false;
        bool pps = false;
        (void)ContainsHevcParameterSets(config_.injected_hevc_param_sets, &vps, &sps, &pps);
        SPDLOG_INFO("HEVC 参数集使用内嵌 2026 测试向量 bytes={} vps={} sps={} pps={}；"
                    "若官方分辨率/编码器参数不同请用 --hevc-param-sets 替换",
                    config_.injected_hevc_param_sets.size(), vps, sps, pps);
    } else if (!config_.use_builtin_hevc_param_sets) {
        config_.injected_hevc_param_sets.clear();
        SPDLOG_INFO("HEVC 固定参数集注入已关闭（--no-hevc-param-sets），仅使用码流内参数");
    }

    if (config_.codec_mode != CodecMode::Auto) {
        const VideoCodec selected = config_.codec_mode == CodecMode::Hevc ? VideoCodec::Hevc
                                    : config_.codec_mode == CodecMode::H264 ? VideoCodec::H264
                                                                             : VideoCodec::Jpeg;
        std::string detail;
        if (!IsCodecCompiled(selected, &detail)) {
            SetError(detail);
            SPDLOG_CRITICAL("视频 codec 不可用：{}", detail);
            return;
        }
        if (!SetCodec(selected)) {
            SPDLOG_CRITICAL("视频解码器启动失败 codec={} error={}",
                            ToString(selected), last_error_);
        }
    } else {
        SPDLOG_INFO("视频 codec=auto：等待完整帧探测；默认不预先打开解码器");
        perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
    }
}

VideoDecoder::~VideoDecoder() { CloseCodec(); }

/**
 * @brief 检查当前 FFmpeg 是否编入了指定 codec 的 decoder（以及非 JPEG 的 parser）。
 * @param codec 待检查的 codec。
 * @param detail 可选输出，失败时写入可读原因（用于日志与启动报错）。
 * @return true 表示 decoder/parser 都存在；false 表示需要重建 FFmpeg 或换 codec。
 * @note 只做存在性检查，不做 avcodec_open2；真正的打开结果仍以 OpenCodec 为准。
 */
bool VideoDecoder::IsCodecCompiled(const VideoCodec codec, std::string *detail) {
    const AVCodecID id = CodecId(codec);
    const char *name = DecoderName(codec);
    const AVCodec *decoder = name != nullptr ? avcodec_find_decoder_by_name(name) : nullptr;
    if (decoder == nullptr) decoder = avcodec_find_decoder(id);
    if (decoder == nullptr) {
        if (detail != nullptr) {
            *detail = "当前 FFmpeg 未包含 " + std::string(ToString(codec)) +
                      " 解码器（avcodec_find_decoder 返回空）；需重建 FFmpeg 或改用可用 codec";
        }
        return false;
    }
    if (codec != VideoCodec::Jpeg) {
        AVCodecParserContext *parser = av_parser_init(id);
        if (parser == nullptr) {
            if (detail != nullptr) {
                *detail = "当前 FFmpeg 未包含 " + std::string(ToString(codec)) + " parser";
            }
            return false;
        }
        av_parser_close(parser);
    }
    return true;
}

/**
 * @brief 校验启动模式在当前 FFmpeg 上是否可行（Auto 模式下要求至少一个 codec 可用）。
 * @param mode 启动配置的 codec 模式。
 * @param detail 可选输出，失败时写入原因。
 * @return true 表示可以按该模式启动；false 表示没有任何受支持的解码器。
 * @note Auto 模式只对缺失的 codec 打 WARN：运行时探测到这些格式会明确报错，
 *       不影响其它格式正常工作，因此不阻止启动。
 */
bool VideoDecoder::ValidateStartupMode(const CodecMode mode, std::string *detail) {
    if (mode == CodecMode::Auto) {
        std::string unsupported;
        std::size_t available = 0;
        for (const VideoCodec candidate : {VideoCodec::Hevc, VideoCodec::H264, VideoCodec::Jpeg}) {
            if (IsCodecCompiled(candidate)) {
                ++available;
            } else {
                unsupported += ToString(candidate);
                unsupported += " ";
            }
        }
        if (available == 0) {
            if (detail != nullptr) *detail = "FFmpeg 未包含任何受支持的视频解码器";
            return false;
        }
        if (!unsupported.empty()) {
            SPDLOG_WARN("auto 模式下以下 codec 不可用：{}；探测到这些格式时会明确报错",
                        unsupported);
        }
        return true;
    }
    const VideoCodec codec = mode == CodecMode::Hevc ? VideoCodec::Hevc
                             : mode == CodecMode::H264 ? VideoCodec::H264
                                                      : VideoCodec::Jpeg;
    return IsCodecCompiled(codec, detail);
}

/**
 * @brief 复制当前已打开 context 的 extradata（HEVC 参数集）用于诊断与自动化验收。
 * @return 参数集字节副本；解码器未打开或无 extradata 时返回空 vector。
 */
std::vector<std::uint8_t> VideoDecoder::active_extradata() const {
    if (av_codec_context == nullptr || av_codec_context->extradata == nullptr ||
        av_codec_context->extradata_size <= 0) {
        return {};
    }
    const auto *begin = av_codec_context->extradata;
    return {begin, begin + av_codec_context->extradata_size};
}

/**
 * @brief 从磁盘读取 Annex-B 参数集文件并做基本校验。
 * @param path 文件路径（二进制读取）。
 * @param data 成功时写入文件内容。
 * @param error 失败时写入可读原因。
 * @return true 表示文件可读、非空且至少含一个 HEVC 参数集 NAL。
 * @note 缺 VPS/SPS/PPS 中的某几个只打 WARN 不判失败：部分码流的 SPS/PPS 会走带内，
 *       硬性拒绝反而会让本可用的兜底配置直接失效。
 */
bool VideoDecoder::ReadHevcParamSetsFile(const std::string &path,
                                         std::vector<std::uint8_t> &data,
                                         std::string &error) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error = "无法打开 HEVC 参数集文件: " + path;
        return false;
    }
    data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    if (data.empty()) {
        error = "HEVC 参数集文件为空: " + path;
        return false;
    }
    bool vps = false;
    bool sps = false;
    bool pps = false;
    if (!ContainsHevcParameterSets(data, &vps, &sps, &pps)) {
        error = "HEVC 参数集文件不含 VPS/SPS/PPS(32/33/34): " + path;
        return false;
    }
    if (!(vps && sps && pps)) {
        SPDLOG_WARN("HEVC 参数集文件未同时包含 VPS/SPS/PPS path={} vps={} sps={} pps={}",
                    path, vps, sps, pps);
    }
    return true;
}

/**
 * @brief 计算当前可用的 HEVC 参数集：码流内缓存优先，其次外部注入/内嵌兜底。
 * @return 参数集字节；码流内与注入（含外部文件/内嵌）都没有时返回空 vector，
 *         表示无兜底、只能等带内参数集。
 * @note 优先码流内参数是因为它必然与当前编码器参数匹配；兜底向量只在晚启动、
 *       首个关键帧之前才会命中。
 */
std::vector<std::uint8_t> VideoDecoder::EffectiveHevcParamSets() const {
    if (!stream_hevc_param_sets_.empty()) return stream_hevc_param_sets_;
    if (config_.use_builtin_hevc_param_sets || !config_.injected_hevc_param_sets.empty()) {
        return config_.injected_hevc_param_sets;
    }
    return {};
}

/**
 * @brief 打开指定 codec 的解码器、parser 与 AVPacket/AVFrame。
 * @param codec 目标 codec（Unknown 由调用方过滤）。
 * @param software_only true 表示跳过硬件解码（软解回退路径）。
 * @return true 表示解码器可用且内部资源齐备；false 表示已置 last_error_ 并保持不可用。
 * @note 一定是"先关后开"：入口即 CloseCodec()，因此失败后不会残留旧 context。
 * @note 失败路径都自行释放已分配资源，调用方只需看返回值与 last_error_。
 */
bool VideoDecoder::OpenCodec(const VideoCodec codec, const bool software_only) {
    const AVCodec *generic = avcodec_find_decoder_by_name(DecoderName(codec));
    if (generic == nullptr) generic = avcodec_find_decoder(CodecId(codec));
    if (generic == nullptr) {
        SetError("找不到 " + std::string(ToString(codec)) + " 解码器");
        return false;
    }

    // 硬解/软解共用的打开流程：分配 context → 低延迟标志 →（软解）线程配置 →
    // （HEVC）注入参数集 → avcodec_open2。任一步失败都就地释放并把 context 置空，
    // 只有真正打开成功才写入 av_codec_context，避免留下半初始化状态。
    auto open_context = [&](const AVCodec *selected, const bool hardware) -> bool {
        AVCodecContext *context = avcodec_alloc_context3(selected);
        if (context == nullptr) return false;
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        context->flags2 |= AV_CODEC_FLAG2_FAST;
        if (!hardware) {
            // 软解优先低延迟：slice 线程不会像 frame 线程那样引入整帧排队延迟。
            // 线程数可由 --video-threads 显式指定；0 表示按核数自动取一半并限制在 2~4。
            const unsigned cores = std::thread::hardware_concurrency();
            const int threads = config_.software_threads > 0
                                        ? std::clamp(config_.software_threads, 1, 16)
                                        : std::clamp(static_cast<int>(cores / 2), 2, 4);
            context->thread_count = threads;
            context->thread_type = FF_THREAD_SLICE;
            SPDLOG_INFO("软件解码线程配置 threads={} thread_type=slice source={}",
                        threads, config_.software_threads > 0 ? "命令行" : "自动");
        }
        if (codec == VideoCodec::Hevc) {
            const auto extradata = EffectiveHevcParamSets();
            if (!extradata.empty()) {
                // extradata 必须由 FFmpeg 分配（额外留 AV_INPUT_BUFFER_PADDING_SIZE 填充），
                // 随 context 一起释放；不能直接指向外部 vector 的存储，否则 vector 先析构会悬空。
                context->extradata = static_cast<std::uint8_t *>(
                    av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
                if (context->extradata == nullptr) {
                    avcodec_free_context(&context);
                    return false;
                }
                std::memcpy(context->extradata, extradata.data(), extradata.size());
                context->extradata_size = static_cast<int>(extradata.size());
            }
        }
        if (avcodec_open2(context, selected, nullptr) < 0) {
            avcodec_free_context(&context);
            return false;
        }
        av_codec_context = context;
        opened_decoder_name_ = selected->name != nullptr ? selected->name : ToString(codec);
        is_hardware_decoder_ = hardware;
        return true;
    };

    CloseCodec();
    codec_ = codec;
    bool opened = false;

    // HEVC 先试 NV 硬解（hevc_cuvid）：找不到或打开失败都直接回落软解，
    // 不在启动路径上重试硬解，避免每次切流都多付一次失败代价。
    if (codec == VideoCodec::Hevc && !software_only) {
        if (const AVCodec *cuvid = avcodec_find_decoder_by_name("hevc_cuvid");
            cuvid != nullptr && open_context(cuvid, true)) {
            opened = true;
        }
    }

    if (!opened) {
        if (!open_context(generic, false)) {
            SetError("avcodec_open2 失败 codec=" + std::string(ToString(codec)) +
                     " decoder=" + (generic->name != nullptr ? generic->name : "(null)"));
            return false;
        }
    }

    if (!OpenParser(codec)) {
        CloseCodec();
        SetError("无法初始化 parser: " + std::string(ToString(codec)));
        return false;
    }

    packet = av_packet_alloc();
    decoded_frame = av_frame_alloc();
    if (packet == nullptr || decoded_frame == nullptr) {
        CloseCodec();
        SetError("分配 AVPacket/AVFrame 失败");
        return false;
    }

    // 全部资源就绪后才置可用：下游据此决定是否派发解码，避免对空 context 发起调用。
    is_available_ = true;
    // software_only 为真说明本次已经是回退后的软解，不再允许二次回退。
    software_fallback_attempted_ = software_only;
    last_error_.clear();
    perf::AddVideoCounter(VideoCounter::DecoderResets);
    perf::RecordPipelineState(codec_, config_.codec_mode, true, waiting_keyframe_);
    SPDLOG_INFO("视频解码器已启用 codec={} decoder={} hardware={} 参数集={}",
                ToString(codec_), opened_decoder_name_, is_hardware_decoder_,
                codec_ == VideoCodec::Hevc
                    ? (stream_hevc_param_sets_.empty()
                           ? (EffectiveHevcParamSets().empty() ? "无" : "兜底/外部")
                           : "码流内缓存优先")
                    : "不适用");
    return true;
}

// 为当前 codec 初始化 Annex-B parser；JPEG 允许没有 parser（见函数内说明）。
bool VideoDecoder::OpenParser(const VideoCodec codec) {
    const AVCodecID id = codec == VideoCodec::Hevc ? AV_CODEC_ID_HEVC
                          : codec == VideoCodec::H264 ? AV_CODEC_ID_H264
                                                      : AV_CODEC_ID_MJPEG;
    av_parser_context = av_parser_init(id);
    if (av_parser_context == nullptr && codec == VideoCodec::Jpeg) {
        // 某些裁剪构建只有 MJPEG decoder 而没有 parser；完整 JPEG AU 可直接 send。
        SPDLOG_WARN("MJPEG parser 不可用，将按完整 JPEG 帧直接送入解码器");
        return true;
    }
    return av_parser_context != nullptr;
}

/**
 * @brief 切换到指定 codec（Auto 模式探测出新格式时调用）。
 * @param codec 目标 codec；Unknown 直接拒绝。
 * @return true 表示解码器可用；false 表示该 codec 未编译进 FFmpeg 或打开失败。
 * @note 同 codec 且已可用时直接返回，避免无谓重建把参考链打断。
 * @note 切换会置 waiting_keyframe_：新解码器必须等恢复点才能出图。
 */
bool VideoDecoder::SetCodec(const VideoCodec codec) {
    if (codec == VideoCodec::Unknown) return false;
    if (codec_ == codec && is_available_) return true;
    std::string capability_error;
    if (!IsCodecCompiled(codec, &capability_error)) {
        SetError(capability_error);
        perf::RecordPipelineState(codec, config_.codec_mode, false, true);
        return false;
    }
    waiting_keyframe_ = true;
    return OpenCodec(codec, false);
}

/**
 * @brief 按当前 codec 重置解码器（清空 parser 与参考链，重新等待关键帧）。
 * @return true 表示重建成功；false 表示尚无 codec 或重建失败（last_error_ 保留原因）。
 * @note 与 SetCodec 的区别：不改变 codec，只重建内部状态，用于严重解码错误后的恢复。
 */
bool VideoDecoder::Reset() {
    const VideoCodec requested = codec_;
    if (requested == VideoCodec::Unknown) return false;
    waiting_keyframe_ = true;
    const bool reopened = OpenCodec(requested, false);
    if (!reopened) SetError(last_error_);
    return reopened;
}

/**
 * @brief 释放全部 FFmpeg 资源并把状态标记为不可用（幂等，可重复调用）。
 * @note 不修改 codec_ 与 config_：这两个字段描述"期望配置"，与"当前是否打开"无关。
 */
void VideoDecoder::CloseCodec() {
    if (av_parser_context != nullptr) {
        av_parser_close(av_parser_context);
        av_parser_context = nullptr;
    }
    if (av_codec_context != nullptr) avcodec_free_context(&av_codec_context);
    if (packet != nullptr) av_packet_free(&packet);
    if (decoded_frame != nullptr) av_frame_free(&decoded_frame);
    is_available_ = false;
    is_hardware_decoder_ = false;
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

// 记录并上报最近一次错误：同时刷新解码器可用状态，供 UI 显示。
void VideoDecoder::SetError(const std::string &error) {
    last_error_ = error;
    SPDLOG_ERROR("{}", error);
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

/**
 * @brief 记录码流内出现的 HEVC VPS/SPS/PPS，供后续解码器重建时优先复用。
 * @param frame 完整 AU（只在 HEVC 下生效，其它 codec 立即返回）。
 * @note 只更新缓存、不重开活跃解码器：每帧重建代价过高，且当前 context 已能正常解码；
 *       缓存值在下次 OpenCodec 时通过 EffectiveHevcParamSets 生效。
 */
void VideoDecoder::ObserveInBandParameterSets(const std::span<const std::uint8_t> frame) {
    if (codec_ != VideoCodec::Hevc) return;
    auto param_sets = ExtractHevcParameterSets(frame);
    if (!param_sets.empty()) {
        // 只缓存，不重开活跃解码器。后续硬解失败重建时优先使用最近码流内参数。
        stream_hevc_param_sets_ = std::move(param_sets);
        SPDLOG_INFO("已缓存码流内 HEVC VPS/SPS/PPS bytes={}，后续解码器重建优先使用",
                    stream_hevc_param_sets_.size());
    }
}

/**
 * @brief 从单个 AU 的首个 NAL 推断 HEVC NAL 类型（静态辅助函数）。
 * @param payload 以 4 字节或 3 字节起始码开头的 AU。
 * @return NAL 类型（0~63）；长度不足或找不到起始码时返回 -1。
 * @note 只适用于 HEVC 的两字节 NAL 头（>>1 & 0x3F）；H264 的取值需要另行解析。
 */
int VideoDecoder::get_nal_type(const std::vector<uint8_t> &payload) {
    if (payload.size() < 4) return -1;
    std::size_t offset = std::string::npos;
    if (payload[0] == 0 && payload[1] == 0 && payload[2] == 0 && payload[3] == 1) {
        offset = 4;
    } else if (payload[0] == 0 && payload[1] == 0 && payload[2] == 1) {
        offset = 3;
    }
    if (offset == std::string::npos || payload.size() <= offset) return -1;
    return (payload[offset] >> 1) & 0x3F;
}

/**
 * @brief 硬件解码路径发送失败后，强制以软解重新打开当前 codec。
 * @return true 表示软解已就绪，调用方应重试当前 AU；false 表示无法回退（codec 未知或打开失败）。
 * @note 只在检测到硬件解码器时才应调用；重复调用由 software_fallback_attempted_ 拦截。
 */
bool VideoDecoder::ReinitializeWithSoftwareDecoder() {
    if (codec_ == VideoCodec::Unknown) return false;
    SPDLOG_WARN("硬件解码发送失败，尝试 {} 软件解码器", ToString(codec_));
    return OpenCodec(codec_, true);
}

/**
 * @brief 把 avcodec_receive_frame 取出的帧交给上层，并回收该帧引用。
 * @param reassembled_at 该 AU 的重组完成时刻，用于帧龄统计。
 * @note 回调返回后立即 av_frame_unref：AVFrame 是解码器复用对象，不 unref 就无法取下一帧。
 *       因此回调里不能保存 frame 指针，需要留存必须自行拷贝数据。
 */
void VideoDecoder::HandleDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    perf::RecordDecodedFrame(reassembled_at);
    if (frame_callback) frame_callback(decoded_frame, reassembled_at);
    av_frame_unref(decoded_frame);
}

/**
 * @brief 向解码器送一个 packet 并同步取完所有可用帧。
 * @param input_packet 待解码 packet（数据由调用方持有，函数内不改其归属）。
 * @param reassembled_at 该 AU 的重组完成时刻，用于帧龄统计。
 * @param allow_software_fallback 是否允许在硬解发送失败时切换软解。
 * @return true 表示本 packet 已处理完（可能没有输出帧）；false 表示已重建为软解，
 *         调用方必须以同一 AU 重新走解析/发送流程。
 * @note 返回 false 时不代表失败，只表示"需要重来一次"，这是硬解→软解回退的唯一出口。
 */
bool VideoDecoder::SendAndReceive(AVPacket *input_packet,
                                  const std::chrono::steady_clock::time_point reassembled_at,
                                  const bool allow_software_fallback) {
    int ret = avcodec_send_packet(av_codec_context, input_packet);
    if (ret == AVERROR(EAGAIN)) {
        // 先排空输出再重发一次，避免直接丢掉完整 AU。
        while (true) {
            const int receive_ret = avcodec_receive_frame(av_codec_context, decoded_frame);
            if (receive_ret == AVERROR(EAGAIN) || receive_ret == AVERROR_EOF) break;
            if (receive_ret < 0) {
                perf::AddVideoCounter(VideoCounter::DecodeErrors);
                break;
            }
            HandleDecodedFrame(reassembled_at);
        }
        ret = avcodec_send_packet(av_codec_context, input_packet);
    }
    if (ret < 0) {
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            SPDLOG_ERROR("发送包到解码器失败 ret={} error={}", ret, FfError(ret));
            waiting_keyframe_ = true;
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            if (allow_software_fallback && is_hardware_decoder_ &&
                !software_fallback_attempted_ && ReinitializeWithSoftwareDecoder()) {
                // 调用方用同一 AU 递归重试；这里返回 false 即"请重来"，不是解码失败。
                return false;
            }
        }
        return true;
    }

    while (true) {
        ret = avcodec_receive_frame(av_codec_context, decoded_frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) {
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            SPDLOG_ERROR("解码错误 ret={} error={}", ret, FfError(ret));
            waiting_keyframe_ = true;
            break;
        }
        waiting_keyframe_ = false;
        HandleDecodedFrame(reassembled_at);
    }
    return true;
}

// 兼容入口：以"现在"作为重组完成时刻调用 decode_frame_at。
void VideoDecoder::decode_frame(const std::vector<uint8_t> &frame) {
    decode_frame_at(frame, std::chrono::steady_clock::now());
}

/**
 * @brief 解码一个完整 AU：经 parser 切成 packet 后逐包送解码器并回调输出帧。
 * @param frame 完整访问单元（重组器产出的字节，调用方持有）。
 * @param reassembled_at 该 AU 的重组完成时刻（用于帧龄统计，缺省由 decode_frame 填"现在"）。
 * @note 只在解码线程调用；解码器未就绪时静默返回（由上层负责报错与等待关键帧）。
 * @note RAII 计时器在函数返回（含提前 return）时统一上报耗时，避免漏记异常路径。
 */
void VideoDecoder::decode_frame_at(const std::vector<uint8_t> &frame,
                                   const std::chrono::steady_clock::time_point reassembled_at) {
    // 作用域计时器：析构时把累计的解析+发送耗时一次性上报给性能统计。
    struct DecodeTimer {
        double milliseconds = 0.0;
        ~DecodeTimer() { perf::RecordDecode(milliseconds); }
    } decode_timer;

    if (!is_available_ || av_codec_context == nullptr || packet == nullptr) {
        return;
    }

    const std::uint8_t *data = frame.data();
    int size = static_cast<int>(frame.size());

    // 无 parser（典型为完整 JPEG）时，一个 AU 直接作为一个 packet。
    // 注意：packet->data 指向 frame 的内部存储，未做拷贝，因此必须在 frame 生命周期内完成发送。
    if (av_parser_context == nullptr) {
        av_packet_unref(packet);
        packet->data = const_cast<std::uint8_t *>(frame.data());
        packet->size = size;
        SendAndReceive(packet, reassembled_at, true);
        return;
    }

    // 循环消耗整个 AU：parser 可能缓存部分字节等下一个 AU，因此以 consumed 而非 parsed_size 推进。
    while (size > 0) {
        std::uint8_t *parsed_data = nullptr;
        int parsed_size = 0;
        const auto parse_start = std::chrono::steady_clock::now();
        const int consumed = av_parser_parse2(
            av_parser_context, av_codec_context, &parsed_data, &parsed_size,
            data, size, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        decode_timer.milliseconds += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - parse_start).count();
        if (consumed < 0) {
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            SPDLOG_ERROR("视频码流解析错误 ret={} remaining={}", consumed, size);
            break;
        }
        data += consumed;
        size -= consumed;
        if (parsed_size > 0) {
            av_packet_unref(packet);
            packet->data = parsed_data;
            packet->size = parsed_size;
            const auto send_start = std::chrono::steady_clock::now();
            const bool keep_going = SendAndReceive(packet, reassembled_at, true);
            decode_timer.milliseconds += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - send_start).count();
            if (!keep_going) {
                // 硬解已重建：递归重解当前完整 AU，避免旧 parser 状态残留。
                // 递归只有一次：software_fallback_attempted_ 阻止再次回退。
                decode_frame_at(frame, reassembled_at);
                return;
            }
        }
    }
    perf::RecordPipelineState(codec_, config_.codec_mode, is_available_, waiting_keyframe_);
}

}  // namespace RoboGo::video
