// rm2027_c_video.cpp：视频接收器的句柄式 C ABI。
//
// 与消息客户端相同的异常边界约定：所有导出函数捕获全部 C++ 异常，
// 错误通过返回码与 rm_video_receiver_last_error() 暴露。
// 句柄独占一个 VideoReceiver；本层不提供帧回调，调用方用 read_rgba/frame_info 轮询。
#include "rm2027_sdk/rm2027_c.h"

#include "rm2027_sdk/video_receiver.hpp"
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace {

// 线程局部错误文本与返回缓冲：语义与 rm2027_c.cpp 中的同名对象一致。
thread_local std::string g_video_thread_error;
thread_local std::string g_video_scratch;

void SetThreadError(std::string text) { g_video_thread_error = std::move(text); }

// 只处理 ASCII 大小写：codec 名由调用方以 ASCII 传入，非 ASCII 字节保持不变。
std::string Lowercase(std::string text) {
    for (char &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

}  // namespace

// 不透明句柄：只包一个 VideoReceiver 与最近一次错误文本。
// 线程安全：receiver 自身的帧缓冲/错误读写已加锁，这里的 mutex 仅保护 C 层记录的 last_error。
struct rm2027_video_receiver {
    explicit rm2027_video_receiver(rm2027::VideoReceiverOptions options)
        : receiver(std::move(options)) {}

    // 覆盖式记录 C 层错误（例如 start 失败原因），供其它线程查询。
    void SetLastError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
        last_error = std::move(text);
    }

    rm2027::VideoReceiver receiver;
    mutable std::mutex mutex;
    std::string last_error;
};

extern "C" {

/**
 * @brief 创建视频接收器句柄（不启动接收）。
 * @param bind_address UDP 监听地址，NULL 时用 0.0.0.0。
 * @param port 图传端口，0 视为非法。
 * @param codec_mode "hevc"/"h264"/"jpeg"/"auto"（大小写不敏感），NULL 时用 hevc。
 * @param hevc_param_sets_file 外部 HEVC 参数集文件，NULL/空串表示使用内嵌参数集。
 * @return 新句柄；参数非法或异常返回 NULL，原因见 rm_video_receiver_last_error(NULL)。
 * @note codec 在此先做白名单校验：非法值要在创建阶段就报错，而不是等到 start() 才失败。
 */
RM2027_API rm2027_video_receiver *rm_video_receiver_new(const char *bind_address,
                                                        const unsigned short port,
                                                        const char *codec_mode,
                                                        const char *hevc_param_sets_file) {
    try {
        g_video_thread_error.clear();
        if (port == 0) {
            SetThreadError("port 不能为 0");
            return nullptr;
        }
        std::string codec = codec_mode == nullptr ? "hevc" : codec_mode;
        codec = Lowercase(codec);
        if (codec != "hevc" && codec != "h264" && codec != "jpeg" && codec != "auto") {
            SetThreadError("非法 codec: " + codec);
            return nullptr;
        }
        rm2027::VideoReceiverOptions options;
        options.bind_address = bind_address == nullptr ? "0.0.0.0" : bind_address;
        options.port = port;
        options.codec = codec;
        options.hevc_param_sets_file =
                hevc_param_sets_file == nullptr ? "" : hevc_param_sets_file;
        return new rm2027_video_receiver(std::move(options));
    } catch (const std::bad_alloc &) {
        SetThreadError("内存不足");
        return nullptr;
    } catch (...) {
        SetThreadError("创建视频接收器失败");
        return nullptr;
    }
}

// 销毁句柄；内部析构会先 stop 接收线程，调用方无需事先 stop。传 NULL 安全。
RM2027_API void rm_video_receiver_destroy(rm2027_video_receiver *receiver) {
    try {
        delete receiver;
    } catch (...) {
        // 析构异常不得穿越 C 边界。
    }
}

/**
 * @brief 启动 UDP 接收与解码线程；非阻塞。
 * @return RM2027_OK；空句柄 INVALID_ARG；绑定端口或解码器不可用等启动失败返回 INTERNAL。
 * @note 注意：同一个实例只支持一次 start 生命周期，stop() 后再次 start 会失败，
 *       调用方需销毁并重建句柄（底层 io_context 无法安全复用）。
 */
RM2027_API int rm_video_receiver_start(rm2027_video_receiver *receiver) {
    try {
        g_video_thread_error.clear();
        if (receiver == nullptr) {
            SetThreadError("receiver 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        if (!receiver->receiver.start()) {
            const std::string reason = receiver->receiver.last_error();
            SetThreadError(reason.empty() ? "启动视频接收器失败" : reason);
            receiver->SetLastError(g_video_thread_error);
            return RM2027_ERR_INTERNAL;
        }
        receiver->SetLastError(std::string{});
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("start 异常");
        return RM2027_ERR_INTERNAL;
    }
}

// 停止并回收接收线程；可重复调用，失败（空句柄）返回 INVALID_ARG。
RM2027_API int rm_video_receiver_stop(rm2027_video_receiver *receiver) {
    try {
        g_video_thread_error.clear();
        if (receiver == nullptr) {
            SetThreadError("receiver 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        receiver->receiver.stop();
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("stop 异常");
        return RM2027_ERR_INTERNAL;
    }
}

/**
 * @brief 只查询最新帧的尺寸与序号，不复制像素。
 * @param receiver 句柄。
 * @param width 输出宽度（像素）。
 * @param height 输出高度（像素）。
 * @param sequence 输出帧序号（从 1 递增）。
 * @return RM2027_OK；尚无帧返回 RM2027_ERR_NO_FRAME；空指针返回 INVALID_ARG。
 * @note 适合调用方先问尺寸再分配缓冲、然后调用 read_rgba 的用法。
 */
RM2027_API int rm_video_receiver_frame_info(rm2027_video_receiver *receiver, int *width,
                                            int *height, unsigned long long *sequence) {
    try {
        if (receiver == nullptr || width == nullptr || height == nullptr || sequence == nullptr) {
            SetThreadError("receiver/width/height/sequence 不能为空");
            return RM2027_ERR_INVALID_ARG;
        }
        rm2027::VideoFrame frame;
        if (!receiver->receiver.latest_frame(frame)) {
            return RM2027_ERR_NO_FRAME;
        }
        *width = frame.width;
        *height = frame.height;
        *sequence = frame.sequence;
        return RM2027_OK;
    } catch (...) {
        SetThreadError("frame_info 异常");
        return RM2027_ERR_INTERNAL;
    }
}

/**
 * @brief 等待并复制最新一帧 RGBA 像素到调用方缓冲。
 * @param receiver 句柄。
 * @param buffer 目标缓冲，容量需 >= width*height*4。
 * @param capacity buffer 的字节容量；不足时返回 INVALID_ARG 且不写入。
 * @param width 输出宽度。
 * @param height 输出高度。
 * @param sequence 输出帧序号。
 * @param timeout_ms 等待"已有可用帧"的超时毫秒数；尚无帧时最多阻塞这么久。
 * @return RM2027_OK；超时无帧返回 NO_FRAME；容量不足/空指针返回 INVALID_ARG。
 * @note 注意：容量校验发生在等待之后，若容量不足则本次已取到的帧被丢弃，需重新调用。
 */
RM2027_API int rm_video_receiver_read_rgba(rm2027_video_receiver *receiver,
                                           unsigned char *buffer,
                                           const unsigned long long capacity, int *width,
                                           int *height, unsigned long long *sequence,
                                           const unsigned int timeout_ms) {
    try {
        g_video_thread_error.clear();
        if (receiver == nullptr || buffer == nullptr || width == nullptr || height == nullptr ||
            sequence == nullptr) {
            SetThreadError("receiver/buffer/width/height/sequence 不能为空");
            return RM2027_ERR_INVALID_ARG;
        }
        rm2027::VideoFrame frame;
        if (!receiver->receiver.wait_for_frame(frame, timeout_ms)) {
            return RM2027_ERR_NO_FRAME;
        }
        if (capacity < frame.rgba.size()) {
            SetThreadError("缓冲区不足：需要 " + std::to_string(frame.rgba.size()) +
                           " 字节，实际 " + std::to_string(capacity));
            return RM2027_ERR_INVALID_ARG;
        }
        std::memcpy(buffer, frame.rgba.data(), frame.rgba.size());
        *width = frame.width;
        *height = frame.height;
        *sequence = frame.sequence;
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("read_rgba 异常");
        return RM2027_ERR_INTERNAL;
    }
}

// 已解码帧累计数；空句柄返回 0。
RM2027_API unsigned long long rm_video_receiver_frame_count(rm2027_video_receiver *receiver) {
    try {
        return receiver == nullptr ? 0ULL : receiver->receiver.frame_count();
    } catch (...) {
        return 0ULL;
    }
}

/**
 * @brief 取最近一次错误文本。
 * @param receiver 句柄，可为 NULL（只返回本线程记录的错误）。
 * @return 指向线程局部缓冲的字符串，调用方不得释放；会被本线程后续调用覆盖。
 * @note 优先级：本线程刚发生的错误 > C 层记录的错误 > VideoReceiver 内部错误。
 */
RM2027_API const char *rm_video_receiver_last_error(rm2027_video_receiver *receiver) {
    try {
        if (!g_video_thread_error.empty()) {
            return g_video_thread_error.c_str();
        }
        if (receiver == nullptr) {
            return "";
        }
        std::lock_guard<std::mutex> lock(receiver->mutex);
        g_video_scratch = receiver->last_error;
        if (g_video_scratch.empty()) {
            g_video_scratch = receiver->receiver.last_error();
        }
        return g_video_scratch.c_str();
    } catch (...) {
        return "last_error 异常";
    }
}

}  // extern "C"
