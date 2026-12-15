// HEVC 编码参数矩阵（Task 12b）。
//
// 直接链接 3rdparty/ffmpeg 的静态库，用 libx265 编码合成画面，再用同库 HEVC 解码器
// 回读，逐项验证分辨率 / GOP / B 帧 / intra-refresh / 10bit / 4:4:4。
// 每个配置独立输出 PASS/FAIL 与原因；任一失败返回非 0，供 CTest 门禁。
//
// 锁死的契约：发给赛事系统的 HEVC 码流必须能被同版本 FFmpeg 解回“相同分辨率 + 相同像素格式”。
// 失败通常意味着：静态库被裁剪（缺 libx265 或 HEVC 解码器）、x265 profile 参数不兼容，
// 或上游误把某个配置改成当前构建不支持的形式。
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

// 一档待验证的编码配置。
struct MatrixCase {
    // 用例名，直接出现在 PASS/FAIL 行，便于在 CTest 日志里定位
    const char *name;
    int width;
    int height;
    // 输入像素格式；解码回读时必须与原样一致才算通过
    AVPixelFormat pixel_format;
    int gop;
    int b_frames;
    // 传给 libx265 的 profile 名；nullptr 表示由像素格式推断
    const char *profile;
    // 额外 x265 参数；nullptr 表示无
    const char *x265_params;
};

// 把 FFmpeg 错误码翻成可读字符串：用例失败时要能直接看出是 EINVAL 还是 ENOMEM。
std::string AvError(const int error) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, buffer, sizeof(buffer));
    return buffer;
}

/**
 * @brief 按像素格式深度填充一帧可压缩性较低的合成画面。
 * @param frame 已分配好缓冲的 AVFrame。
 * @param frame_index 帧序号，参与像素值计算，保证帧间有变化（否则 x265 会压得过于理想）。
 * @return false 表示像素格式未知（取不到描述符），调用方应判定用例失败。
 * @note 10bit 及以上格式按 uint16 写入：直接按字节填会让高位/低位错位，解码回读格式反而正常，
 *       于是掩盖真正的 10bit 支持问题。
 */
bool FillFrame(AVFrame *frame, const int frame_index) {
    const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(frame->format));
    if (descriptor == nullptr) return false;
    const int depth = descriptor->comp[0].depth;
    const int chroma_width = frame->width >> descriptor->log2_chroma_w;
    const int chroma_height = frame->height >> descriptor->log2_chroma_h;
    const auto fill_plane = [](std::uint8_t *data, const int linesize, const int width,
                               const int height, const int depth, const int index,
                               const int plane) {
        const int max_value = (1 << depth) - 1;
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const int value = (x * (plane + 1) + y * 3 + index * 11) & max_value;
                if (depth > 8) {
                    reinterpret_cast<std::uint16_t *>(data + y * linesize)[x] =
                            static_cast<std::uint16_t>(value);
                } else {
                    data[y * linesize + x] = static_cast<std::uint8_t>(value);
                }
            }
        }
    };
    fill_plane(frame->data[0], frame->linesize[0], frame->width, frame->height, depth,
               frame_index, 0);
    if (frame->data[1] != nullptr) {
        fill_plane(frame->data[1], frame->linesize[1], chroma_width, chroma_height, depth,
                   frame_index, 1);
    }
    if (frame->data[2] != nullptr) {
        fill_plane(frame->data[2], frame->linesize[2], chroma_width, chroma_height, depth,
                   frame_index, 2);
    }
    return true;
}

// 单个配置的结果：passed 决定退出码，detail 无论成败都打印，便于事后比对码流参数。
struct CaseResult {
    bool passed = false;
    std::string detail;
};

/**
 * @brief 跑完一档配置：建编码器 -> 编码 N 帧 -> 同时解码回读 -> 判定。
 * @param test_case 待验证配置。
 * @return 结果对象；失败时 detail 给出中文原因与 FFmpeg 原始错误。
 * @note 每个提前返回分支都必须释放已分配的资源，避免矩阵多档跑完后内存/句柄泄漏干扰后续档位。
 *       通过条件是“有输出包、有解出帧、分辨率与像素格式都与输入一致”，只解出帧不算通过。
 */
CaseResult RunCase(const MatrixCase &test_case) {
    CaseResult result;
    const AVCodec *encoder = avcodec_find_encoder_by_name("libx265");
    if (encoder == nullptr) {
        result.detail = "找不到 libx265 编码器（当前 FFmpeg 未启用 HEVC 编码）";
        return result;
    }

    AVCodecContext *encoder_context = avcodec_alloc_context3(encoder);
    if (encoder_context == nullptr) {
        result.detail = "avcodec_alloc_context3(libx265) 失败";
        return result;
    }
    // 参数设置：码率与缓冲区都取 4Mbps 固定值，只让待验证项（分辨率/GOP/B 帧/profile）变化，
    // 避免多因素混在一起导致失败时无法归因。
    encoder_context->width = test_case.width;
    encoder_context->height = test_case.height;
    encoder_context->pix_fmt = test_case.pixel_format;
    encoder_context->time_base = AVRational{1, 30};
    encoder_context->framerate = AVRational{30, 1};
    encoder_context->gop_size = test_case.gop;
    encoder_context->max_b_frames = test_case.b_frames;
    encoder_context->bit_rate = 4'000'000;
    encoder_context->rc_max_rate = encoder_context->bit_rate;
    encoder_context->rc_buffer_size = encoder_context->bit_rate;
    encoder_context->thread_count = 2;

    // preset 固定 ultrafast：用例只关心参数组合能否成立，不追求压缩率，也让矩阵跑得快。
    av_opt_set(encoder_context->priv_data, "preset", "ultrafast", 0);
    if (test_case.profile != nullptr) {
        av_opt_set(encoder_context->priv_data, "profile", test_case.profile, 0);
    }
    if (test_case.x265_params != nullptr) {
        av_opt_set(encoder_context->priv_data, "x265-params", test_case.x265_params, 0);
    }

    int error = avcodec_open2(encoder_context, encoder, nullptr);
    if (error < 0) {
        result.detail = "avcodec_open2 失败: " + AvError(error);
        avcodec_free_context(&encoder_context);
        return result;
    }

    // 解码器用同一份静态库的默认配置打开：验证的是“本构建产出的码流本构建能解”，
    // 不引入外部解码路径，避免把第三方行为混进结果。
    const AVCodec *decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    AVCodecContext *decoder_context = decoder != nullptr ? avcodec_alloc_context3(decoder)
                                                         : nullptr;
    if (decoder_context == nullptr ||
        avcodec_open2(decoder_context, decoder, nullptr) < 0) {
        result.detail = "HEVC 解码器不可用";
        avcodec_free_context(&encoder_context);
        if (decoder_context != nullptr) avcodec_free_context(&decoder_context);
        return result;
    }

    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    frame->format = test_case.pixel_format;
    frame->width = test_case.width;
    frame->height = test_case.height;
    error = av_frame_get_buffer(frame, 0);
    if (error < 0 || packet == nullptr) {
        result.detail = "分配 AVFrame/AVPacket 失败: " + AvError(error);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&encoder_context);
        avcodec_free_context(&decoder_context);
        return result;
    }

    std::int64_t encoded_bytes = 0;
    int encoded_packets = 0;
    int key_frames = 0;
    int decoded_frames = 0;
    int decoded_width = 0;
    int decoded_height = 0;
    int decoded_format = AV_PIX_FMT_NONE;

    // 解码用的 lambda：把编码产出的每个包立刻喂给同库 HEVC 解码器，
    // 记录首帧的宽高与像素格式（后续帧应与之相同，只需验证一次）。
    const auto decode_packet = [&](const AVPacket *encoded) {
        if (avcodec_send_packet(decoder_context, encoded) < 0) return;
        while (true) {
            AVFrame *decoded = av_frame_alloc();
            const int receive = avcodec_receive_frame(decoder_context, decoded);
            if (receive < 0) {
                av_frame_free(&decoded);
                break;
            }
            ++decoded_frames;
            if (decoded_width == 0) {
                decoded_width = decoded->width;
                decoded_height = decoded->height;
                decoded_format = decoded->format;
            }
            av_frame_free(&decoded);
        }
    };

    // 取空编码器输出队列：累计字节/包数/关键帧数，并同步交给解码器。
    const auto drain_encoder = [&]() {
        while (avcodec_receive_packet(encoder_context, packet) == 0) {
            encoded_bytes += packet->size;
            ++encoded_packets;
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0) ++key_frames;
            decode_packet(packet);
            av_packet_unref(packet);
        }
    };

    // 帧数取 max(12, gop + 2)：过短可能连一个关键帧都出不来，过长则白拖慢矩阵总时长；
    // gop + 2 保证越过一次 GOP 边界再多编两帧，能同时覆盖旧 GOP 结束与新关键帧。
    const int frame_count = std::max(12, test_case.gop + 2);
    bool send_failed = false;
    for (int index = 0; index < frame_count; ++index) {
        if (av_frame_make_writable(frame) < 0 || !FillFrame(frame, index)) {
            result.detail = "填充测试帧失败";
            send_failed = true;
            break;
        }
        frame->pts = index;
        error = avcodec_send_frame(encoder_context, frame);
        // EAGAIN 表示编码器内部队列已满（x265 有 lookahead），必须先抽空输出再重发同一帧，
        // 否则这一帧会被丢弃，导致后续码流时间戳不连续。
        while (error == AVERROR(EAGAIN)) {
            drain_encoder();
            error = avcodec_send_frame(encoder_context, frame);
        }
        if (error < 0) {
            result.detail = "avcodec_send_frame 失败: " + AvError(error);
            send_failed = true;
            break;
        }
        drain_encoder();
    }
    // 正常结束后刷新两端：先送 nullptr 让编码器吐出剩余包，再刷新解码器取出尾部帧。
    // 只有刷新完成，B 帧重排带来的延迟帧才会被计入 decoded_frames。
    if (!send_failed) {
        avcodec_send_frame(encoder_context, nullptr);
        drain_encoder();
        avcodec_send_packet(decoder_context, nullptr);
        while (true) {
            AVFrame *decoded = av_frame_alloc();
            const int receive = avcodec_receive_frame(decoder_context, decoded);
            if (receive < 0) {
                av_frame_free(&decoded);
                break;
            }
            ++decoded_frames;
            if (decoded_width == 0) {
                decoded_width = decoded->width;
                decoded_height = decoded->height;
                decoded_format = decoded->format;
            }
            av_frame_free(&decoded);
        }
    }

    const char *input_format_name = av_get_pix_fmt_name(test_case.pixel_format);
    const char *decoded_format_name = av_get_pix_fmt_name(
            static_cast<AVPixelFormat>(decoded_format));
    char detail[512];
    std::snprintf(detail, sizeof(detail),
                  "frames=%d packets=%d keyframes=%d bytes=%lld decoded=%d %dx%d %s",
                  frame_count, encoded_packets, key_frames,
                  static_cast<long long>(encoded_bytes), decoded_frames,
                  decoded_width, decoded_height,
                  decoded_format_name != nullptr ? decoded_format_name : "(none)");
    result.detail = detail;

    // 判定：必须真的产出了包、解出了帧，且回读的宽高与像素格式与输入完全一致。
    if (!send_failed && encoded_packets > 0 && decoded_frames > 0 &&
        decoded_width == test_case.width && decoded_height == test_case.height &&
        decoded_format == test_case.pixel_format) {
        result.passed = true;
    } else if (!send_failed) {
        result.detail += "（期望 " + std::to_string(test_case.width) + "x" +
                         std::to_string(test_case.height) + " " +
                         (input_format_name != nullptr ? input_format_name : "?") + "）";
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&encoder_context);
    avcodec_free_context(&decoder_context);
    return result;
}

}  // namespace

/**
 * @brief 运行整个编码矩阵并汇总。
 * @return 0 表示全部档位通过；1 表示缺 libx265 或至少一档失败。
 * @note libx265 缺失时直接整体失败：这是构建配置问题，不该被当成“只是某一档不支持”。
 */
int main() {
    const MatrixCase cases[] = {
            {"720p_gop30_bf0", 1280, 720, AV_PIX_FMT_YUV420P, 30, 0, nullptr, nullptr},
            {"1080p_gop60_bf2", 1920, 1080, AV_PIX_FMT_YUV420P, 60, 2, nullptr, nullptr},
            {"1080p_gop120_bf0", 1920, 1080, AV_PIX_FMT_YUV420P, 120, 0, nullptr, nullptr},
            {"720p_intra_refresh", 1280, 720, AV_PIX_FMT_YUV420P, 60, 0, nullptr,
             "intra-refresh=1"},
            {"720p_main10", 1280, 720, AV_PIX_FMT_YUV420P10LE, 30, 0, "main10", nullptr},
            {"720p_main444", 1280, 720, AV_PIX_FMT_YUV444P, 30, 0, "main444-8", nullptr},
            {"720p_main444_10", 1280, 720, AV_PIX_FMT_YUV444P10LE, 30, 0, "main444-10",
             nullptr},
    };

    if (avcodec_find_encoder_by_name("libx265") == nullptr) {
        std::printf("[FAIL] libx265 未编译进当前 FFmpeg\n");
        return 1;
    }

    int failures = 0;
    for (const MatrixCase &test_case : cases) {
        const CaseResult result = RunCase(test_case);
        std::printf("[%s] %s %s\n", result.passed ? "PASS" : "FAIL", test_case.name,
                    result.detail.c_str());
        if (!result.passed) ++failures;
    }
    std::printf("HEVC 编码矩阵：%zu 项，失败 %d\n", std::size(cases), failures);
    return failures == 0 ? 0 : 1;
}
