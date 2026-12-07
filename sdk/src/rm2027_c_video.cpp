// rm2027_c_video.cpp：视频接收器的句柄式 C ABI。
//
// 与消息客户端相同的异常边界约定：所有导出函数捕获全部 C++ 异常，
// 错误通过返回码与 rm_video_receiver_last_error() 暴露。
#include "rm2027_sdk/rm2027_c.h"

#include "rm2027_sdk/video_receiver.hpp"
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace {

thread_local std::string g_video_thread_error;
thread_local std::string g_video_scratch;

void SetThreadError(std::string text) { g_video_thread_error = std::move(text); }

std::string Lowercase(std::string text) {
    for (char &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

}  // namespace

struct rm2027_video_receiver {
    explicit rm2027_video_receiver(rm2027::VideoReceiverOptions options)
        : receiver(std::move(options)) {}

    void SetLastError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
        last_error = std::move(text);
    }

    rm2027::VideoReceiver receiver;
    mutable std::mutex mutex;
    std::string last_error;
};

extern "C" {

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

RM2027_API void rm_video_receiver_destroy(rm2027_video_receiver *receiver) {
    try {
        delete receiver;
    } catch (...) {
        // 析构异常不得穿越 C 边界。
    }
}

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

RM2027_API unsigned long long rm_video_receiver_frame_count(rm2027_video_receiver *receiver) {
    try {
        return receiver == nullptr ? 0ULL : receiver->receiver.frame_count();
    } catch (...) {
        return 0ULL;
    }
}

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
