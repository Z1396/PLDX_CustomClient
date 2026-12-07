// video_receiver.hpp：RM2027 独立视频接收器（pimpl）。
//
// 复用主程序同一套 UDP 分片重组、codec 探测与 FFmpeg 解码实现，但不依赖
// ImGui / State / 主程序日志抓包；解码结果统一转换为 RGBA，供 C ABI 与 Python 使用。
//
// 线程与生命周期契约：
// - start() 非阻塞：内部创建 IO 线程与解码线程；stop() 可重复调用，析构时自动 stop()。
// - 帧回调/转换在 SDK 解码线程执行；wait_for_frame() 可在任意线程调用。
// - 公共头不暴露 FFmpeg/Boost 类型，内部实现通过 pimpl 隐藏。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rm2027 {

// 一帧 RGBA 图像（行连续，无 padding）。
struct VideoFrame {
    int width = 0;
    int height = 0;
    std::uint64_t sequence = 0;          // 从 1 开始递增
    std::vector<std::uint8_t> rgba;      // width * height * 4
};

struct VideoReceiverOptions {
    std::string bind_address = "0.0.0.0";  // UDP 监听地址
    std::uint16_t port = 3334;             // 图传端口
    std::string codec = "hevc";            // hevc | h264 | jpeg | auto
    std::string hevc_param_sets_file;      // 非空时替代内嵌参数集
    bool use_builtin_hevc_param_sets = true;
};

class VideoReceiver {
public:
    explicit VideoReceiver(VideoReceiverOptions options = {});
    ~VideoReceiver();

    VideoReceiver(const VideoReceiver &) = delete;
    VideoReceiver &operator=(const VideoReceiver &) = delete;

    // 启动接收/解码线程；固定 codec 不可用时返回 false。
    // 一个实例只支持一次 start 生命周期；stop() 后需重新创建实例。
    bool start();
    // 停止并回收线程；可重复调用。
    void stop();

    [[nodiscard]] bool is_running() const;

    // 等待首帧（或已有帧）并复制最新一帧；超时返回 false。
    bool wait_for_frame(VideoFrame &frame, std::uint32_t timeout_ms = 1000) const;

    // 立即复制最新一帧；尚无帧返回 false。
    bool latest_frame(VideoFrame &frame) const;

    [[nodiscard]] std::uint64_t frame_count() const;

    // 最近一次错误（线程安全副本）。
    [[nodiscard]] std::string last_error() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rm2027
