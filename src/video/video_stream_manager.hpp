// video_stream_manager.hpp：串联 UDP、重组、codec 探测/解码，并独占解码线程。
//
// 线程模型：UDP 收包在 IO 线程（asio io_context），重组与解码在本类创建的单条
// decode_thread 上串行执行，因此 VideoDecoder/VideoShardsManager 的内部状态无需加锁。
// 跨线程入口只有 IO 线程的收包回调与 stop()；stop() 置标志后用 wake() 哨兵唤醒并 join。
// 所有权：解码出的 AVFrame 由解码器持有，仅在帧回调内有效，回调返回即 unref。
#pragma once

#include "io/video_stream_receiver.hpp"
#include "video/video_decoder.hpp"
#include "video/video_shards_manager.hpp"
#include <pch.hpp>
#include <boost/asio.hpp>

namespace RoboGo::video {

// 视频管线门面：构造即开始收包并启动解码线程，析构等价于 stop()。
// 注意：FrameCallback 在解码线程内同步调用，回调里不能做长时间阻塞操作，也不能
//       假定 AVFrame 可跨回调保存（下一帧解码会复用同一个 AVFrame）。
class VideoStreamManager {
public:
    using TimePoint = VideoShardsManager::TimePoint;
    // FrameCallback：frame 指向解码器内部 AVFrame，仅回调期间有效；reassembled_at 是该 AU 的重组完成时刻。
    using FrameCallback = std::function<void(const AVFrame *frame, TimePoint reassembled_at)>;
    // 显示重置通知：codec 切换或分片窗口重置时回调，让显示侧丢弃旧帧、避免混用两种格式。
    using ResetCallback = std::function<void()>;

    // 构造完成后即占用一条解码线程；解码器不可用不会抛异常，只记录错误。
    explicit VideoStreamManager(boost::asio::io_context &io_context,
                                boost::asio::ip::udp::endpoint endpoint,
                                FrameCallback frame_callback,
                                const VideoDecoderConfig &decoder_config = {},
                                ResetCallback display_reset_callback = {});
    ~VideoStreamManager();

    // 幂等停止：关闭接收器 → 置运行标志 → 唤醒并 join 解码线程。
    void stop();

    // 以下为诊断查询：解码器状态在解码线程写、这里无锁读，只用于 UI 展示，不作同步依据。
    [[nodiscard]] bool decoder_available() const { return video_decoder.is_available(); }
    [[nodiscard]] const std::string &decoder_error() const { return video_decoder.last_error(); }
    [[nodiscard]] VideoCodec active_codec() const { return video_decoder.codec(); }
    [[nodiscard]] CodecMode codec_mode() const { return video_decoder.codec_mode(); }

private:
    // 只在解码线程调用：codec 判定 + 流就绪门槛 + 派发解码。
    void HandleCompleteFrame(const std::vector<uint8_t> &frame, TimePoint completed_at);

    // 成员构造顺序即声明顺序：接收器最先创建并注册回调；其回调捕获 this，依赖 io_context 尚未开始分发事件。
    io::VideoStreamReceiver video_stream_receiver;
    VideoDecoder video_decoder;
    VideoShardsManager video_shards_manager;
    // 唯一的解码线程；由 stop() join，析构前必须已退出，否则 std::thread 析构会 terminate。
    std::thread decode_thread;
    // 是否已等到恢复点；只在解码线程读写，故不用原子。
    bool stream_ready = false;
    // 运行标志：stop() 置 false，解码线程每轮循环读取。
    std::atomic<bool> is_running = true;
    // 重置请求标志：目前只由解码线程在格式切换时置位，回到循环头部 exchange 取走并执行一次 reset。
    std::atomic<bool> reset_shards_requested_ = false;
    // 显示重置回调，可为空；调用前必须判空，避免 std::bad_function_call。
    ResetCallback display_reset_callback_;
};

}  // namespace RoboGo::video
