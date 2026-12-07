// video_decoder.hpp：HEVC/H264/JPEG 解码、Annex-B parser、参数集兜底与重建。
#pragma once

#include <pch.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

#include "video/video_types.hpp"
namespace RoboGo::video {

struct VideoDecoderConfig {
    CodecMode codec_mode = CodecMode::Hevc;  // 已批准规格默认 HEVC。
    bool use_builtin_hevc_param_sets = true; // --no-hevc-param-sets 可关闭兜底。
    std::string hevc_param_sets_file;        // 非空时优先于内嵌资源；读取失败是配置错误。
    std::vector<std::uint8_t> injected_hevc_param_sets; // 测试/维护代码直接注入，优先级最高。
};

class VideoDecoder {
public:
    using FrameCallback = std::function<void(const AVFrame *frame,
                                             std::chrono::steady_clock::time_point reassembled_at)>;

    explicit VideoDecoder(const FrameCallback &frame_callback,
                          const VideoDecoderConfig &config = {});
    ~VideoDecoder();

    [[nodiscard]] bool is_available() const { return is_available_; }
    [[nodiscard]] const std::string &last_error() const { return last_error_; }
    [[nodiscard]] VideoCodec codec() const { return codec_; }
    [[nodiscard]] CodecMode codec_mode() const { return config_.codec_mode; }
    [[nodiscard]] bool waiting_keyframe() const { return waiting_keyframe_; }
    [[nodiscard]] bool has_hevc_fallback() const {
        return codec_ == VideoCodec::Hevc && !EffectiveHevcParamSets().empty();
    }
    // 当前已打开 context 的 extradata 副本；用于诊断与自动化验收。
    [[nodiscard]] std::vector<std::uint8_t> active_extradata() const;

    // Auto 模式探测到新 codec 时调用；相同 codec 不重建。返回是否可用。
    bool SetCodec(VideoCodec codec);

    // 清空 parser/解码器并按当前 codec 重开；用于切换、严重错误和测试注入。
    bool Reset();

    void SetWaitingKeyframe(bool waiting) { waiting_keyframe_ = waiting; }

    // 码流内 VPS/SPS/PPS 的缓存只用于下次重建；不会每帧覆盖活跃 context。
    void ObserveInBandParameterSets(std::span<const std::uint8_t> frame);

    void decode_frame(const std::vector<uint8_t> &frame);
    void decode_frame_at(const std::vector<uint8_t> &frame,
                         std::chrono::steady_clock::time_point reassembled_at);

    bool ReinitializeWithSoftwareDecoder();

    static int get_nal_type(const std::vector<uint8_t> &payload);

    // 仅检查编译进当前 FFmpeg 的 decoder/parser；真正 avcodec_open2 仍会给出最终结果。
    static bool IsCodecCompiled(VideoCodec codec, std::string *detail = nullptr);
    static bool ValidateStartupMode(CodecMode mode, std::string *detail = nullptr);
    static bool ReadHevcParamSetsFile(const std::string &path,
                                      std::vector<std::uint8_t> &data,
                                      std::string &error);

private:
    bool OpenCodec(VideoCodec codec, bool software_only);
    void CloseCodec();
    bool OpenParser(VideoCodec codec);
    bool SendAndReceive(AVPacket *packet,
                        std::chrono::steady_clock::time_point reassembled_at,
                        bool allow_software_fallback);
    void HandleDecodedFrame(std::chrono::steady_clock::time_point reassembled_at);
    void SetError(const std::string &error);
    std::vector<std::uint8_t> EffectiveHevcParamSets() const;

    AVCodecContext *av_codec_context = nullptr;
    AVCodecParserContext *av_parser_context = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *decoded_frame = nullptr;
    AVFrame *transfer_frame = nullptr;
    AVBufferRef *hw_device_context = nullptr;

    FrameCallback frame_callback;
    VideoDecoderConfig config_;
    VideoCodec codec_ = VideoCodec::Unknown;
    bool is_hardware_decoder_ = false;
    bool is_available_ = false;
    bool waiting_keyframe_ = true;
    bool software_fallback_attempted_ = false;
    std::string last_error_;
    std::vector<std::uint8_t> stream_hevc_param_sets_;
    std::string opened_decoder_name_;
};

}  // namespace RoboGo::video
