// HEVC 编码参数矩阵（Task 12b）。
//
// 测试策略：直接链接 3rdparty/ffmpeg 的静态库，用 libx265 编码合成画面，再用同库 HEVC 解码器
// 回读，逐项验证分辨率 / GOP / B 帧 / intra-refresh / 10bit / 4:4:4。
// 每个配置独立输出 PASS/FAIL 与原因；任一失败返回非 0，供 CTest 门禁。
// 每档都创建并释放独立的编码器、解码器、AVFrame 和 AVPacket，防止资源泄漏影响后续档位。
//
// 锁死的契约：发给赛事系统的 HEVC 码流必须能被同版本 FFmpeg 解回“相同分辨率 + 相同像素格式”。
// 失败通常意味着：静态库被裁剪（缺 libx265 或 HEVC 解码器）、x265 profile 参数不兼容，
// 或上游误把某个配置改成当前构建不支持的形式。
extern "C" {
#include <libavcodec/avcodec.h>   // 编码器/解码器、AVCodecContext、AVPacket。
#include <libavutil/error.h>      // av_strerror：把 FFmpeg 错误码转成文本。
#include <libavutil/imgutils.h>   // 图像工具与帧缓冲相关声明。
#include <libavutil/opt.h>        // av_opt_set：设置 x265 preset/profile/私有参数。
#include <libavutil/pixdesc.h>    // 像素格式描述符：位深、色度子采样。
}

#include <algorithm>  // std::max：保证最低测试帧数。
#include <cstdint>    // std::int64_t 等固定宽度类型。
#include <cstdio>     // snprintf 与测试结果输出。
#include <cstring>    // 字符串/内存相关 FFmpeg 辅助依赖。
#include <iterator>   // std::size：编译期计算矩阵档位数。
#include <string>     // 失败原因和结果详情。
#include <vector>     // 临时数据集合；矩阵主体使用原生数组。

namespace {

// 一档待验证的编码配置。
struct MatrixCase {
    // 用例名，直接出现在 PASS/FAIL 行，便于在 CTest 日志里定位
    const char *name;
    int width;   // 编码及回读期望宽度。
    int height;  // 编码及回读期望高度。
    // 输入像素格式；解码回读时必须与原样一致才算通过
    AVPixelFormat pixel_format;
    int gop;       // GOP 长度，用于覆盖关键帧间隔。
    int b_frames;  // 最大 B 帧数，验证重排和刷新尾部帧。
    // 传给 libx265 的 profile 名；nullptr 表示由像素格式推断
    const char *profile;
    // 额外 x265 参数；nullptr 表示无
    const char *x265_params;
};

// 把 FFmpeg 错误码翻成可读字符串：用例失败时要能直接看出是 EINVAL 还是 ENOMEM。
std::string AvError(const int error) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};  // FFmpeg 推荐长度的错误文本缓冲。
    av_strerror(error, buffer, sizeof(buffer));  // 转换错误码；未知错误时也会写入可诊断文本。
    return buffer;                               // 构造成 std::string 返回。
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
    // 根据帧的 format 查询像素格式描述符。
    const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(frame->format));  // 查询当前帧像素格式描述符。
    if (descriptor == nullptr) return false;             // 未知格式无法确定位深和平面布局。
    const int depth = descriptor->comp[0].depth;         // 以亮度分量位深作为每像素写入位数。
    const int chroma_width = frame->width >> descriptor->log2_chroma_w;   // 按水平色度子采样计算宽。
    const int chroma_height = frame->height >> descriptor->log2_chroma_h; // 按垂直色度子采样计算高。
    // 填充单个平面；plane 编号参与颜色值计算，避免三个平面完全相同。
    const auto fill_plane = [](std::uint8_t *data, const int linesize, const int width,
                               // 参数续行：编码高度与编码次数。
                               const int height, const int depth, const int index,
                               // 参数续行：用例索引与平面索引。
                               const int plane) {
        const int max_value = (1 << depth) - 1;  // 当前位深允许的最大样本值。
        // 逐行遍历平面。
        for (int y = 0; y < height; ++y) {
            // 逐列遍历平面。
            for (int x = 0; x < width; ++x) {
                const int value = (x * (plane + 1) + y * 3 + index * 11) & max_value;  // 坐标和帧号生成渐变纹理并限制在位深内。
                // 高位深格式按 uint16 写入样本。
                if (depth > 8) {
                    // 将样本值以 uint16 写入对应位置。
                    reinterpret_cast<std::uint16_t *>(data + y * linesize)[x] =
                            static_cast<std::uint16_t>(value);  // 高位深按本机 uint16 写入每样本。
                // 8bit 格式按字节写入。
                } else {
                    data[y * linesize + x] = static_cast<std::uint8_t>(value);  // 8bit 格式逐字节写入。
                }
            }
        }
    };
    // 用整帧宽高填充 Y 平面。
    fill_plane(frame->data[0], frame->linesize[0], frame->width, frame->height, depth,
               frame_index, 0);  // 填充 Y 平面，使用整帧宽高。
    // 存在 U 平面时填充色度分量。
    if (frame->data[1] != nullptr) {
        // 用色度宽高填充 U 平面。
        fill_plane(frame->data[1], frame->linesize[1], chroma_width, chroma_height, depth,
                   frame_index, 1);  // 填充 U 平面；打包格式可能没有独立 data[1]。
    }
    // 存在 V 平面时填充色度分量。
    if (frame->data[2] != nullptr) {
        // 用色度宽高填充 V 平面。
        fill_plane(frame->data[2], frame->linesize[2], chroma_width, chroma_height, depth,
                   frame_index, 2);  // 填充 V 平面。
    }
    return true;  // 三个可用平面均已填充。
}

// 单个配置的结果：passed 决定退出码，detail 无论成败都打印，便于事后比对码流参数。
struct CaseResult {
    bool passed = false;  // 默认失败，只有全部回读契约满足才置 true。
    std::string detail;   // 统计信息或失败原因。
};

/**
 * @brief 跑完一档配置：建编码器 -> 编码 N 帧 -> 同时解码回读 -> 判定。
 * @param test_case 待验证配置。
 * @return 结果对象；失败时 detail 给出中文原因与 FFmpeg 原始错误。
 * @note 每个提前返回分支都必须释放已分配的资源，避免矩阵多档跑完后内存/句柄泄漏干扰后续档位。
 *       通过条件是“有输出包、有解出帧、分辨率与像素格式都与输入一致”，只解出帧不算通过。
 */
CaseResult RunCase(const MatrixCase &test_case) {
    CaseResult result;  // 默认失败结果。
    const AVCodec *encoder = avcodec_find_encoder_by_name("libx265");  // 查找静态构建中的 x265 编码器。
    // 找不到编码器时记录能力错误并返回。
    if (encoder == nullptr) {
        result.detail = "找不到 libx265 编码器（当前 FFmpeg 未启用 HEVC 编码）";  // 记录构建能力错误。
        return result;  // 尚未分配资源，直接返回。
    }

    AVCodecContext *encoder_context = avcodec_alloc_context3(encoder);  // 分配编码器上下文。
    // 编码器上下文分配失败时记录原因。
    if (encoder_context == nullptr) {
        result.detail = "avcodec_alloc_context3(libx265) 失败";  // 通常是内存不足。
        return result;  // 无需释放编码器指针。
    }
    // 参数设置：码率与缓冲区都取 4Mbps 固定值，只让待验证项（分辨率/GOP/B 帧/profile）变化，
    // 避免多因素混在一起导致失败时无法归因。
    encoder_context->width = test_case.width;       // 输入/输出宽度。
    encoder_context->height = test_case.height;      // 输入/输出高度。
    encoder_context->pix_fmt = test_case.pixel_format;  // 输入像素格式和 profile 推导依据。
    encoder_context->time_base = AVRational{1, 30};  // PTS 时间单位为 1/30 秒。
    encoder_context->framerate = AVRational{30, 1}; // 声明 30fps。
    encoder_context->gop_size = test_case.gop;      // GOP 长度由矩阵项控制。
    encoder_context->max_b_frames = test_case.b_frames;  // B 帧数量由矩阵项控制。
    encoder_context->bit_rate = 4'000'000;          // 固定平均码率 4Mbps。
    encoder_context->rc_max_rate = encoder_context->bit_rate;  // 最大码率同为 4Mbps。
    encoder_context->rc_buffer_size = encoder_context->bit_rate;  // 码率控制缓冲区取 1 秒码率。
    encoder_context->thread_count = 2;              // 固定两线程，降低矩阵资源波动。

    // preset 固定 ultrafast：用例只关心参数组合能否成立，不追求压缩率，也让矩阵跑得快。
    av_opt_set(encoder_context->priv_data, "preset", "ultrafast", 0);  // 所有档位共用最快预设。
    // 显式指定 profile 项写入 x265 profile 参数。
    if (test_case.profile != nullptr) {
        av_opt_set(encoder_context->priv_data, "profile", test_case.profile, 0);  // 显式指定 main10/main444 等 profile。
    }
    // 传入私有 x265 参数（如 intra-refresh）。
    if (test_case.x265_params != nullptr) {
        av_opt_set(encoder_context->priv_data, "x265-params", test_case.x265_params, 0);  // 传入 intra-refresh 等私有参数。
    }

    int error = avcodec_open2(encoder_context, encoder, nullptr);  // 应用参数并打开编码器。
    // 打开编码器失败时释放上下文并返回。
    if (error < 0) {
        result.detail = "avcodec_open2 失败: " + AvError(error);  // 保留 FFmpeg 原始错误。
        avcodec_free_context(&encoder_context);                   // 释放已分配但打开失败的上下文。
        return result;                                            // 返回失败档位。
    }

    // 解码器用同一份静态库的默认配置打开：验证的是“本构建产出的码流本构建能解”，
    // 不引入外部解码路径，避免把第三方行为混进结果。
    const AVCodec *decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);  // 查找 HEVC 解码器。
    // 找到 HEVC 解码器时才分配上下文。
    AVCodecContext *decoder_context = decoder != nullptr ? avcodec_alloc_context3(decoder)
                                                         : nullptr;  // 找到解码器时才分配上下文。
    // 解码器创建或打开失败时释放已分配资源并返回。
    if (decoder_context == nullptr ||
        // 条件续行：解码器参数打开失败。
        avcodec_open2(decoder_context, decoder, nullptr) < 0) {
        result.detail = "HEVC 解码器不可用";       // 分配失败或打开失败都归为解码能力不足。
        avcodec_free_context(&encoder_context);   // 先释放编码器。
        if (decoder_context != nullptr) avcodec_free_context(&decoder_context);  // 再释放可能已分配的解码器。
        return result;                            // 无其他堆资源。
    }

    AVFrame *frame = av_frame_alloc();    // 编码输入帧。
    AVPacket *packet = av_packet_alloc(); // 复用的编码输出包。
    frame->format = test_case.pixel_format;  // 设置输入帧格式。
    frame->width = test_case.width;          // 设置输入帧宽。
    frame->height = test_case.height;        // 设置输入帧高。
    error = av_frame_get_buffer(frame, 0);   // 按格式和宽高分配像素缓冲。
    // 帧或包分配失败时释放全部资源并返回。
    if (error < 0 || packet == nullptr) {
        result.detail = "分配 AVFrame/AVPacket 失败: " + AvError(error);  // 记录分配错误。
        av_frame_free(&frame);                  // 即使分配失败也安全释放。
        av_packet_free(&packet);                // 释放 packet（若存在）。
        avcodec_free_context(&encoder_context); // 释放编码器。
        avcodec_free_context(&decoder_context); // 释放解码器。
        return result;                          // 返回失败。
    }

    std::int64_t encoded_bytes = 0;  // 所有编码包的累计字节数。
    int encoded_packets = 0;         // 输出包总数。
    int key_frames = 0;             // 带 KEY 标志的包数。
    int decoded_frames = 0;         // 解码器实际输出的帧数。
    int decoded_width = 0;          // 首帧回读宽度，0 表示尚未收到帧。
    int decoded_height = 0;         // 首帧回读高度。
    int decoded_format = AV_PIX_FMT_NONE;  // 首帧回读像素格式。

    // 解码用的 lambda：把编码产出的每个包立刻喂给同库 HEVC 解码器，
    // 记录首帧的宽高与像素格式（后续帧应与之相同，只需验证一次）。
    const auto decode_packet = [&](const AVPacket *encoded) {
        if (avcodec_send_packet(decoder_context, encoded) < 0) return;  // 发送失败时跳过该包，最终 decoded 数会暴露问题。
        // 循环取出解码器输出帧。
        while (true) {
            AVFrame *decoded = av_frame_alloc();  // 每次接收都分配独立帧。
            const int receive = avcodec_receive_frame(decoder_context, decoded);  // 尝试取出解码帧。
            // 无更多输出帧时释放临时帧并结束。
            if (receive < 0) {
                av_frame_free(&decoded);  // EAGAIN/EOF/错误时释放空帧。
                break;                    // 当前输出队列已取空。
            }
            ++decoded_frames;  // 每收到一帧计数加一。
            // 记录首帧的宽高与像素格式。
            if (decoded_width == 0) {
                decoded_width = decoded->width;    // 记录首帧宽度。
                decoded_height = decoded->height;  // 记录首帧高度。
                decoded_format = decoded->format;  // 记录首帧像素格式。
            }
            av_frame_free(&decoded);  // 本测试不保留像素，检查完元数据立即释放。
        }
    };

    // 取空编码器输出队列：累计字节/包数/关键帧数，并同步交给解码器。
    const auto drain_encoder = [&]() {
        // 逐个取出编码器输出包。
        while (avcodec_receive_packet(encoder_context, packet) == 0) {
            encoded_bytes += packet->size;  // 累计码流字节数。
            ++encoded_packets;               // 累计输出包数。
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0) ++key_frames;  // 统计关键帧包。
            decode_packet(packet);           // 立即解码，避免积压。
            av_packet_unref(packet);         // 释放包内缓冲，供下一次 receive 复用。
        }
    };

    // 帧数取 max(12, gop + 2)：过短可能连一个关键帧都出不来，过长则白拖慢矩阵总时长；
    // gop + 2 保证越过一次 GOP 边界再多编两帧，能同时覆盖旧 GOP 结束与新关键帧。
    const int frame_count = std::max(12, test_case.gop + 2);
    bool send_failed = false;  // 填充或发送失败时跳过 flush，避免把额外错误混入原因。
    // 按目标帧数逐帧填充并送入编码器。
    for (int index = 0; index < frame_count; ++index) {
        // 确保帧缓冲可写并填充合成画面。
        if (av_frame_make_writable(frame) < 0 || !FillFrame(frame, index)) {
            result.detail = "填充测试帧失败";  // 缓冲不可写或像素格式未知。
            send_failed = true;                // 标记失败并停止造帧。
            // 跳出编码循环（收到 EOF 或错误）。
            break;
        }
        frame->pts = index;  // 连续递增显示时间戳，配合 30fps time_base。
        error = avcodec_send_frame(encoder_context, frame);  // 发送当前帧给编码器。
        // EAGAIN 表示编码器内部队列已满（x265 有 lookahead），必须先抽空输出再重发同一帧，
        // 否则这一帧会被丢弃，导致后续码流时间戳不连续。
        while (error == AVERROR(EAGAIN)) {
            drain_encoder();  // 取空已编码包并送解码器。
            error = avcodec_send_frame(encoder_context, frame);  // 重发尚未被接收的同一帧。
        }
        // 解码出错时记录并结束当前取样帧。
        if (error < 0) {
            result.detail = "avcodec_send_frame 失败: " + AvError(error);  // 记录真实发送错误。
            send_failed = true;  // 停止后续帧。
            // 跳出解码循环（收到 EOF）。
            break;
        }
        drain_encoder();  // 每帧发送后尽量取走输出，控制编码器延迟队列。
    }
    // 正常结束后刷新两端：先送 nullptr 让编码器吐出剩余包，再刷新解码器取出尾部帧。
    // 只有刷新完成，B 帧重排带来的延迟帧才会被计入 decoded_frames。
    if (!send_failed) {
        avcodec_send_frame(encoder_context, nullptr);  // 通知编码器输入结束。
        drain_encoder();                               // 取出 lookahead/B 帧缓存中的剩余包。
        avcodec_send_packet(decoder_context, nullptr);  // 通知解码器输入结束。
        // 读取解码器输出帧直到暂时无数据。
        while (true) {
            AVFrame *decoded = av_frame_alloc();  // 分配尾部解码帧。
            const int receive = avcodec_receive_frame(decoder_context, decoded);  // 取刷新后的延迟帧。
            // 读取失败（EAGAIN 等）时结束本轮。
            if (receive < 0) {
                av_frame_free(&decoded);  // 没有更多帧时释放空帧。
                // 跳出解码循环（一帧解码完成）。
                break;
            }
            ++decoded_frames;  // 尾部帧也计入总数。
            // 条件续行：尚未解出有效宽度。
            if (decoded_width == 0) {
                decoded_width = decoded->width;    // 若此前无输出，则记录首帧宽。
                decoded_height = decoded->height;  // 记录首帧高。
                decoded_format = decoded->format;  // 记录首帧格式。
            }
            av_frame_free(&decoded);  // 释放尾部帧。
        }
    }

    const char *input_format_name = av_get_pix_fmt_name(test_case.pixel_format);  // 输入格式可读名，用于失败详情。
    // 获取解码输出像素格式名称。
    const char *decoded_format_name = av_get_pix_fmt_name(
            static_cast<AVPixelFormat>(decoded_format));  // 回读格式可读名。
    char detail[512];  // 固定大小的统计文本缓冲。
    // 格式化用例结果详情。
    std::snprintf(detail, sizeof(detail),
                  // 详情续行：帧数、包数、关键帧数、字节数统计。
                  "frames=%d packets=%d keyframes=%d bytes=%lld decoded=%d %dx%d %s",
                  // 详情续行：帧计数与关键帧计数参数。
                  frame_count, encoded_packets, key_frames,
                  // 详情续行：编码字节数与解码帧数。
                  static_cast<long long>(encoded_bytes), decoded_frames,
                  // 详情续行：解码宽高与像素格式名。
                  decoded_width, decoded_height,
                  decoded_format_name != nullptr ? decoded_format_name : "(none)");  // 未知格式名用 (none) 避免空指针。
    result.detail = detail;  // 保存统计信息，成功和失败都会打印。

    // 判定：必须真的产出了包、解出了帧，且回读的宽高与像素格式与输入完全一致。
    if (!send_failed && encoded_packets > 0 && decoded_frames > 0 &&
        // 条件续行：校验宽高与像素格式符合用例期望。
        decoded_width == test_case.width && decoded_height == test_case.height &&
        // 条件续行：校验像素格式一致。
        decoded_format == test_case.pixel_format) {
        result.passed = true;  // 所有编码、解码和格式契约均满足。
    // 否则若编码发送未失败则记录不匹配详情。
    } else if (!send_failed) {
        // 详情续行：期望宽高。
        result.detail += "（期望 " + std::to_string(test_case.width) + "x" +
                         // 详情续行：期望像素格式。
                         std::to_string(test_case.height) + " " +
                         (input_format_name != nullptr ? input_format_name : "?") + "）";  // 附加期望值便于对比回读值。
    }

    av_frame_free(&frame);              // 释放编码输入帧及像素缓冲。
    av_packet_free(&packet);            // 释放编码输出包。
    avcodec_free_context(&encoder_context);  // 释放编码器上下文。
    avcodec_free_context(&decoder_context);  // 释放解码器上下文。
    return result;                      // 返回该档位的 PASS/FAIL 与详情。
}

}  // namespace

/**
 * @brief 运行整个编码矩阵并汇总。
 * @return 0 表示全部档位通过；1 表示缺 libx265 或至少一档失败。
 * @note libx265 缺失时直接整体失败：这是构建配置问题，不该被当成“只是某一档不支持”。
 */
int main() {
    // 矩阵用例数组起始。
    const MatrixCase cases[] = {
            {"720p_gop30_bf0", 1280, 720, AV_PIX_FMT_YUV420P, 30, 0, nullptr, nullptr},  // 720p 基线，无 B 帧。
            {"1080p_gop60_bf2", 1920, 1080, AV_PIX_FMT_YUV420P, 60, 2, nullptr, nullptr},  // 1080p、GOP60、2 个 B 帧。
            {"1080p_gop120_bf0", 1920, 1080, AV_PIX_FMT_YUV420P, 120, 0, nullptr, nullptr},  // 长 GOP 边界。
            // 用例：720p 帧内刷新（每秒 60 帧）。
            {"720p_intra_refresh", 1280, 720, AV_PIX_FMT_YUV420P, 60, 0, nullptr,
             "intra-refresh=1"},  // 帧内刷新参数。
            {"720p_main10", 1280, 720, AV_PIX_FMT_YUV420P10LE, 30, 0, "main10", nullptr},  // 10bit 4:2:0。
            {"720p_main444", 1280, 720, AV_PIX_FMT_YUV444P, 30, 0, "main444-8", nullptr},  // 8bit 4:4:4。
            // 用例：720p main444 10bit 编码。
            {"720p_main444_10", 1280, 720, AV_PIX_FMT_YUV444P10LE, 30, 0, "main444-10",
             nullptr},  // 10bit 4:4:4。
    };

    // 条件续行：当前环境缺少 libx265 编码器。
    if (avcodec_find_encoder_by_name("libx265") == nullptr) {
        std::printf("[FAIL] libx265 未编译进当前 FFmpeg\n");  // 明确报告构建依赖缺失。
        return 1;  // 整个矩阵无法执行，直接失败。
    }

    int failures = 0;  // 失败档位数。
    // 遍历执行所有矩阵用例。
    for (const MatrixCase &test_case : cases) {
        const CaseResult result = RunCase(test_case);  // 每档独立创建并释放资源。
        // 打印单用例结果行。
        std::printf("[%s] %s %s\n", result.passed ? "PASS" : "FAIL", test_case.name,
                    result.detail.c_str());  // 输出档位名、结论和统计/错误详情。
        if (!result.passed) ++failures;  // 累计失败档位。
    }
    std::printf("HEVC 编码矩阵：%zu 项，失败 %d\n", std::size(cases), failures);  // 输出总数和失败数。
    return failures == 0 ? 0 : 1;  // 任一档失败则 CTest 失败。
}
