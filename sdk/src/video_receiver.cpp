// video_receiver.cpp：独立视频接收器实现。
//
// 复用主程序的 VideoStreamManager（UDP 分片重组 + codec 探测 + FFmpeg 解码），
// 但通过 pimpl 只暴露 RGBA 帧。SDK 构建关闭日志抓包（RM2027_SDK_BUILD），
// 因此不依赖 ImGui、State 或主程序日志模块。
//
// 线程模型：io_context 在独立 IO 线程运行，收包/重组与解码回调都在该线程；
// 外部线程通过帧缓冲 + 条件变量取副本，不直接触碰解码器状态。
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

/**
 * @brief VideoReceiver 的实现：持有 UDP/解码管理器、IO 线程与"最新一帧"缓冲。
 *
 * 生命周期：由 VideoReceiver 独占；析构先 Stop() 再释放 sws 上下文。
 * 线程安全：stopped_once_、manager_ 与 sws_ 只在 start/stop 和 IO 线程内使用（running_ 为原子量可跨线程读）；
 * 帧数据由 frame_mutex_ 保护，错误文本由 error_mutex_ 保护，两者可跨线程读。
 */
class VideoReceiver::Impl {
public:
    // 仅保存参数；真正的 socket/解码器在 Start() 中创建，构造失败不会发生。
    explicit Impl(VideoReceiverOptions options) : options_(std::move(options)) {}

    ~Impl() {
        Stop();
        if (sws_ != nullptr) {
            sws_freeContext(sws_);
            sws_ = nullptr;
        }
    }

    /**
     * @brief 创建管理器并启动 IO 线程。
     * @return 成功（含已在运行）返回 true；codec 非法、绑定/建解码器失败或 stop 后重启返回 false，
     *         原因写入 last_error。
     * @note 非阻塞：只创建线程，不等待首帧；首帧是否到达由 wait_for_frame 判断。
     */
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

        // 管理器在构造时即绑定 UDP endpoint 并建解码器；失败在 catch 中统一转成 last_error。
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

        // 解码器不可用时没有任何恢复路径（auto 模式也会在这里暴露），直接失败而不是起线程空转。
        if (!manager_->decoder_available()) {
            SetError(manager_->decoder_error().empty() ? "视频解码器不可用"
                                                       : manager_->decoder_error());
            manager_.reset();
            return false;
        }

        // io_context 在 Stop() 中已被 stop()，再次 run 前必须 restart，否则新线程会立刻返回。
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

    /**
     * @brief 停止接收并回收 IO 线程；可重复调用。
     * @note 首次成功停止会置 stopped_once_，从而拒绝再次 Start()：io_context 中可能残留
     *       已取消的协程，复用会持有悬空句柄。
     * @note 唤醒所有等待者，避免 stop 之后 wait_for_frame 一直阻塞到超时。
     */
    void Stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            // 未在运行：可能是重复 stop，也可能是 Start() 中途失败后遗留的 manager_。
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

    // 是否处于接收状态；只反映 Start/Stop 的意图，不代表已有可用帧。
    [[nodiscard]] bool IsRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    /**
     * @brief 等待"已有可用帧"并复制最新一帧。
     * @param frame 输出帧（含像素副本）。
     * @param timeout_ms 最长等待毫秒数；已存在帧时不等待。
     * @return 超时且从未收到帧返回 false。
     * @note has_frame_ 一旦置位就不再清除，因此首帧之后本函数基本不再阻塞。
     */
    bool WaitForFrame(VideoFrame &frame, const std::uint32_t timeout_ms) const {
        std::unique_lock<std::mutex> lock(frame_mutex_);
        const bool ready = frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                              [this]() { return has_frame_; });
        if (!ready) return false;
        frame = latest_;
        return true;
    }

    // 立即返回最新帧副本；尚无帧返回 false（不阻塞）。
    bool LatestFrame(VideoFrame &frame) const {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (!has_frame_) return false;
        frame = latest_;
        return true;
    }

    // 已发布帧数（等于最新帧的 sequence）；加锁读取以避免撕裂。
    [[nodiscard]] std::uint64_t FrameCount() const {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        return sequence_;
    }

    // 最近一次错误副本。
    [[nodiscard]] std::string LastError() const {
        std::lock_guard<std::mutex> lock(error_mutex_);
        return last_error_;
    }

private:
    /**
     * @brief 解码回调：把解码器输出的 YUV 帧转成 RGBA 并发布为"最新一帧"。
     * @param frame 解码后的 AVFrame，仅在回调期间有效（下方会拷贝像素）。
     * @param 第二个参数是管理器给的时间戳，本模块不使用（保留签名以匹配回调类型）。
     * @note 在 IO/解码线程执行；不阻塞、不做重试，失败只写 last_error 并丢弃该帧。
     * @note 转换优先 libyuv（SIMD），不满足条件时退回 swscale。
     */
    void OnFrame(const AVFrame *frame, video::VideoStreamManager::TimePoint) {
        if (frame == nullptr || frame->width <= 0 || frame->height <= 0) return;
        const int width = frame->width;
        const int height = frame->height;
        // width*4 会作为行跨距传给 libyuv/sws（int 参数），先卡上界避免乘法溢出。
        if (width > std::numeric_limits<int>::max() / 4) {
            SetError("视频宽度超出可转换范围");
            return;
        }
        const std::size_t pixel_bytes =
                static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;

        // 每帧分配独立缓冲：消费者会在锁内拷贝 latest_，复用同一块内存会与拷贝竞争。
        std::vector<std::uint8_t> rgba(pixel_bytes);

        // 优先 libyuv SIMD 转换；ABGR 在小端平台的内存字节序就是 RGBA。
        bool converted = false;
        // libyuv 要求宽高为偶数且 stride 为正（上下翻转的帧 stride 为负），否则走 swscale 兜底。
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
            // 锁内一次性更新尺寸/序号/像素，保证消费者读到的三者属于同一帧。
            std::lock_guard<std::mutex> lock(frame_mutex_);
            latest_.width = width;
            latest_.height = height;
            latest_.sequence = ++sequence_;
            latest_.rgba = std::move(rgba);
            has_frame_ = true;
        }
        // 通知放在锁外，避免被唤醒的线程立刻又阻塞在同一把锁上。
        frame_cv_.notify_all();
    }

    // 覆盖式记录错误文本，供任意线程通过 last_error() 读取。
    void SetError(std::string text) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = std::move(text);
    }

    // 以下成员在 start/stop 所在线程与 IO 线程之间使用：
    // manager_ 只在 Stop() 里 reset，且在此之前已 join IO 线程，避免释放仍在使用的解码器。
    VideoReceiverOptions options_;
    boost::asio::io_context io_;
    std::unique_ptr<video::VideoStreamManager> manager_;
    std::thread io_thread_;

    // 帧缓冲：写入发生在解码线程，读取来自任意线程，统一由 frame_mutex_ 保护。
    mutable std::mutex frame_mutex_;
    mutable std::condition_variable frame_cv_;
    VideoFrame latest_;
    bool has_frame_ = false;
    std::uint64_t sequence_ = 0;

    // 错误文本与运行标志：running_ 决定 Start/Stop 的幂等性，stopped_once_ 禁止 stop 后重启。
    mutable std::mutex error_mutex_;
    std::string last_error_;
    std::atomic<bool> running_{false};
    bool stopped_once_ = false;
    // 仅在解码线程访问
    SwsContext *sws_ = nullptr;
};

// 构造只保存参数：socket 与解码器要到 start() 才创建，因此构造阶段不会失败。
VideoReceiver::VideoReceiver(VideoReceiverOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

// 析构交给 Impl：先 Stop() 回收线程，再释放 pimpl。
VideoReceiver::~VideoReceiver() = default;

// 以下成员函数都是对 Impl 的一行转发，同步与错误处理都在 Impl 内完成。
bool VideoReceiver::start() { return impl_->Start(); }

void VideoReceiver::stop() { impl_->Stop(); }

bool VideoReceiver::is_running() const { return impl_->IsRunning(); }

// 等待首帧；返回的是最新帧副本，不等同于"下一帧"。
bool VideoReceiver::wait_for_frame(VideoFrame &frame, const std::uint32_t timeout_ms) const {
    return impl_->WaitForFrame(frame, timeout_ms);
}

bool VideoReceiver::latest_frame(VideoFrame &frame) const { return impl_->LatestFrame(frame); }

std::uint64_t VideoReceiver::frame_count() const { return impl_->FrameCount(); }

std::string VideoReceiver::last_error() const { return impl_->LastError(); }

}  // namespace rm2027
