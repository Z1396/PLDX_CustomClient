// video_receiver.cpp：独立视频接收器实现。
//
// 复用主程序的 VideoStreamManager（UDP 分片重组 + codec 探测 + FFmpeg 解码），
// 但通过 pimpl 只暴露 RGBA 帧。SDK 构建关闭日志抓包（RM2027_SDK_BUILD），
// 因此不依赖 ImGui、State 或主程序日志模块。
#include "rm2027_sdk/video_receiver.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
// NV12/I420 -> RGBA 的 SIMD 加速转换
#include <libyuv.h>

#include <boost/asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

#include "video/video_decoder.hpp"
#include "video/video_stream_manager.hpp"
#include "video/video_types.hpp"
namespace rm2027 {

namespace video = RoboGo::video;

class VideoReceiver::Impl {
public:
    explicit Impl(VideoReceiverOptions options) : options_(std::move(options)) {}

    ~Impl() {
        Stop();
        if (sws_ != nullptr) {
            sws_freeContext(sws_);
            sws_ = nullptr;
        }
    }

    bool Start() {
        if (running_.load(std::memory_order_acquire)) return true;
        if (stopped_once_) {
            // stop() 后 io_context 中可能仍有已取消的接收协程；重新启动会复用悬空句柄。
            // 明确拒绝重复 start，要求调用方重新创建实例。
            SetError("VideoReceiver 不支持 stop 后再次 start；请重新创建实例");
            return false;
        }

        video::CodecMode codec_mode = video::CodecMode::Hevc;
        if (!video::ParseCodecMode(options_.codec, codec_mode)) {
            SetError("非法 codec: " + options_.codec + "（可选 hevc/h264/jpeg/auto）");
            return false;
        }

        video::VideoDecoderConfig decoder_config;
        decoder_config.codec_mode = codec_mode;
        decoder_config.use_builtin_hevc_param_sets = options_.use_builtin_hevc_param_sets;
        decoder_config.hevc_param_sets_file = options_.hevc_param_sets_file;

        try {
            const std::string bind_address =
                    options_.bind_address.empty() ? "0.0.0.0" : options_.bind_address;
            const auto address = boost::asio::ip::make_address(bind_address);
            const boost::asio::ip::udp::endpoint endpoint(address, options_.port);
            manager_ = std::make_unique<video::VideoStreamManager>(
                    io_, endpoint,
                    [this](const AVFrame *frame, video::VideoStreamManager::TimePoint at) {
                        OnFrame(frame, at);
                    },
                    decoder_config);
        } catch (const std::exception &error) {
            SetError(std::string("创建视频接收器失败: ") + error.what());
            manager_.reset();
            return false;
        }

        if (!manager_->decoder_available()) {
            SetError(manager_->decoder_error().empty() ? "视频解码器不可用"
                                                       : manager_->decoder_error());
            manager_.reset();
            return false;
        }

        io_.restart();
        running_.store(true, std::memory_order_release);
        io_thread_ = std::thread([this]() {
            try {
                io_.run();
            } catch (...) {
                // IO 线程不得因异常终止进程；错误由 last_error 反映。
            }
        });
        return true;
    }

    void Stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            if (manager_ != nullptr) {
                manager_->stop();
                manager_.reset();
            }
            return;
        }
        if (manager_ != nullptr) manager_->stop();
        io_.stop();
        if (io_thread_.joinable()) io_thread_.join();
        manager_.reset();
        stopped_once_ = true;
        frame_cv_.notify_all();
    }

    [[nodiscard]] bool IsRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    bool WaitForFrame(VideoFrame &frame, const std::uint32_t timeout_ms) const {
        std::unique_lock<std::mutex> lock(frame_mutex_);
        const bool ready = frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                              [this]() { return has_frame_; });
        if (!ready) return false;
        frame = latest_;
        return true;
    }

    bool LatestFrame(VideoFrame &frame) const {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (!has_frame_) return false;
        frame = latest_;
        return true;
    }

    [[nodiscard]] std::uint64_t FrameCount() const {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        return sequence_;
    }

    [[nodiscard]] std::string LastError() const {
        std::lock_guard<std::mutex> lock(error_mutex_);
        return last_error_;
    }

private:
    void OnFrame(const AVFrame *frame, video::VideoStreamManager::TimePoint) {
        if (frame == nullptr || frame->width <= 0 || frame->height <= 0) return;
        const int width = frame->width;
        const int height = frame->height;
        if (width > std::numeric_limits<int>::max() / 4) {
            SetError("视频宽度超出可转换范围");
            return;
        }
        const std::size_t pixel_bytes =
                static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;

        std::vector<std::uint8_t> rgba(pixel_bytes);

        // 优先 libyuv SIMD 转换；ABGR 在小端平台的内存字节序就是 RGBA。
        bool converted = false;
        const bool even_dimensions = (width % 2 == 0) && (height % 2 == 0);
        const bool positive_strides =
                frame->linesize[0] > 0 && frame->linesize[1] > 0 &&
                (frame->format != AV_PIX_FMT_YUV420P || frame->linesize[2] > 0);
        if (even_dimensions && positive_strides) {
            if (frame->format == AV_PIX_FMT_NV12) {
                converted = libyuv::NV12ToABGR(frame->data[0], frame->linesize[0],
                                               frame->data[1], frame->linesize[1],
                                               rgba.data(), width * 4, width, height) == 0;
            } else if (frame->format == AV_PIX_FMT_YUV420P) {
                converted = libyuv::I420ToABGR(frame->data[0], frame->linesize[0],
                                               frame->data[1], frame->linesize[1],
                                               frame->data[2], frame->linesize[2],
                                               rgba.data(), width * 4, width, height) == 0;
            }
        }

        // 兜底：非 NV12/YUV420P、奇数尺寸或 libyuv 失败时仍走 swscale。
        if (!converted) {
            SwsContext *sws = sws_getCachedContext(
                    sws_, width, height, static_cast<AVPixelFormat>(frame->format), width, height,
                    AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (sws == nullptr) {
                SetError("YUV->RGBA 转换上下文创建失败");
                return;
            }
            sws_ = sws;

            std::uint8_t *destination[4] = {rgba.data(), nullptr, nullptr, nullptr};
            int destination_linesize[4] = {width * 4, 0, 0, 0};
            const int scaled = sws_scale(sws, frame->data, frame->linesize, 0, height, destination,
                                         destination_linesize);
            if (scaled <= 0) {
                SetError("YUV->RGBA 转换失败");
                return;
            }
        }

        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            latest_.width = width;
            latest_.height = height;
            latest_.sequence = ++sequence_;
            latest_.rgba = std::move(rgba);
            has_frame_ = true;
        }
        frame_cv_.notify_all();
    }

    void SetError(std::string text) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = std::move(text);
    }

    VideoReceiverOptions options_;
    boost::asio::io_context io_;
    std::unique_ptr<video::VideoStreamManager> manager_;
    std::thread io_thread_;
    mutable std::mutex frame_mutex_;
    mutable std::condition_variable frame_cv_;
    VideoFrame latest_;
    bool has_frame_ = false;
    std::uint64_t sequence_ = 0;
    mutable std::mutex error_mutex_;
    std::string last_error_;
    std::atomic<bool> running_{false};
    bool stopped_once_ = false;
    // 仅在解码线程访问
    SwsContext *sws_ = nullptr;
};

VideoReceiver::VideoReceiver(VideoReceiverOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VideoReceiver::~VideoReceiver() = default;

bool VideoReceiver::start() { return impl_->Start(); }

void VideoReceiver::stop() { impl_->Stop(); }

bool VideoReceiver::is_running() const { return impl_->IsRunning(); }

bool VideoReceiver::wait_for_frame(VideoFrame &frame, const std::uint32_t timeout_ms) const {
    return impl_->WaitForFrame(frame, timeout_ms);
}

bool VideoReceiver::latest_frame(VideoFrame &frame) const { return impl_->LatestFrame(frame); }

std::uint64_t VideoReceiver::frame_count() const { return impl_->FrameCount(); }

std::string VideoReceiver::last_error() const { return impl_->LastError(); }

}  // namespace rm2027
