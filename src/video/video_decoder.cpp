// video_decoder.cpp：FFmpeg 解码器生命周期、Annex-B parser 驱动与软解回退。
//
// 上游：VideoStreamManager 在解码线程把完整 AU 交给 decode_frame_at；
// 下游：解出的 AVFrame 通过回调交给显示侧，回调返回后立即 unref 回收。
// 线程约束：本类不带锁；构造/析构发生在创建 VideoStreamManager 的线程，其余方法
// 都在解码线程调用，生命周期内不会出现两个线程同时访问。
// 资源生命周期：AVCodecContext/AVParserContext/AVPacket/AVFrame 全部由本类独占，
// 统一在 CloseCodec() 释放；重建解码器时先关后开，不留半初始化状态。
// 本类声明与 VideoDecoderConfig；对应实现文件优先包含自身头文件以检查接口完整性。
#include "video_decoder.hpp"
// 解码错误、关键帧等待、解码器重置和帧龄等全链路性能计数。
#include "app/perf_stats.hpp"
// 硬件设备上下文接口；当前路径只按名称尝试 hevc_cuvid，不显式创建或配置 hwdevice。
#include <libavutil/hwcontext.h>

// 由 CMake add_embedded_resource 生成；94B 原始 Annex-B VPS/SPS/PPS。
// 资源来源：BUAA-Transistor-alg/RM2027-CustomTerminal-CommunicationBackend
// 的 assets/param_sets_2026.h265（Copyright (c) 2026 huhu233，MIT）。
// 该向量来自一次 2026 流启动，和原分辨率/编码器参数绑定，仅用于晚启动兜底；
// 码流内参数优先，官方流分辨率变化后必须用 --hevc-param-sets 重新抓取替换。
#include "embedded_hevc_param_sets_2026.h"

// 所有视频管线类型都位于 RoboGo::video，避免与 UI、IO 层符号冲突。
namespace RoboGo::video {
// 性能统计命名空间别名，缩短视频热路径中的调用。
namespace perf = RoboGo::app::perf;

// 匿名命名空间：只供本翻译单元使用的错误文本、codec 映射和名称查找辅助函数。
namespace {

/**
 * @brief 把 FFmpeg 错误码转换为可读字符串。
 * @param code FFmpeg 返回的错误码。
 * @return 错误描述；查询失败时缓冲保持为空字符串。
 */
// 把 FFmpeg 负错误码转成可读文本，用于日志；返回的字符串带 FFmpeg 的错误描述。
std::string FfError(const int code) {
    // 零初始化错误文本缓冲，确保 av_strerror 未写入时仍是合法 C 字符串。
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    // 查询错误码对应的描述；返回值在这里不影响后续日志流程。
    av_strerror(code, buffer, sizeof(buffer));
    // 隐式把 char 数组构造成 std::string 返回。
    return buffer;
}

/**
 * @brief 将项目 codec 枚举映射为 FFmpeg AVCodecID。
 * @param codec 项目视频格式。
 * @return 对应 ID；Unknown 返回 AV_CODEC_ID_NONE。
 */
// VideoCodec → FFmpeg 的 AVCodecID；Unknown 映射为 NONE（调用方需先过滤）。
AVCodecID CodecId(const VideoCodec codec) {
    // 穷举项目支持的三种格式，编译器可检查后续新增枚举是否处理。
    switch (codec) {
        // H.265/HEVC 使用 FFmpeg 的 HEVC codec ID。
        case VideoCodec::Hevc: return AV_CODEC_ID_HEVC;
        // H.264/AVC 使用 H264 codec ID。
        case VideoCodec::H264: return AV_CODEC_ID_H264;
        // 项目中的 JPEG 实际按 Motion-JPEG（MJPEG）解码。
        case VideoCodec::Jpeg: return AV_CODEC_ID_MJPEG;
        // Unknown 没有对应 ID，跳出 switch 后统一返回 NONE。
        case VideoCodec::Unknown: break;
    }
    // 无法映射时返回 FFmpeg 的“无 codec”标识。
    return AV_CODEC_ID_NONE;
}

/**
 * @brief 将项目 codec 映射为通用 FFmpeg 解码器名称。
 * @param codec 项目视频格式。
 * @return 静态名称；Unknown 返回 nullptr。
 */
// VideoCodec → FFmpeg 解码器名称（hevc/h264/mjpeg），供按名查找使用；Unknown 返回 nullptr。
const char *DecoderName(const VideoCodec codec) {
    // 名称用于优先查找通用软件解码器，也会出现在错误信息中。
    switch (codec) {
        // 通用 HEVC 软件解码器名称。
        case VideoCodec::Hevc: return "hevc";
        // 通用 H.264 软件解码器名称。
        case VideoCodec::H264: return "h264";
        // 通用 MJPEG 软件解码器名称。
        case VideoCodec::Jpeg: return "mjpeg";
        // Unknown 没有可查找的名称，跳出后返回空指针。
        case VideoCodec::Unknown: break;
    }
    // 空指针使调用方可以回退到按 AVCodecID 查找。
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
                           // 参数续行：解码器构造配置。
                           const VideoDecoderConfig &config)
    // 初始化回调与配置成员。
    : frame_callback(frame_callback), config_(config) {
    // HEVC 参数集兜底来源优先级：外部文件 > 程序化注入 > 内嵌 2026 测试向量；
    // 三者都不可用时退化为只依赖码流内 VPS/SPS/PPS（晚启动可能等不到关键帧）。
    // 外部文件路径非空即显式选择文件来源，即使同时存在程序化注入也不使用后者。
    if (!config_.hevc_param_sets_file.empty()) {
        // 先读到临时 vector，只有完整成功才替换配置中的注入数据。
        std::vector<std::uint8_t> external;
        // 接收打开、读取为空或不含参数集 NAL 的具体原因。
        std::string error;
        // 文件不可读或基本校验失败属于配置错误，不能静默改用其他参数集来源。
        if (!ReadHevcParamSetsFile(config_.hevc_param_sets_file, external, error)) {
            // 保存错误并上报不可用状态。
            SetError(error);
            // 再输出一条错误日志；SetError 本身也会记录同一条错误。
            SPDLOG_ERROR("{}", error);
            // 提前结束构造：不解码器，is_available_ 保持 false。
            return;
        }
        // 读取成功后移动到配置中，避免复制整段参数集。
        config_.injected_hevc_param_sets = std::move(external);
        // 记录实际路径与字节数，便于确认现场使用的参数集版本。
        SPDLOG_INFO("HEVC 参数集使用外部文件 path={} bytes={}",
                    // 日志参数：外部参数集文件路径与已注入数量。
                    config_.hevc_param_sets_file, config_.injected_hevc_param_sets.size());
    // 外部文件路径为空时，进入程序化注入数据的来源判断。
    } else if (!config_.injected_hevc_param_sets.empty()) {
        // 外部文件未配置且存在程序化注入：选择调用方提供的参数集。
        // 没有外部文件时，保留调用方直接注入的数据，不读取内嵌资源。
        SPDLOG_INFO("HEVC 参数集使用程序化注入 bytes={}", config_.injected_hevc_param_sets.size());
    // 外部文件和程序化注入均无数据时，判断是否允许内置兜底。
    } else if (config_.use_builtin_hevc_param_sets) {
        // 前两个来源均不可用且允许内置兜底：复制编译进二进制的 2026 测试向量。
        // 未提供任何外部数据且允许内置兜底：复制生成资源数组到可持有、可返回的 vector。
        config_.injected_hevc_param_sets.assign(
            // 待注入的内嵌 2026 HEVC 参数集起始地址。
            embedded_hevc_param_sets_2026_data,
            // 待注入的内嵌参数集结束地址（按字节长度）。
            embedded_hevc_param_sets_2026_data + embedded_hevc_param_sets_2026_data_len);
        // 分别记录三类 NAL 是否存在；缺失只通过日志提示，不在此拒绝启动。
        bool vps = false;
        // SPS 存在标志先置 false，由参数集扫描函数按 NAL 类型更新。
        bool sps = false;
        // PPS 存在标志先置 false，由参数集扫描函数按 NAL 类型更新。
        bool pps = false;
        // 检查内嵌向量；显式忽略“是否至少含一种”的返回值，因为这里只关心分项标志。
        (void)ContainsHevcParameterSets(config_.injected_hevc_param_sets, &vps, &sps, &pps);
        // 明确提示该向量是特定流的测试兜底，不代表适配所有分辨率或编码器。
        SPDLOG_INFO("HEVC 参数集使用内嵌 2026 测试向量 bytes={} vps={} sps={} pps={}；"
                    // 日志文本续行：参数集替换提示。
                    "若官方分辨率/编码器参数不同请用 --hevc-param-sets 替换",
                    // 日志参数：注入数量与 VPS/SPS/PPS 字节大小。
                    config_.injected_hevc_param_sets.size(), vps, sps, pps);
    // 无任何外部/注入数据且内置兜底被关闭时，清空固定参数集来源。
    } else if (!config_.use_builtin_hevc_param_sets) {
        // 既没有外部/注入数据，又显式关闭内置兜底：进入仅使用带内参数的分支。
        // 关闭内置兜底且没有外部/注入数据：清空残留，确保 EffectiveHevcParamSets 为空。
        config_.injected_hevc_param_sets.clear();
        // 记录当前只从码流内获取 VPS/SPS/PPS。
        SPDLOG_INFO("HEVC 固定参数集注入已关闭（--no-hevc-param-sets），仅使用码流内参数");
    }

    // Auto 需要等待完整 AU 后才能判断格式；固定模式在构造期直接选择并打开。
    if (config_.codec_mode != CodecMode::Auto) {
        // 把启动枚举映射为实际 codec；非 Hevc/H264 的唯一剩余项按 Jpeg 处理。
        const VideoCodec selected = config_.codec_mode == CodecMode::Hevc ? VideoCodec::Hevc
                                    // 条件续行：H264 分支返回 H264 枚举。
                                    : config_.codec_mode == CodecMode::H264 ? VideoCodec::H264
                                                                             // 否则回退为 MJPEG 枚举。
                                                                             : VideoCodec::Jpeg;
        // 接收 FFmpeg 缺少 decoder/parser 时的可读原因。
        std::string detail;
        // 先做编译期能力检查，避免把“FFmpeg 未编入”误报成普通 avcodec_open2 失败。
        if (!IsCodecCompiled(selected, &detail)) {
            // 保存具体缺失项并刷新管线状态。
            SetError(detail);
            // 启动关键错误：该模式下不会自动改选其他 codec。
            SPDLOG_CRITICAL("视频 codec 不可用：{}", detail);
            // 构造提前结束，对象保留错误信息供上层查询。
            return;
        }
        // 打开所选解码器；失败时 last_error_/性能状态已由内部路径更新。
        if (!SetCodec(selected)) {
            // 记录启动失败，但不向构造函数调用方抛异常。
            SPDLOG_CRITICAL("视频解码器启动失败 codec={} error={}",
                            // 日志参数：选中编解码器与最近错误。
                            ToString(selected), last_error_);
        }
    // 非 Auto 的固定 codec 分支结束；Auto 不在构造期打开解码器。
    } else {
        // codec_mode==Auto：延迟到首个完整 AU 后再探测并打开解码器。
        // Auto 模式不在构造期猜测格式，codec_ 保持 Unknown。
        SPDLOG_INFO("视频 codec=auto：等待完整帧探测；默认不预先打开解码器");
        // 上报“尚未打开、正在等待恢复点”的初始管线状态。
        perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
    }
}

/**
 * @brief 析构并释放全部 FFmpeg 资源。
 * @note 调用方必须先停止/join 解码线程，避免资源释放与解码回调并发。
 */
VideoDecoder::~VideoDecoder() {
    // 统一幂等释放 parser、context、packet 和 frame；调用方必须先 join 解码线程。
    CloseCodec();
}

/**
 * @brief 检查当前 FFmpeg 是否编入了指定 codec 的 decoder（以及非 JPEG 的 parser）。
 * @param codec 待检查的 codec。
 * @param detail 可选输出，失败时写入可读原因（用于日志与启动报错）。
 * @return true 表示 decoder/parser 都存在；false 表示需要重建 FFmpeg 或换 codec。
 * @note 只做存在性检查，不做 avcodec_open2；真正的打开结果仍以 OpenCodec 为准。
 */
bool VideoDecoder::IsCodecCompiled(const VideoCodec codec, std::string *detail) {
    // 先取得 codec ID 与通用解码器名称；Unknown 分别为 NONE/nullptr。
    const AVCodecID id = CodecId(codec);
    // 同时取得通用 decoder 名称，供优先按名查找和日志使用。
    const char *name = DecoderName(codec);
    // 优先按名称查找，避免不同 FFmpeg 构建中默认 decoder 不是预期的通用实现。
    const AVCodec *decoder = name != nullptr ? avcodec_find_decoder_by_name(name) : nullptr;
    // 按名称没找到时再按 codec ID 查找任意可用 decoder。
    if (decoder == nullptr) decoder = avcodec_find_decoder(id);
    // 两种查找都失败：当前 FFmpeg 没有该格式的解码器。
    if (decoder == nullptr) {
        // detail 可选，仅在调用方提供出参时拼接错误说明。
        if (detail != nullptr) {
            // 明确指出是 decoder 缺失，而不是码流或硬件设备错误。
            *detail = "当前 FFmpeg 未包含 " + std::string(ToString(codec)) +
                      // 错误日志文本续行：解码器缺失提示。
                      " 解码器（avcodec_find_decoder 返回空）；需重建 FFmpeg 或改用可用 codec";
        }
        // 能力检查失败。
        return false;
    }
    // HEVC/H264 需要 parser 把任意边界的输入重组为 packet；JPEG 允许直接发送完整帧。
    if (codec != VideoCodec::Jpeg) {
        // 尝试分配 parser；这里只验证存在性，不保留实例。
        AVCodecParserContext *parser = av_parser_init(id);
        // 分配失败说明 parser 未编入或该 ID 不受支持。
        if (parser == nullptr) {
            // 同样只在提供 detail 时写失败原因。
            if (detail != nullptr) {
                *detail = "当前 FFmpeg 未包含 " + std::string(ToString(codec)) + " parser";
            }
            // decoder 虽存在，但当前解码流程要求 parser，因此仍判定不可用。
            return false;
        }
        // 关闭临时 parser，避免能力检查泄漏资源。
        av_parser_close(parser);
    }
    // decoder 以及必需的 parser 均可用；真正打开仍可能因设备/参数等原因失败。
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
    // Auto 允许部分格式缺失，但至少要能解码一种候选格式。
    if (mode == CodecMode::Auto) {
        // 收集不可用格式名称，仅用于警告。
        std::string unsupported;
        // 统计通过检查的 codec 数量。
        std::size_t available = 0;
        // 按固定顺序检查三种格式；初始化列表只用于遍历，不改变任何配置。
        for (const VideoCodec candidate : {VideoCodec::Hevc, VideoCodec::H264, VideoCodec::Jpeg}) {
            // detail 传空：单项缺失先记录名称，不立即让整个 Auto 启动失败。
            if (IsCodecCompiled(candidate)) {
                // 可用格式计数 +1。
                ++available;
            // 当前候选不可用时进入名称收集分支。
            } else {
                // 当前候选格式缺失 decoder/parser，记录其名称供启动警告。
                // 拼接不可用格式名及分隔空格。
                unsupported += ToString(candidate);
                // 追加空格分隔多个格式名，避免日志粘连。
                unsupported += " ";
            }
        }
        // 三种格式全部缺失时，Auto 即使探测成功也无法出图，因此阻止启动。
        if (available == 0) {
            // 调用方需要错误原因时写入通用启动错误。
            if (detail != nullptr) *detail = "FFmpeg 未包含任何受支持的视频解码器";
            // 没有任何可工作的候选解码器。
            return false;
        }
        // 只警告部分缺失：其他格式仍可正常工作，运行时探测到缺失格式再报错。
        if (!unsupported.empty()) {
            // 至少有一种候选可用时只警告缺失项，不阻止 Auto 启动。
            SPDLOG_WARN("auto 模式下以下 codec 不可用：{}；探测到这些格式时会明确报错",
                        // 日志参数：不支持的配置原因。
                        unsupported);
        }
        // 至少一种格式可用，Auto 启动校验通过。
        return true;
    }
    // 固定模式把启动枚举映射为唯一 codec；非 Hevc/H264 的剩余项按 Jpeg 处理。
    const VideoCodec codec = mode == CodecMode::Hevc ? VideoCodec::Hevc
                             // 条件续行：H264 模式映射到 H264。
                             : mode == CodecMode::H264 ? VideoCodec::H264
                                                      // 其他模式映射到 JPEG。
                                                      : VideoCodec::Jpeg;
    // 直接返回该格式的 decoder/parser 能力检查结果，并透传 detail。
    return IsCodecCompiled(codec, detail);
}

/**
 * @brief 复制当前已打开 context 的 extradata（HEVC 参数集）用于诊断与自动化验收。
 * @return 参数集字节副本；解码器未打开或无 extradata 时返回空 vector。
 */
std::vector<std::uint8_t> VideoDecoder::active_extradata() const {
    // context 不存在、extradata 为空或长度非正时都没有可复制的数据。
    if (av_codec_context == nullptr || av_codec_context->extradata == nullptr ||
        // 条件续行：检查 extradata 大小是否有效。
        av_codec_context->extradata_size <= 0) {
        // 返回空 vector，避免对空指针做迭代器区间构造。
        return {};
    }
    // 记录 FFmpeg 分配的参数集起始地址。
    const auto *begin = av_codec_context->extradata;
    // 按 extradata_size 复制字节；返回副本不参与 FFmpeg 的所有权管理。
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
                                         // 参数续行：输出参数集数据缓冲。
                                         std::vector<std::uint8_t> &data,
                                         // 参数续行：解析错误文本输出。
                                         std::string &error) {
    // 以二进制方式打开，避免文本模式转换换行字节而破坏 Annex-B 数据。
    std::ifstream stream(path, std::ios::binary);
    // 打开失败（路径、权限或目录等）时无法继续读取。
    if (!stream) {
        // 写入包含路径的明确配置错误。
        error = "无法打开 HEVC 参数集文件: " + path;
        // 读取失败。
        return false;
    }
    // 用流迭代器读取到文件尾并覆盖 data；字符通过 vector 的 uint8_t 元素转换保存。
    data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    // 空文件不可能包含参数集，直接拒绝。
    if (data.empty()) {
        // 记录空文件错误及路径。
        error = "HEVC 参数集文件为空: " + path;
        // 读取/校验失败。
        return false;
    }
    // 以下三个标志分别表示是否扫描到 HEVC VPS、SPS、PPS。
    bool vps = false;
    // 扫描后用 sps 记录是否出现 NAL 类型 33。
    bool sps = false;
    // 扫描后用 pps 记录是否出现 NAL 类型 34。
    bool pps = false;
    // 至少需要出现三类中的一类；完全没有则说明文件不是所要求的 HEVC 参数集。
    if (!ContainsHevcParameterSets(data, &vps, &sps, &pps)) {
        // NAL 类型 32/33/34 分别对应 VPS/SPS/PPS，写入错误便于现场排查。
        error = "HEVC 参数集文件不含 VPS/SPS/PPS(32/33/34): " + path;
        // 校验失败；已读入的 data 保留，但调用方不会采用。
        return false;
    }
    // 只包含部分参数集时不拒绝：其余参数可能随带内码流到达。
    if (!(vps && sps && pps)) {
        // 警告缺项，但仍把文件内容作为 extradata 交给 FFmpeg 尝试。
        SPDLOG_WARN("HEVC 参数集文件未同时包含 VPS/SPS/PPS path={} vps={} sps={} pps={}",
                    // 日志参数：参数集文件路径与 VPS/SPS/PPS 大小。
                    path, vps, sps, pps);
    }
    // 文件非空且至少含一种目标 NAL，视为可尝试的参数集。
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
    // 最近从当前码流提取的参数最匹配实际编码器，因此非空时优先复制它。
    if (!stream_hevc_param_sets_.empty()) return stream_hevc_param_sets_;
    // 内置开关打开，或存在外部文件/程序化注入的数据时，使用固定兜底向量。
    // 前一个条件包含“开关打开但向量意外为空”的情况，返回空向量即可。
    if (config_.use_builtin_hevc_param_sets || !config_.injected_hevc_param_sets.empty()) {
        // 按值返回副本；OpenCodec 会把它复制到 FFmpeg 自己管理的 extradata。
        return config_.injected_hevc_param_sets;
    }
    // 用户关闭内置兜底且没有任何外部/码流内参数：返回空，不注入 extradata。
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
    // 先按通用名称查找软解；该指针由 FFmpeg 持有，无需本类释放。
    const AVCodec *generic = avcodec_find_decoder_by_name(DecoderName(codec));
    // 名称查找失败时退回 codec ID 查找；若仍为空，下面统一报错。
    if (generic == nullptr) generic = avcodec_find_decoder(CodecId(codec));
    // 没有任何通用 decoder：无法进入打开流程。
    if (generic == nullptr) {
        // 保存格式缺失错误；Unknown 也会走到这里，但正常调用方已提前过滤。
        SetError("找不到 " + std::string(ToString(codec)) + " 解码器");
        // 返回打开失败，且尚未关闭可能存在的旧解码器。
        return false;
    }

    // 硬解/软解共用的打开流程：分配 context → 低延迟标志 →（软解）线程配置 →
    // （HEVC）注入参数集 → avcodec_open2。任一步失败都就地释放并把 context 置空，
    // 只有真正打开成功才写入 av_codec_context，避免留下半初始化状态。
    auto open_context = [&](const AVCodec *selected, const bool hardware) -> bool {
        // 为所选 decoder 分配并初始化 context；失败由调用方决定是否尝试其他 decoder。
        AVCodecContext *context = avcodec_alloc_context3(selected);
        // 内存不足或 decoder 无效时返回 false，此时 context 为空，无需释放。
        if (context == nullptr) return false;
        // 请求低延迟解码标志；实际效果取决于具体 decoder。
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        // 请求快速解码；同样只是传给 FFmpeg/decoder 的标志，不承诺特定画质或延迟。
        context->flags2 |= AV_CODEC_FLAG2_FAST;
        // 仅通用软解设置线程数与 slice 线程类型；硬解 context 保持 FFmpeg 默认配置。
        if (!hardware) {
            // 读取可并发硬件线程数；平台无法探测时可能为 0。
            const unsigned cores = std::thread::hardware_concurrency();
            // 显式配置优先并限制在 1~16；自动配置取核数一半并限制在 2~4。
            // 当 cores=0 时 cores/2=0，经下限 clamp 后为 2。
            const int threads = config_.software_threads > 0
                                        // 线程数分支：命令行显式指定时钳制到 1~16。
                                        ? std::clamp(config_.software_threads, 1, 16)
                                        // 否则按 CPU 核数的一半钳制到 2~4。
                                        : std::clamp(static_cast<int>(cores / 2), 2, 4);
            // 写入 decoder 的线程数。
            context->thread_count = threads;
            // 使用 slice 级并行；代码明确选择它以避免 frame 线程引入整帧排队。
            context->thread_type = FF_THREAD_SLICE;
            // 记录最终线程数及来源，避免把自动值误认为用户配置。
            SPDLOG_INFO("软件解码线程配置 threads={} thread_type=slice source={}",
                        // 日志参数：最终线程数与来源（命令行/自动）。
                        threads, config_.software_threads > 0 ? "命令行" : "自动");
        }
        // 只有 HEVC 需要在此设置 VPS/SPS/PPS extradata；H264/JPEG 依赖码流内信息。
        if (codec == VideoCodec::Hevc) {
            // 按“码流内优先、固定兜底其次”的规则取得参数集副本。
            const auto extradata = EffectiveHevcParamSets();
            // 有参数集才分配并设置；空向量保持 extradata=nullptr。
            if (!extradata.empty()) {
                // extradata 必须由 FFmpeg 分配（额外留 AV_INPUT_BUFFER_PADDING_SIZE 填充），
                // 随 context 一起释放；不能直接指向外部 vector 的存储，否则 vector 先析构会悬空。
                context->extradata = static_cast<std::uint8_t *>(
                    // 分配带 FFmpeg 填充区的 extradata 内存。
                    av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
                // 分配失败：释放整个 context（此时尚未设置需单独释放的 extradata）。
                if (context->extradata == nullptr) {
                    // extradata 分配失败：释放 context（其中不包含有效 extradata）。
                    avcodec_free_context(&context);
                    // 通知调用方该 decoder 打开失败，可继续尝试软解或返回错误。
                    return false;
                }
                // 只复制有效参数集字节；额外填充保持 av_mallocz 写入的 0。
                std::memcpy(context->extradata, extradata.data(), extradata.size());
                // FFmpeg 使用 int 记录有效长度，不包含额外 padding。
                context->extradata_size = static_cast<int>(extradata.size());
            }
        }
        // 使用空 AVDictionary 选项打开 decoder；返回负值表示失败。
        if (avcodec_open2(context, selected, nullptr) < 0) {
            // 打开失败时 context 及其 extradata 由 FFmpeg 统一释放，并把指针置空。
            avcodec_free_context(&context);
            // 返回失败；HEVC 硬解失败后外层仍可尝试 generic 软解。
            return false;
        }
        // 只有打开成功才把局部 context 移交到成员，旧 context 已在函数入口关闭。
        av_codec_context = context;
        // 保存实际 decoder 名称用于日志；selected->name 为空时退回通用 codec 名。
        opened_decoder_name_ = selected->name != nullptr ? selected->name : ToString(codec);
        // 标记当前路径是否为硬件 decoder，决定发送失败后是否允许软解回退。
        is_hardware_decoder_ = hardware;
        // context 已成功接管。
        return true;
    };

    // 先释放旧 parser/context/packet/frame，确保重建不会共享旧参考链或解析状态。
    CloseCodec();
    // 记录本次期望打开的 codec；即使后续失败也保留，供 Reset 和错误日志使用。
    codec_ = codec;
    // 是否已由某个候选 decoder 成功打开。
    bool opened = false;

    // HEVC 先试 NV 硬解（hevc_cuvid）：找不到或打开失败都直接回落软解，
    // 不在启动路径上重试硬解，避免每次切流都多付一次失败代价。
    // software_only=true 是软解回退路径，直接跳过硬件尝试。
    if (codec == VideoCodec::Hevc && !software_only) {
        // 仅按编译/运行环境中注册的名称查找，不预设机器一定具有 NVIDIA 硬件。
        if (const AVCodec *cuvid = avcodec_find_decoder_by_name("hevc_cuvid");
            // 条件续行：cuvid 可用且打开成功。
            cuvid != nullptr && open_context(cuvid, true)) {
            // 只有查找成功且 avcodec_open2 成功才标记 opened；否则继续走软解。
            opened = true;
        }
    }

    // 硬解未尝试、不存在或打开失败时，使用前面找到的 generic 软解。
    if (!opened) {
        // 软解打开失败意味着本次 OpenCodec 无法提供可用 context。
        if (!open_context(generic, false)) {
            // 记录 codec 与尝试的 decoder 名称，便于区分格式错误和构建问题。
            SetError("avcodec_open2 失败 codec=" + std::string(ToString(codec)) +
                     // 日志参数：额外解码器名称信息。
                     " decoder=" + (generic->name != nullptr ? generic->name : "(null)"));
            // 失败返回；此时 av_codec_context 为空，is_available_ 已由 CloseCodec 置 false。
            return false;
        }
    }

    // decoder 已打开，接着创建与该 codec 匹配的 parser。
    if (!OpenParser(codec)) {
        // parser 是 HEVC/H264 必需资源；失败时释放刚打开的 decoder 和已分配对象。
        CloseCodec();
        // 保存 parser 初始化失败原因。
        SetError("无法初始化 parser: " + std::string(ToString(codec)));
        // 打开失败。
        return false;
    }

    // 分配复用的 AVPacket；packet 自身不拥有这里随后指向的码流数据。
    packet = av_packet_alloc();
    // 分配复用的 AVFrame；图像缓冲由 decoder/receive 流程管理。
    decoded_frame = av_frame_alloc();
    // 任一分配失败都不能进入解码循环。
    if (packet == nullptr || decoded_frame == nullptr) {
        // CloseCodec 会释放非空对象和已打开的 context，并把空指针保持为空。
        CloseCodec();
        // 记录基础解码对象分配失败。
        SetError("分配 AVPacket/AVFrame 失败");
        // 返回失败，is_available_ 保持 false。
        return false;
    }

    // 全部资源就绪后才置可用：下游据此决定是否派发解码，避免对空 context 发起调用。
    is_available_ = true;
    // software_only 为真说明本次已经是回退后的软解，不再允许二次回退；
    // 常规打开（包括首次硬解）为 false，但仍需结合 is_hardware_decoder_ 判断。
    software_fallback_attempted_ = software_only;
    // 打开成功，清除上一次错误；codec_ 已在前面设置。
    last_error_.clear();
    // 每次成功重建都计入 DecoderResets，包括 Auto 首次打开和软解回退。
    perf::AddVideoCounter(VideoCounter::DecoderResets);
    // 上报可用状态及当前等待恢复点标志。
    perf::RecordPipelineState(codec_, config_.codec_mode, true, waiting_keyframe_);
    // 输出实际 decoder、软硬解标志和 HEVC 参数集来源，避免误判现场路径。
    SPDLOG_INFO("视频解码器已启用 codec={} decoder={} hardware={} 参数集={}",
                // 日志参数：编解码器与已打开解码器名。
                ToString(codec_), opened_decoder_name_, is_hardware_decoder_,
                // 日志参数：是否硬件解码。
                codec_ == VideoCodec::Hevc
                    // 日志参数：HEVC 参数集来源条件。
                    ? (stream_hevc_param_sets_.empty()
                           // 码流内无参数集时显示兜底/外部来源。
                           ? (EffectiveHevcParamSets().empty() ? "无" : "兜底/外部")
                           // 有码流内缓存时优先使用缓存。
                           : "码流内缓存优先")
                    // 非 HEVC 时显示不适用。
                    : "不适用");
    // decoder、parser、packet 和 frame 均已就绪。
    return true;
}

/**
 * @brief 为当前 codec 初始化 Annex-B parser。
 * @param codec 已成功打开的解码器格式。
 * @return HEVC/H264 必须返回有效 parser；JPEG 允许 parser 为空并返回 true。
 * @note 调用前旧 parser 已由 CloseCodec 释放，成功后成员指针归本对象所有。
 */
// 为当前 codec 初始化 Annex-B parser；JPEG 允许没有 parser（见函数内说明）。
bool VideoDecoder::OpenParser(const VideoCodec codec) {
    // 将 VideoCodec 映射为 parser 使用的 AVCodecID；剩余格式按 MJPEG 处理。
    const AVCodecID id = codec == VideoCodec::Hevc ? AV_CODEC_ID_HEVC
                          // 条件续行：H264 时选择 AV_CODEC_ID_H264。
                          : codec == VideoCodec::H264 ? AV_CODEC_ID_H264
                                                      // 否则选择 MJPEG 编解码器。
                                                      : AV_CODEC_ID_MJPEG;
    // 创建并保存 parser；若之前存在，调用方 OpenCodec 已先通过 CloseCodec 释放。
    av_parser_context = av_parser_init(id);
    // 仅 JPEG 允许 parser 缺失：重组器给出的一个完整 JPEG AU 可直接作为 packet。
    if (av_parser_context == nullptr && codec == VideoCodec::Jpeg) {
        // 某些裁剪构建只有 MJPEG decoder 而没有 parser；完整 JPEG AU 可直接 send。
        SPDLOG_WARN("MJPEG parser 不可用，将按完整 JPEG 帧直接送入解码器");
        // 这不是致命错误，保持空 parser 并返回成功。
        return true;
    }
    // HEVC/H264 必须得到 parser；JPEG 走到这里则表示 parser 创建成功。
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
    // Unknown 不能映射到有效 decoder，直接拒绝且不改变现有状态。
    if (codec == VideoCodec::Unknown) return false;
    // 相同 codec 且资源可用：无需重建，避免打断参考链和引入额外延迟。
    if (codec_ == codec && is_available_) return true;
    // 接收目标格式缺少 decoder/parser 的原因。
    std::string capability_error;
    // 重建前先检查编译能力；失败时保留旧 context（若有），因为 OpenCodec 尚未调用。
    if (!IsCodecCompiled(codec, &capability_error)) {
        // 保存能力错误。
        SetError(capability_error);
        // 以探测到的目标 codec 上报不可用、等待关键帧。
        perf::RecordPipelineState(codec, config_.codec_mode, false, true);
        // 切换失败。
        return false;
    }
    // 新 codec 的参考链从空开始，先标记等待恢复点，再打开解码器。
    waiting_keyframe_ = true;
    // 走常规打开流程；若目标是 HEVC，允许先尝试 hevc_cuvid。
    return OpenCodec(codec, false);
}

/**
 * @brief 按当前 codec 重置解码器（清空 parser 与参考链，重新等待关键帧）。
 * @return true 表示重建成功；false 表示尚无 codec 或重建失败（last_error_ 保留原因）。
 * @note 与 SetCodec 的区别：不改变 codec，只重建内部状态，用于严重解码错误后的恢复。
 */
bool VideoDecoder::Reset() {
    // 保存当前期望 codec；OpenCodec 失败后 codec_ 也仍是该值。
    const VideoCodec requested = codec_;
    // 尚未选择过有效 codec 时无从重置。
    if (requested == VideoCodec::Unknown) return false;
    // 重建后的解码器没有可参考的历史帧，必须等待恢复点。
    waiting_keyframe_ = true;
    // 先关闭旧资源再按当前 codec 重开，允许再次尝试硬解。
    const bool reopened = OpenCodec(requested, false);
    // 失败时再用现有 last_error_ 调 SetError：保留原错误文本并重新上报管线状态。
    if (!reopened) SetError(last_error_);
    // 返回重开结果。
    return reopened;
}

/**
 * @brief 释放全部 FFmpeg 资源并把状态标记为不可用（幂等，可重复调用）。
 * @note 不修改 codec_ 与 config_：这两个字段描述"期望配置"，与"当前是否打开"无关。
 */
void VideoDecoder::CloseCodec() {
    // parser 独立于 codec context 分配，必须先关闭并置空。
    if (av_parser_context != nullptr) {
        // 释放 parser 的内部缓冲和状态；不能用 avcodec_free_context 代替。
        av_parser_close(av_parser_context);
        // 立即置空，保证幂等关闭并防止后续误用悬空指针。
        av_parser_context = nullptr;
    }
    // avcodec_free_context 会释放 context 及其拥有的 extradata，并把成员指针置空；空指针可跳过。
    if (av_codec_context != nullptr) avcodec_free_context(&av_codec_context);
    // 释放复用 packet；这里不释放 packet->data，因为它指向 AU 或 parser 缓冲，所有权不在 packet。
    if (packet != nullptr) av_packet_free(&packet);
    // 释放复用 AVFrame 及其内部引用；av_frame_free 会处理 frame 持有的缓冲引用。
    if (decoded_frame != nullptr) av_frame_free(&decoded_frame);
    // 所有资源均已关闭，禁止继续向解码器派发 AU。
    is_available_ = false;
    // 清除硬解标记，避免关闭后误走“硬解发送失败”的回退判断。
    is_hardware_decoder_ = false;
    // 上报关闭状态；codec_ 保留，因为它表示当前/期望格式而不是资源是否打开。
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

/**
 * @brief 记录最近一次解码器错误并上报不可用状态。
 * @param error 可读错误文本；会复制到 last_error_ 并写入日志。
 */
// 记录并上报最近一次错误：同时刷新解码器可用状态，供 UI 显示。
void VideoDecoder::SetError(const std::string &error) {
    // 复制错误文本，last_error() 返回的引用在下次错误前保持有效。
    last_error_ = error;
    // 统一输出错误日志。
    SPDLOG_ERROR("{}", error);
    // 标记不可用并等待关键帧；调用方若只是能力检查，也会得到一致的 UI 状态。
    perf::RecordPipelineState(codec_, config_.codec_mode, false, true);
}

/**
 * @brief 记录码流内出现的 HEVC VPS/SPS/PPS，供后续解码器重建时优先复用。
 * @param frame 完整 AU（只在 HEVC 下生效，其它 codec 立即返回）。
 * @note 只更新缓存、不重开活跃解码器：每帧重建代价过高，且当前 context 已能正常解码；
 *       缓存值在下次 OpenCodec 时通过 EffectiveHevcParamSets 生效。
 */
void VideoDecoder::ObserveInBandParameterSets(const std::span<const std::uint8_t> frame) {
    // 其他 codec 没有 HEVC VPS/SPS/PPS 的提取语义，直接返回。
    if (codec_ != VideoCodec::Hevc) return;
    // 复制 AU 中所有类型为 32~34 的 NAL，并保留各自起始码。
    auto param_sets = ExtractHevcParameterSets(frame);
    // 只有确实提取到参数集才覆盖旧缓存，避免普通图像帧把已有缓存清空。
    if (!param_sets.empty()) {
        // 只缓存，不重开活跃解码器。后续硬解失败重建时优先使用最近码流内参数。
        stream_hevc_param_sets_ = std::move(param_sets);
        // 记录缓存字节数；本帧仍会按原流程继续解码。
        SPDLOG_INFO("已缓存码流内 HEVC VPS/SPS/PPS bytes={}，后续解码器重建优先使用",
                    // 日志参数：码流内缓存的参数集数量。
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
    // 至少要容纳起始码和一个 NAL 头字节；不足 4 字节直接判定无法识别。
    if (payload.size() < 4) return -1;
    // NAL 头相对 payload 起点的偏移；npos 表示开头没有支持的 Annex-B 起始码。
    std::size_t offset = std::string::npos;
    // 优先识别 4 字节起始码 00 00 00 01，头字节从下标 4 开始。
    if (payload[0] == 0 && payload[1] == 0 && payload[2] == 0 && payload[3] == 1) {
        // 四字节起始码后，NAL 头从下标 4 开始。
        offset = 4;
    // 否则识别 3 字节起始码 00 00 01，头字节从下标 3 开始。
    } else if (payload[0] == 0 && payload[1] == 0 && payload[2] == 1) {
        // 三字节起始码后，NAL 头从下标 3 开始。
        offset = 3;
    }
    // 没有起始码，或起始码后没有 NAL 头字节时返回 -1。
    if (offset == std::string::npos || payload.size() <= offset) return -1;
    // HEVC NAL 类型位于首字节的 bit1~bit6；右移 1 后取低 6 位。
    return (payload[offset] >> 1) & 0x3F;
}

/**
 * @brief 硬件解码路径发送失败后，强制以软解重新打开当前 codec。
 * @return true 表示软解已就绪，调用方应重试当前 AU；false 表示无法回退（codec 未知或打开失败）。
 * @note 只在检测到硬件解码器时才应调用；重复调用由 software_fallback_attempted_ 拦截。
 */
bool VideoDecoder::ReinitializeWithSoftwareDecoder() {
    // 没有已选择的 codec 就无法确定要打开哪种软件解码器。
    if (codec_ == VideoCodec::Unknown) return false;
    // 记录回退事件；调用方仅在硬件路径且允许回退时进入这里。
    SPDLOG_WARN("硬件解码发送失败，尝试 {} 软件解码器", ToString(codec_));
    // software_only=true 跳过 hevc_cuvid，并用 generic 解码器重建全部资源。
    return OpenCodec(codec_, true);
}

/**
 * @brief 把 avcodec_receive_frame 取出的帧交给上层，并回收该帧引用。
 * @param reassembled_at 该 AU 的重组完成时刻，用于帧龄统计。
 * @note 回调返回后立即 av_frame_unref：AVFrame 是解码器复用对象，不 unref 就无法取下一帧。
 *       因此回调里不能保存 frame 指针，需要留存必须自行拷贝数据。
 */
void VideoDecoder::HandleDecodedFrame(const std::chrono::steady_clock::time_point reassembled_at) {
    // 先累计 DecodedFrames，并记录“重组完成→解码输出”的帧龄。
    perf::RecordDecodedFrame(reassembled_at);
    // 回调可选；存在时把内部 AVFrame 和同一重组时刻同步交给上层。
    if (frame_callback) frame_callback(decoded_frame, reassembled_at);
    // 无论是否有回调都解除本帧引用，使 decoded_frame 可被下一次 receive 复用。
    // 若回调仍保存/使用 frame 指针，此处之后即属于越界生命周期。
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
                                  // 参数续行：重组完成时间戳。
                                  const std::chrono::steady_clock::time_point reassembled_at,
                                  // 参数续行：是否允许软件回退。
                                  const bool allow_software_fallback) {
    // 把一个 parser 产出的 packet 送入当前 decoder；返回 0 表示接受，负值表示错误或需先取帧。
    int ret = avcodec_send_packet(av_codec_context, input_packet);
    // EAGAIN 表示 decoder 内部输出待取，暂不能接收新 packet。
    if (ret == AVERROR(EAGAIN)) {
        // 先排空输出再重发一次，避免直接丢掉完整 AU。
        while (true) {
            // 取出一帧到复用的 decoded_frame。
            const int receive_ret = avcodec_receive_frame(av_codec_context, decoded_frame);
            // EAGAIN=当前无更多输出，EOF=已 flush 到结尾；两者都结束本轮排空。
            if (receive_ret == AVERROR(EAGAIN) || receive_ret == AVERROR_EOF) break;
            // 其他负值是实际接收/解码错误。
            if (receive_ret < 0) {
                // 累计解码错误后退出排空；下面仍会尝试重发原 packet。
                perf::AddVideoCounter(VideoCounter::DecodeErrors);
                // 停止本轮 EAGAIN 排空，回到 SendAndReceive 的重发流程。
                break;
            }
            // 输出有效帧并立即 unref；帧时间戳使用本次输入 AU 的重组时刻。
            HandleDecodedFrame(reassembled_at);
        }
        // 排空后仅重试发送一次；若仍 EAGAIN 或失败，由下方错误分支处理。
        ret = avcodec_send_packet(av_codec_context, input_packet);
    }
    // 发送返回负值：区分“暂时无法接收/EOF”和真正错误。
    if (ret < 0) {
        // EAGAIN/EOF 不作为 DecodeErrors；其他错误才计数并考虑硬解回退。
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            // 累计 packet 发送失败。
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            // 记录 FFmpeg 错误码及文本；FfError 只用于日志。
            SPDLOG_ERROR("发送包到解码器失败 ret={} error={}", ret, FfError(ret));
            // 发送失败可能破坏参考链，标记等待恢复点。
            waiting_keyframe_ = true;
            // 同步累计关键帧等待次数。
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            // 仅当调用方允许、当前确为硬解、尚未回退且软解重建成功时请求重试。
            if (allow_software_fallback && is_hardware_decoder_ &&
                // 条件续行：尚未尝试软件回退且重初始化成功。
                !software_fallback_attempted_ && ReinitializeWithSoftwareDecoder()) {
                // 调用方用同一 AU 递归重试；这里返回 false 即"请重来"，不是解码失败。
                return false;
            }
        }
        // 不请求整体重试：EAGAIN/EOF 静默结束，其他发送错误也丢弃当前 packet。
        return true;
    }

    // packet 已被接受：循环取空当前可输出的所有帧，防止 decoder 因输出积压而拒收后续输入。
    while (true) {
        // 每次接收一帧；decoded_frame 在回调后 unref，可直接再次传入。
        ret = avcodec_receive_frame(av_codec_context, decoded_frame);
        // EAGAIN 表示需要更多输入，EOF 表示输出结束；均正常结束本轮接收。
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        // 其余负值视为解码错误。
        if (ret < 0) {
            // 累计错误并记录 FFmpeg 描述。
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            // 记录 FFmpeg 返回码与描述；该 packet 不会继续产生有效帧。
            SPDLOG_ERROR("解码错误 ret={} error={}", ret, FfError(ret));
            // 等待下一个恢复点，避免继续把后续帧当作可靠参考。
            waiting_keyframe_ = true;
            // 结束本次接收循环；已成功输出的帧不受影响。
            break;
        }
        // 成功输出至少一帧后清除等待标志；上层 stream_ready 是另一套就绪状态。
        waiting_keyframe_ = false;
        // 交给显示/转换侧并回收 AVFrame 引用。
        HandleDecodedFrame(reassembled_at);
    }
    // 本 packet 不需要重建后重解；可能输出了 0、1 或多帧。
    return true;
}

/**
 * @brief 兼容入口：以当前时刻作为重组完成时间解码完整 AU。
 * @param frame 完整访问单元；仅在本次调用期间由调用方持有。
 */
// 兼容入口：以"现在"作为重组完成时刻调用 decode_frame_at。
void VideoDecoder::decode_frame(const std::vector<uint8_t> &frame) {
    // 取稳态时钟当前时刻；该入口没有真实的网络重组时间，因此帧龄从这里近似起算。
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
                                   // 参数续行：重组完成时间戳。
                                   const std::chrono::steady_clock::time_point reassembled_at) {
    // 作用域计时器：析构时把累计的解析+发送耗时一次性上报给性能统计。
    struct DecodeTimer {
        // 累计本次 AU 的 parser 与 send/receive 耗时，单位毫秒。
        double milliseconds = 0.0;
        /** @brief 函数任一出口析构计时器时，上报本 AU 的解析与解码耗时。 */
        // 析构时统一上报，覆盖正常结束、提前 return 和解析错误 break 后的所有出口。
        ~DecodeTimer() { perf::RecordDecode(milliseconds); }
    // 声明本次 AU 的 RAII 计时实例；其析构发生在 decode_frame_at 的所有返回路径。
    } decode_timer;

    // 未打开、context 为空或 packet 未分配时无法解码；上层负责等待和统计关键帧。
    if (!is_available_ || av_codec_context == nullptr || packet == nullptr) {
        // 直接返回；decode_timer 析构仍会记录 0 毫秒（或尚未累计的耗时）。
        return;
    }

    // data/size 表示当前 AU 尚未送入 parser 的字节区间；size 使用 int 匹配 FFmpeg API。
    const std::uint8_t *data = frame.data();
    // 将 AU 长度转换为 FFmpeg 使用的 int；超大输入的安全性由上层帧长约束负责。
    int size = static_cast<int>(frame.size());

    // 无 parser（典型为完整 JPEG）时，一个 AU 直接作为一个 packet。
    // 注意：packet->data 指向 frame 的内部存储，未做拷贝，因此必须在 frame 生命周期内完成发送。
    if (av_parser_context == nullptr) {
        // 清除 packet 上一次的字段和引用，避免遗留 size/side-data 等状态。
        av_packet_unref(packet);
        // FFmpeg parser/send 接口使用非 const 指针，但此处不会修改 frame 内容；const_cast 仅适配 API。
        packet->data = const_cast<std::uint8_t *>(frame.data());
        // 整个 JPEG AU 作为一个 packet。
        packet->size = size;
        // 发送并接收，允许硬解失败时请求软解重试；这里忽略“需要重解”的 false 返回值。
        // 当前无 parser 分支通常对应软解 MJPEG，因此不会进入 HEVC 硬解回退条件。
        SendAndReceive(packet, reassembled_at, true);
        // 本 AU 已处理，提前结束并由 decode_timer 上报耗时。
        return;
    }

    // 循环消耗整个 AU：parser 可能缓存部分字节等下一个 AU，因此以 consumed 而非 parsed_size 推进。
    while (size > 0) {
        // parser 输出的完整 packet 数据指针与长度；由 parser 持有，下次解析可能失效。
        std::uint8_t *parsed_data = nullptr;
        // 本次 parser 输出的 packet 字节数；0 表示尚无完整 packet 可发送。
        int parsed_size = 0;
        // 记录单次解析起点，用于累计解析耗时。
        const auto parse_start = std::chrono::steady_clock::now();
        // 解析当前剩余字节；PTS/DTS 均未提供（AV_NOPTS_VALUE），pos 传 0。
        const int consumed = av_parser_parse2(
            // 参数续行：解析器与编解码器上下文。
            av_parser_context, av_codec_context, &parsed_data, &parsed_size,
            // 参数续行：输入数据与时间戳参数。
            data, size, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        // 将本次解析的稳态时钟差值转换为毫秒并累加到 AU 总耗时。
        decode_timer.milliseconds += std::chrono::duration<double, std::milli>(
            // 日志参数：解析耗时计数。
            std::chrono::steady_clock::now() - parse_start).count();
        // consumed<0 是解析错误；consumed=0 时仍可能已有 parsed_size，由 FFmpeg 决定。
        if (consumed < 0) {
            // 累计解析错误并记录错误码与剩余字节数。
            perf::AddVideoCounter(VideoCounter::DecodeErrors);
            // 输出 parser 错误码和未消费长度，便于定位损坏 AU 或 codec 不匹配。
            SPDLOG_ERROR("视频码流解析错误 ret={} remaining={}", consumed, size);
            // 停止处理当前 AU，已解析/已发送的部分不回滚。
            break;
        }
        // 按实际消费的输入字节推进，不能用输出 packet 长度代替。
        data += consumed;
        // 剩余长度减去 consumed，驱动 while(size>0) 结束；parser 可能缓存半帧。
        size -= consumed;
        // parsed_size>0 表示 parser 已产出至少一个可发送的完整 packet。
        if (parsed_size > 0) {
            // 清理复用 packet 的旧字段/引用，再指向 parser 输出。
            av_packet_unref(packet);
            // 不复制 parsed_data：其生命周期至少延续到下一次 parser 调用，而发送在本迭代内完成。
            packet->data = parsed_data;
            // 设置 parser 输出的有效字节数。
            packet->size = parsed_size;
            // 记录发送/接收阶段起点。
            const auto send_start = std::chrono::steady_clock::now();
            // 同步发送并排空输出；false 仅表示硬解已重建为软解、需要重解整个 AU。
            const bool keep_going = SendAndReceive(packet, reassembled_at, true);
            // 累计本次 send/receive 耗时。
            // 用 steady_clock 差值换算毫秒，包含解码输出和帧回调耗时。
            decode_timer.milliseconds += std::chrono::duration<double, std::milli>(
                // 日志参数：送解码耗时计数。
                std::chrono::steady_clock::now() - send_start).count();
            // 处理“请用软解重来”的特殊返回。
            if (!keep_going) {
                // 硬解已重建：递归重解当前完整 AU，避免旧 parser 状态残留。
                // 递归只有一次：software_fallback_attempted_ 阻止再次回退。
                decode_frame_at(frame, reassembled_at);
                // 当前递归层立即返回，避免对已释放的旧 parser 继续推进。
                return;
            }
        }
    }
    // 本 AU 正常消耗完毕（或解析错误 break）：刷新可用性与等待关键帧状态。
    perf::RecordPipelineState(codec_, config_.codec_mode, is_available_, waiting_keyframe_);
}

}  // namespace RoboGo::video
