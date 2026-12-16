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

// 固定宽度整数与 uint16_t 端口类型。
#include <cstdint>
// std::unique_ptr：pimpl 所有权。
#include <memory>
// std::string：地址、codec、错误文本。
#include <string>
// std::vector：连续 RGBA 像素缓冲。
#include <vector>

namespace rm2027 {

// 一帧 RGBA 图像（行连续，无 padding）。
struct VideoFrame {
    // 图像宽度（像素）；0 表示尚无有效帧。
    int width = 0;
    // 图像高度（像素）。
    int height = 0;
    // 帧序号，从 1 开始递增。
    std::uint64_t sequence = 0;
    // RGBA8 字节缓冲，长度应为 width * height * 4。
    std::vector<std::uint8_t> rgba;
};

// 视频接收与解码选项。
struct VideoReceiverOptions {
    // UDP 监听地址；0.0.0.0 表示监听所有网卡。
    std::string bind_address = "0.0.0.0";
    // 图传 UDP 端口，必须与发送端一致。
    std::uint16_t port = 3334;
    // 解码模式：hevc | h264 | jpeg | auto。
    std::string codec = "hevc";
    // 非空时从该文件读取 HEVC VPS/SPS/PPS，替代内嵌参数集。
    std::string hevc_param_sets_file;
    // true=没有外部参数集文件时使用内嵌 HEVC 参数集。
    bool use_builtin_hevc_param_sets = true;
};

// UDP 视频接收器（PIMPL 封装）。
class VideoReceiver {
// 公共接口。
public:
    // 按选项构造接收器；此时尚未绑定端口或启动线程。
    explicit VideoReceiver(VideoReceiverOptions options = {});
    // 析构前自动 stop，回收线程与解码器。
    ~VideoReceiver();

    // 内部资源不可复制，避免重复绑定同一 UDP 端口或重复释放解码器。
    VideoReceiver(const VideoReceiver &) = delete;
    // 禁止拷贝赋值。
    VideoReceiver &operator=(const VideoReceiver &) = delete;

    /**
     * @brief 启动接收/解码线程。
     * @return true=启动成功；false=固定 codec 不可用、端口绑定失败或参数错误。
     * @note 一个实例只支持一次 start 生命周期；stop() 后需重新创建实例。
     */
    bool start();
    // 停止并回收线程；可重复调用。
    void stop();

    // 是否处于运行状态；stop 后为 false。
    [[nodiscard]] bool is_running() const;

    /**
     * @brief 等待首帧（或已有帧）并复制最新一帧。
     * @param frame 出参；成功时被替换为最新帧的完整副本。
     * @param timeout_ms 最长等待毫秒数；0 表示只检查当前是否已有帧。
     * @return true=复制成功；false=超时或接收器已停止。
     * @note 复制 RGBA 可能有数 MB，调用频率应按实际显示/处理需求控制。
     */
    bool wait_for_frame(VideoFrame &frame, std::uint32_t timeout_ms = 1000) const;

    // 立即复制最新一帧；尚无帧返回 false。
    bool latest_frame(VideoFrame &frame) const;

    // 自启动以来成功解码的累计帧数。
    [[nodiscard]] std::uint64_t frame_count() const;

    // 最近一次错误（线程安全副本）；无错误时可能为空。
    [[nodiscard]] std::string last_error() const;

// 内部实现。
private:
    // pimpl 隐藏 UDP/FFmpeg/线程等实现类型。
    class Impl;
    // 内部实现独占指针。
    std::unique_ptr<Impl> impl_;
};

}  // namespace rm2027
