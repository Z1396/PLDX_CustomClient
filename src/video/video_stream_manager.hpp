// video_stream_manager.hpp：串联 UDP、重组、codec 探测/解码，并独占解码线程。
#pragma once

#include "io/video_stream_receiver.hpp"
#include "video/video_decoder.hpp"
#include "video/video_shards_manager.hpp"
#include <pch.hpp>
#include <boost/asio.hpp>

namespace RoboGo::video {

class VideoStreamManager {
public:
    using TimePoint = VideoShardsManager::TimePoint;
    using FrameCallback = std::function<void(const AVFrame *frame, TimePoint reassembled_at)>;
    using ResetCallback = std::function<void()>;

    explicit VideoStreamManager(boost::asio::io_context &io_context,
                                boost::asio::ip::udp::endpoint endpoint,
                                FrameCallback frame_callback,
                                const VideoDecoderConfig &decoder_config = {},
                                ResetCallback display_reset_callback = {});
    ~VideoStreamManager();

    void stop();

    [[nodiscard]] bool decoder_available() const { return video_decoder.is_available(); }
    [[nodiscard]] const std::string &decoder_error() const { return video_decoder.last_error(); }
    [[nodiscard]] VideoCodec active_codec() const { return video_decoder.codec(); }
    [[nodiscard]] CodecMode codec_mode() const { return video_decoder.codec_mode(); }

private:
    void HandleCompleteFrame(const std::vector<uint8_t> &frame, TimePoint completed_at);

    io::VideoStreamReceiver video_stream_receiver;
    VideoDecoder video_decoder;
    VideoShardsManager video_shards_manager;
    std::thread decode_thread;
    bool stream_ready = false;
    std::atomic<bool> is_running = true;
    std::atomic<bool> reset_shards_requested_ = false;
    ResetCallback display_reset_callback_;
};

}  // namespace RoboGo::video
