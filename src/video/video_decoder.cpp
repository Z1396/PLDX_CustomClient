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

std::string FfError(const int code) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buffer, sizeof(buffer));
    return buffer;
}

AVCodecID CodecId(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return AV_CODEC_ID_HEVC;
        case VideoCodec::H264: return AV_CODEC_ID_H264;
        case VideoCodec::Jpeg: return AV_CODEC_ID_MJPEG;
        case VideoCodec::Unknown: break;
    }
    return AV_CODEC_ID_NONE;
}

const char *DecoderName(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::H264: return "h264";
        case VideoCodec::Jpeg: return "mjpeg";
        case VideoCodec::Unknown: break;
    }
    return nullptr;
}

#ifdef _WIN32
bool CodecSupportsD3d11va(const AVCodec *codec) {
    if (codec == nullptr) return false;
    for (int index = 0;; ++index) {
        const AVCodecHWConfig *config = avcodec_get_hw_config(codec, index);
        if (config == nullptr) break;
        if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
            config->device_type == AV_HWDEVICE_TYPE_D3D11VA) {
            return true;
        }
    }
    return false;
}
#endif

}  // namespace

VideoDecoder::VideoDecoder(const FrameCallback &frame_callback,
                           const VideoDecoderConfig &config)
    : frame_callback(frame_callback), config_(config) {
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

std::vector<std::uint8_t> VideoDecoder::active_extradata() const {
    if (av_codec_context == nullptr || av_codec_context->extradata == nullptr ||
        av_codec_context->extradata_size <= 0) {
        return {};
    }
    const auto *begin = av_codec_context->extradata;
    return {begin, begin + av_codec_context->extradata_size};
}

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

std::vector<std::uint8_t> VideoDecoder::EffectiveHevcParamSets() const {
    if (!stream_hevc_param_sets_.empty()) return stream_hevc_param_sets_;
    if (config_.use_builtin_hevc_param_sets || !config_.injected_hevc_param_sets.empty()) {
        return config_.injected_hevc_param_sets;
    }
    return {};
}

bool VideoDecoder::OpenCodec(const VideoCodec codec, const bool software_only) {
    const AVCodec *generic = avcodec_find_decoder_by_name(DecoderName(codec));
    if (generic == nullptr) generic = avcodec_find_decoder(CodecId(codec));
    if (generic == nullptr) {
        SetError("找不到 " + std::string(ToString(codec)) + " 解码器");
        return false;
    }

    auto open_context = [&](const AVCodec *selected, const bool hardware) -> bool {
        AVCodecContext *context = avcodec_alloc_context3(selected);
        if (context == nullptr) return false;
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        context->flags2 |= AV_CODEC_FLAG2_FAST;
        if (codec == VideoCodec::Hevc) {
            const auto extradata = EffectiveHevcParamSets();
            if (!extradata.empty()) {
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

    if (codec == VideoCodec::Hevc && !software_only) {
#ifdef _WIN32
        if (CodecSupportsD3d11va(generic) &&
            av_hwdevice_ctx_create(&hw_device_context, AV_HWDEVICE_TYPE_D3D11VA,
                                   nullptr, nullptr, 0) >= 0) {
            AVCodecContext *context = avcodec_alloc_context3(generic);
            if (context != nullptr) {
                context->hw_device_ctx = av_buffer_ref(hw_device_context);
                context->flags |= AV_CODEC_FLAG_LOW_DELAY;
                context->flags2 |= AV_CODEC_FLAG2_FAST;
                if (avcodec_open2(context, generic, nullptr) >= 0) {
                    av_codec_context = context;
                    opened_decoder_name_ = generic->name;
                    is_hardware_decoder_ = true;
                    opened = true;
                } else {
                    avcodec_free_context(&context);
                }
            }
        }
#endif
        if (!opened) {
            if (const AVCodec *cuvid = avcodec_find_decoder_by_name("hevc_cuvid");
                cuvid != nullptr && open_context(cuvid, true)) {
                opened = true;
            }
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
    transfer_frame = av_frame_alloc();
    if (packet == nullptr || decoded_frame == nullptr || transfer_frame == nullptr) {
        CloseCodec();
        SetError("分配 AVPacket/AVFrame 失败");
        return false;
    }

    is_available_ = true;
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

bool VideoDecoder::Reset() {
    const VideoCodec requested = codec_;
    if (requested == VideoCodec::Unknown) return false;
    waiting_keyframe_ = true;
    const bool reopened = OpenCodec(requested, false);
    if (!reopened) SetError(last_error_);
    return reopened;
}

void VideoDecoder::CloseCodec() {
    if (av_parser_context != nullptr) {
        av_parser_close(av_parser_context);
        av_parser_context = nullptr;
    }
    if (av_codec_context != nullptr) avcodec_free_context(&av_codec_context);
    if (packet != nullptr) av_packet_free(&packet);
    if (decoded_frame != nullptr) av_frame_free(&decoded_frame);
    if (transfer_frame != nullptr) av_frame_free(&transfer_frame);
    if (hw_device_context != nullptr) av_buffer_unref(&hw_device_context);
    is_available_ = false;
    is_hardware_decoder_ = false;
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

void VideoDecoder::SetError(const std::string &error) {
    last_error_ = error;
    SPDLOG_ERROR("{}", error);
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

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

bool VideoDecoder::ReinitializeWithSoftwareDecoder() {
    if (codec_ == VideoCodec::Unknown) return false;
    SPDLOG_WARN("硬件解码发送失败，尝试 {} 软件解码器", ToString(codec_));
    return OpenCodec(codec_, true);
}

void VideoDecoder::HandleDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    if (decoded_frame->format == AV_PIX_FMT_D3D11) {
        av_frame_unref(transfer_frame);
        if (av_hwframe_transfer_data(transfer_frame, decoded_frame, 0) < 0) {
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            SPDLOG_ERROR("D3D11 解码帧拷回系统内存失败");
            av_frame_unref(decoded_frame);
            return;
        }
        perf::RecordDecodedFrame(reassembled_at);
        if (frame_callback) frame_callback(transfer_frame, reassembled_at);
        av_frame_unref(transfer_frame);
    } else {
        perf::RecordDecodedFrame(reassembled_at);
        if (frame_callback) frame_callback(decoded_frame, reassembled_at);
    }
    av_frame_unref(decoded_frame);
}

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
                return false;  // 调用方用同一 AU 递归重试。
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

void VideoDecoder::decode_frame(const std::vector<uint8_t> &frame) {
    decode_frame_at(frame, std::chrono::steady_clock::now());
}

void VideoDecoder::decode_frame_at(const std::vector<uint8_t> &frame,
                                   const std::chrono::steady_clock::time_point reassembled_at) {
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
    if (av_parser_context == nullptr) {
        av_packet_unref(packet);
        packet->data = const_cast<std::uint8_t *>(frame.data());
        packet->size = size;
        SendAndReceive(packet, reassembled_at, true);
        return;
    }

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
                decode_frame_at(frame, reassembled_at);
                return;
            }
        }
    }
    perf::RecordPipelineState(codec_, config_.codec_mode, is_available_, waiting_keyframe_);
}

}  // namespace RoboGo::video
