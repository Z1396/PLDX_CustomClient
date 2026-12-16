// video_decoder.hpp：HEVC/H264/JPEG 解码、Annex-B parser、参数集兜底与重建。
//
// 职责：把重组器交付的完整访问单元（AU）解析为 AVPacket，调用 FFmpeg 解码，
// 并在解码线程内把 AVFrame 同步交给上层；本文件只声明配置、回调和生命周期接口。
// 线程模型：VideoDecoder 自身不加锁。除构造/析构及只读诊断接口的跨线程调用外，
// SetCodec/Reset/decode_frame_at 等状态变更都由 VideoStreamManager 的唯一解码线程串行执行。
// 关键不变量：AVCodecContext、AVCodecParserContext、AVPacket、AVFrame 由本对象独占；
// 打开失败或 CloseCodec 后全部为空且 is_available_=false。AVFrame 仅在帧回调期间有效。
#pragma once

// 预编译头：标准库、spdlog 以及项目常用类型；不得依赖 pch 之外的隐式声明。
#include <pch.hpp>
// FFmpeg C 接口需要关闭 C++ 名称修饰，按 C 链接引入。
extern "C" {
// AVCodecContext、AVCodecParserContext、AVPacket、AVFrame 及编解码 API。
#include <libavcodec/avcodec.h>
// av_strerror：把 FFmpeg 错误码转成描述文本。
#include <libavutil/error.h>
// 图像行宽、尺寸与缓冲区相关工具；当前头文件保留模块统一依赖。
#include <libavutil/imgutils.h>
// av_mallocz 等 FFmpeg 内存分配/释放接口。
#include <libavutil/mem.h>
// SwsContext 及像素格式转换接口；解码回调本身不执行色彩转换。
#include <libswscale/swscale.h>
}

// VideoCodec、CodecMode、VideoCounter 与 HEVC 参数集辅助函数。
#include "video/video_types.hpp"
namespace RoboGo::video {

/**
 * @brief 视频解码器启动与重建配置。
 * @note 字段会被复制进 VideoDecoder；外部文件只在构造阶段读取一次。
 */
struct VideoDecoderConfig {
    // 启动 codec 模式；已批准规格默认 HEVC，Auto 表示等待完整 AU 后探测。
    CodecMode codec_mode = CodecMode::Hevc;
    // 是否允许使用内置 HEVC VPS/SPS/PPS；命令行 --no-hevc-param-sets 可关闭。
    bool use_builtin_hevc_param_sets = true;
    // 非空时优先从该 Annex-B 文件读取参数集；读取失败属于配置错误并使解码器不可用。
    std::string hevc_param_sets_file;
    // 测试/维护代码直接注入的参数集；未提供外部文件时优先于内嵌资源。
    std::vector<std::uint8_t> injected_hevc_param_sets;
    // 软解线程数：0=自动（硬件核数一半并限制在 2~4），>0 时再限制到 1~16。
    int software_threads = 0;
};

/**
 * @brief FFmpeg 视频解码器封装：parser、解码器、帧/包对象及 HEVC 参数集缓存。
 * @note 不可复制（内部持有裸资源指针）；生命周期由 VideoStreamManager 管理。
 */
class VideoDecoder {
public:  // 公开接口区：供流管理、诊断和配置代码使用。
    /**
     * @brief 解码帧同步回调类型。
     * @param frame 解码器内部 AVFrame，仅在本次回调及 HandleDecodedFrame 返回前有效。
     * @param reassembled_at 对应压缩 AU 的重组完成时刻，用于解码/显示帧龄统计。
     * @warning 回调不得保存 frame 指针；需要跨线程或跨帧使用时必须自行拷贝/转移图像数据。
     */
    using FrameCallback = std::function<void(const AVFrame *frame,
                                             std::chrono::steady_clock::time_point reassembled_at)>;  // 回调第二参数为 AU 重组完成的稳态时刻。

    /**
     * @brief 保存回调与配置；固定 codec 模式立即打开，Auto 模式延迟到探测成功。
     * @param frame_callback 解码输出回调，可以为空（此时只解码、不向上层交付）。
     * @param config codec、HEVC 参数集来源和软解线程配置。
     */
    explicit VideoDecoder(const FrameCallback &frame_callback,
                          const VideoDecoderConfig &config = {});  // 第二参数默认使用 VideoDecoderConfig 的默认配置。
    // 析构释放 parser、codec context、packet、frame；调用方须先停止解码线程。
    ~VideoDecoder();

    // 返回解码器及 parser/packet/frame 是否全部就绪；跨线程只读诊断，不作为同步依据。
    [[nodiscard]] bool is_available() const { return is_available_; }
    // 返回最近一次错误文本；字符串由对象持有，调用方不得跨对象生命周期保存引用。
    [[nodiscard]] const std::string &last_error() const { return last_error_; }
    // 返回当前期望/已选择的 codec；Auto 探测前为 Unknown，CloseCodec 不清空它。
    [[nodiscard]] VideoCodec codec() const { return codec_; }
    // 返回启动配置中的 codec 模式；SetCodec 不会改变该模式。
    [[nodiscard]] CodecMode codec_mode() const { return config_.codec_mode; }
    // 是否正在等待关键帧/恢复点；由流管理和解码错误路径共同维护。
    [[nodiscard]] bool waiting_keyframe() const { return waiting_keyframe_; }
    // 当前 HEVC 是否存在可注入的码流内或兜底参数集；非 HEVC 恒为 false。
    [[nodiscard]] bool has_hevc_fallback() const {
        return codec_ == VideoCodec::Hevc && !EffectiveHevcParamSets().empty();  // 只有 HEVC 且有效参数集非空时才允许兜底起解。
    }
    // 当前已打开 context 的 extradata 副本；用于诊断与自动化验收。
    [[nodiscard]] std::vector<std::uint8_t> active_extradata() const;

    /**
     * @brief Auto 模式探测到新 codec 时切换；相同 codec 且可用时不重建。
     * @param codec 目标格式，Unknown 会被拒绝。
     * @return true=当前解码器可用；false=缺少解码器/parser 或打开失败。
     */
    bool SetCodec(VideoCodec codec);

    /**
     * @brief 清空 parser/参考链并按当前 codec 重开，用于严重错误、切流和测试注入。
     * @return true=重开成功；false=尚未选择 codec 或重开失败。
     */
    bool Reset();

    // 设置等待恢复点标志；仅改变上层状态，不会主动清空 FFmpeg 参考帧。
    void SetWaitingKeyframe(bool waiting) { waiting_keyframe_ = waiting; }

    // 缓存码流内 VPS/SPS/PPS，只供下次 OpenCodec 使用，不重建活跃 context。
    void ObserveInBandParameterSets(std::span<const std::uint8_t> frame);

    // 兼容入口：以调用当下作为重组完成时刻解码完整 AU。
    void decode_frame(const std::vector<uint8_t> &frame);
    // 解码完整 AU，并把重组完成时刻透传到每个输出帧回调。
    void decode_frame_at(const std::vector<uint8_t> &frame,
                         std::chrono::steady_clock::time_point reassembled_at);  // 解码调用显式接收重组完成时刻。

    // 硬解发送失败后强制以软件解码器重开当前 codec；是否允许重试由调用方状态控制。
    bool ReinitializeWithSoftwareDecoder();

    // 读取 Annex-B AU 首个 NAL 的 HEVC 类型；格式证据不足时返回 -1。
    static int get_nal_type(const std::vector<uint8_t> &payload);

    // 仅检查编译进当前 FFmpeg 的 decoder/parser；真正 avcodec_open2 仍会给出最终结果。
    static bool IsCodecCompiled(VideoCodec codec, std::string *detail = nullptr);
    // 校验启动模式；Auto 至少要求一种受支持 codec 可用，其他模式检查对应 codec。
    static bool ValidateStartupMode(CodecMode mode, std::string *detail = nullptr);
    // 读取并基本校验外部 HEVC Annex-B 参数集文件；失败时写 error 且返回 false。
    static bool ReadHevcParamSetsFile(const std::string &path,
                                      std::vector<std::uint8_t> &data,  // 输出参数集字节的拥有权 vector。
                                      std::string &error);  // 失败时通过 error 返回可读原因。

private:  // 私有实现区：FFmpeg 资源与解码状态仅由本类管理。
    // 分配并打开指定 codec；software_only=true 时跳过 hevc_cuvid，直接走通用软解。
    bool OpenCodec(VideoCodec codec, bool software_only);
    // 幂等释放全部 FFmpeg 资源，并把可用性、硬解标志和管线状态刷新为关闭。
    void CloseCodec();
    // 为 HEVC/H264/MJPEG 初始化 parser；仅 JPEG 允许 parser 不存在。
    bool OpenParser(VideoCodec codec);
    // 发送一个 packet 并排空输出；返回 false 表示已切软解，需要用原 AU 重新解析发送。
    bool SendAndReceive(AVPacket *packet,
                        std::chrono::steady_clock::time_point reassembled_at,  // 输入 AU 的重组时刻，用于输出帧统计。
                        bool allow_software_fallback);  // 是否允许硬解发送失败后重建为软解。
    // 上报解码事件、执行帧回调，然后 unref decoded_frame，供下一次 receive 复用。
    void HandleDecodedFrame(std::chrono::steady_clock::time_point reassembled_at);
    // 记录最近错误并上报“不可用/等待关键帧”的管线快照。
    void SetError(const std::string &error);
    // 返回当前生效的 HEVC 参数集：码流内缓存优先，其次注入/外部/内嵌兜底。
    std::vector<std::uint8_t> EffectiveHevcParamSets() const;

    // FFmpeg 解码上下文；nullptr 表示未打开或已关闭。
    AVCodecContext *av_codec_context = nullptr;
    // Annex-B 解析上下文；JPEG 无 parser 时允许为 nullptr，此时整个 AU 直接发送。
    AVCodecParserContext *av_parser_context = nullptr;
    // 复用的 packet；data 可临时指向调用方 AU 或 parser 内部缓冲，不拥有这些字节。
    AVPacket *packet = nullptr;
    // 复用的解码输出帧；每次回调后必须 av_frame_unref。
    AVFrame *decoded_frame = nullptr;

    // 上层帧回调；可能为空，调用前需要判空。
    FrameCallback frame_callback;
    // 构造时复制的配置；软件线程数、参数集来源和 codec 模式均保存在这里。
    VideoDecoderConfig config_;
    // 当前选择的 codec；Unknown 表示尚未探测/选择，CloseCodec 不重置它。
    VideoCodec codec_ = VideoCodec::Unknown;
    // 活跃 context 是否为 HEVC NVDEC/CUVID 硬解；用于决定发送失败后能否尝试软解。
    bool is_hardware_decoder_ = false;
    // 所有解码资源已成功打开、可以接受 AU 时为 true。
    bool is_available_ = false;
    // 是否等待恢复点；解码出帧时清除，发送/接收严重错误时重新置位。
    bool waiting_keyframe_ = true;
    // 本次 OpenCodec 生命周期内是否已经执行过软解回退，防止递归反复重建。
    bool software_fallback_attempted_ = false;
    // 最近一次错误描述；成功 OpenCodec 后清空。
    std::string last_error_;
    // 从码流内 AU 提取的最近一组 VPS/SPS/PPS，优先于固定兜底参数集。
    std::vector<std::uint8_t> stream_hevc_param_sets_;
    // 实际打开的 FFmpeg decoder 名称（如 hevc_cuvid/hevc），仅用于日志。
    std::string opened_decoder_name_;
};

}  // namespace RoboGo::video
