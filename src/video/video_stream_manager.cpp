#include <boost/asio.hpp>

#include "video_stream_manager.hpp"
#include "app/perf_stats.hpp"
namespace RoboGo::video {
namespace perf = RoboGo::app::perf;

VideoStreamManager::VideoStreamManager(boost::asio::io_context &io_context,
                                       boost::asio::ip::udp::endpoint endpoint,
                                       FrameCallback frame_callback,
                                       const VideoDecoderConfig &decoder_config,
                                       ResetCallback display_reset_callback)
    : video_stream_receiver(io_context, endpoint,
                            [this](const uint8_t *data, size_t size) {
                                video_shards_manager.on_receive_shard(data, size);
                            }),
      video_decoder(std::move(frame_callback), decoder_config),
      display_reset_callback_(std::move(display_reset_callback)) {
    SPDLOG_INFO("创建视频流管理器 endpoint={}:{} codec={}",
                endpoint.address().to_string(), endpoint.port(),
                ToString(decoder_config.codec_mode));
    if (!video_decoder.is_available() && decoder_config.codec_mode != CodecMode::Auto) {
        SPDLOG_ERROR("视频解码器不可用：{}；本次运行无 UDP 画面，其余界面功能正常",
                     video_decoder.last_error());
    }

    video_shards_manager.set_timed_frame_callback(
        [this](const std::vector<uint8_t> &frame, TimePoint completed_at) {
            HandleCompleteFrame(frame, completed_at);
        });

    decode_thread = std::thread([this]() {
        SPDLOG_INFO("视频解码线程已启动");
        while (is_running.load(std::memory_order_relaxed)) {
            if (reset_shards_requested_.exchange(false, std::memory_order_acq_rel)) {
                video_shards_manager.reset();
                stream_ready = false;
                if (display_reset_callback_) display_reset_callback_();
            }
            if (!video_shards_manager.handle_once()) break;
        }
        SPDLOG_INFO("视频解码线程已退出");
    });
}

VideoStreamManager::~VideoStreamManager() { stop(); }

void VideoStreamManager::HandleCompleteFrame(const std::vector<uint8_t> &frame,
                                             const TimePoint completed_at) {
    const VideoCodec detected = DetectCodec(frame);
    const CodecMode mode = video_decoder.codec_mode();

    if (mode == CodecMode::Auto) {
        if (detected != VideoCodec::Unknown && detected != video_decoder.codec()) {
            SPDLOG_INFO("探测到视频 codec={}，重置 parser/decoder/分片与显示队列",
                        ToString(detected));
            const bool was_unavailable = !video_decoder.is_available();
            if (!video_decoder.SetCodec(detected)) {
                SPDLOG_ERROR("探测到的 codec={} 无法启用：{}", ToString(detected),
                             video_decoder.last_error());
                stream_ready = false;
                perf::AddVideoCounter(VideoCounter::DecodeErrors);
                return;
            }
            if (!was_unavailable) {
                // 真正的格式切换才清空分片；首个解码器打开时不能清掉正在处理的 AU。
                reset_shards_requested_.store(true, std::memory_order_release);
                stream_ready = false;
                if (display_reset_callback_) display_reset_callback_();
                // 旧格式的缓存/参考链已失效，从下一完整 AU 开始。
                return;
            }
        } else if (video_decoder.codec() == VideoCodec::Unknown ||
                   !video_decoder.is_available()) {
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            return;
        }
    }

    const VideoCodec active = video_decoder.codec();
    if (detected != VideoCodec::Unknown && detected != active && mode != CodecMode::Auto) {
        // 固定模式不自动切换；明确计数并等待用户/配置纠正，避免把 H264 当 HEVC 喂入。
        SPDLOG_WARN("码流疑似 {}，但当前固定 codec={}；丢弃该 AU（可用 --video-codec auto）",
                    ToString(detected), ToString(active));
        perf::AddVideoCounter(VideoCounter::DecodeErrors);
        video_decoder.SetWaitingKeyframe(true);
        return;
    }

    video_decoder.ObserveInBandParameterSets(frame);
    const bool random_access = IsRandomAccessPoint(frame, active);
    if (!stream_ready) {
        // 晚启动且无码流内参数时，内嵌/外部 extradata 允许从首个 AU 起解；
        // 没有参数集兜底则严格等待 VPS/SPS/PPS/IDR，避免无效参考链。
        const bool has_hevc_fallback = active == VideoCodec::Hevc &&
                                       video_decoder.has_hevc_fallback();
        if (!random_access && !has_hevc_fallback) {
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            video_decoder.SetWaitingKeyframe(true);
            return;
        }
        stream_ready = true;
        video_decoder.SetWaitingKeyframe(false);
        SPDLOG_INFO("视频流已就绪 codec={} frame_bytes={} random_access={} fallback_extradata={}",
                    ToString(active), frame.size(), random_access, has_hevc_fallback);
    }

    video_decoder.decode_frame_at(frame, completed_at);
}

void VideoStreamManager::stop() {
    SPDLOG_INFO("收到视频流管理器停止请求");
    video_stream_receiver.stop();
    is_running.store(false, std::memory_order_relaxed);
    video_shards_manager.wake();
    if (decode_thread.joinable()) decode_thread.join();
    SPDLOG_INFO("视频流管理器已停止");
}

}  // namespace RoboGo::video
