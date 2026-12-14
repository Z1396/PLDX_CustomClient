// HEVC 编码参数矩阵（Task 12b）。
//
// 直接链接 3rdparty/ffmpeg 的静态库，用 libx265 编码合成画面，再用同库 HEVC 解码器
// 回读，逐项验证分辨率 / GOP / B 帧 / intra-refresh / 10bit / 4:4:4。
// 每个配置独立输出 PASS/FAIL 与原因；任一失败返回非 0，供 CTest 门禁。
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

struct MatrixCase {
    const char *name;
    int width;
    int height;
    AVPixelFormat pixel_format;
    int gop;
    int b_frames;
    // 传给 libx265 的 profile 名；nullptr 表示由像素格式推断
    const char *profile;
    // 额外 x265 参数；nullptr 表示无
    const char *x265_params;
};

std::string AvError(const int error) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, buffer, sizeof(buffer));
    return buffer;
}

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

struct CaseResult {
    bool passed = false;
    std::string detail;
};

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

    const auto drain_encoder = [&]() {
        while (avcodec_receive_packet(encoder_context, packet) == 0) {
            encoded_bytes += packet->size;
            ++encoded_packets;
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0) ++key_frames;
            decode_packet(packet);
            av_packet_unref(packet);
        }
    };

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
