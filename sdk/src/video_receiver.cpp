// video_receiver.cpp：独立视频接收器实现。
//
// 复用主程序的 VideoStreamManager（UDP 分片重组 + codec 探测 + FFmpeg 解码），
// 但通过 pimpl 只暴露 RGBA 帧。SDK 构建关闭日志抓包（RM2027_SDK_BUILD），
// 因此不依赖 ImGui、State 或主程序日志模块。
//
// 线程模型：io_context 在独立 IO 线程运行，收包/重组与解码回调都在该线程；
// 外部线程通过帧缓冲 + 条件变量取副本，不直接触碰解码器状态。
#include "rm2027_sdk/video_receiver.hpp"
// FFmpeg 头文件按 C 接口包含，避免 C++ 名称修饰导致链接不匹配。
extern "C" {
// AVFrame、AVPixelFormat 等解码类型。
#include <libavcodec/avcodec.h>
// 保留 FFmpeg 图像工具依赖；当前转换主要使用 AVFrame 与 swscale。
#include <libavutil/imgutils.h>
// sws_getCachedContext/sws_scale：YUV 到 RGBA 的通用转换与兜底。
#include <libswscale/swscale.h>
}
// NV12/I420 -> RGBA 的 SIMD 加速转换
#include <libyuv.h>

// io_context、UDP endpoint 与地址解析。
#include <boost/asio.hpp>

// std::atomic<bool> running_：跨线程读取运行状态。
#include <atomic>
// wait_for_frame 的毫秒超时类型。
#include <chrono>
// 帧到达通知与超时等待。
#include <condition_variable>
// 定宽整数、像素字节与帧序号类型。
#include <cstdint>
// 检查 width*4 的 int 溢出上界。
#include <limits>
// frame_mutex_/error_mutex_ 与 unique_lock/lock_guard。
#include <mutex>
// 独立 IO 线程及 join。
#include <thread>
// 移动选项、错误文本和 RGBA 缓冲。
#include <utility>

#include "video/video_decoder.hpp"
#include "video/video_stream_manager.hpp"
#include "video/video_types.hpp"
// SDK 公开 C++ 命名空间。
namespace rm2027 {

// 给主程序视频管线命名空间起短别名；本文件不改变其协议与解码行为。
namespace video = RoboGo::video;

/**
 * @brief VideoReceiver 的实现：持有 UDP/解码管理器、IO 线程与"最新一帧"缓冲。
 *
 * 生命周期：由 VideoReceiver 独占；析构先 Stop() 再释放 sws 上下文。
 * 线程安全：stopped_once_、manager_ 与 sws_ 只在 start/stop 和 IO 线程内使用（running_ 为原子量可跨线程读）；
 * 帧数据由 frame_mutex_ 保护，错误文本由 error_mutex_ 保护，两者可跨线程读。
 */
class VideoReceiver::Impl {
// 公共接口。
public:
    // 仅保存参数；真正的 socket/解码器在 Start() 中创建，构造失败不会发生。
    explicit Impl(VideoReceiverOptions options) : options_(std::move(options)) {}

    // 析构先停止 IO 线程，再释放仅由解码线程使用的 sws 上下文。
    ~Impl() {
        // 幂等停止并 join；若调用方未显式 stop，这是防止线程访问已析构成员的关键。
        Stop();
        // 只有实际创建过 swscale 上下文才需要释放。
        if (sws_ != nullptr) {
            // 释放缓存的转换上下文；必须在 IO 线程停止后执行，避免与 sws_scale 并发。
            sws_freeContext(sws_);
            // 置空防止重复释放；对象随即析构，主要用于保持资源状态清晰。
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
        // 已在运行时重复 start 直接成功，不创建第二套 socket/线程。
        if (running_.load(std::memory_order_acquire)) return true;
        // 正常 Stop 后的实例禁止重启，因为 io_context 与已取消接收协程不能安全复用。
        if (stopped_once_) {
            // stop() 后 io_context 中可能仍有已取消的接收协程；重新启动会复用悬空句柄。
            // 明确拒绝重复 start，要求调用方重新创建实例。
            SetError("VideoReceiver 不支持 stop 后再次 start；请重新创建实例");
            // 同步报告启动失败。
            return false;
        }

        // 先给解析输出一个确定初值；ParseCodecMode 成功后才使用。
        video::CodecMode codec_mode = video::CodecMode::Hevc;
        // 把字符串 codec 转为管线枚举，同时校验 hevc/h264/jpeg/auto。
        if (!video::ParseCodecMode(options_.codec, codec_mode)) {
            // 保存非法 codec 的具体输入和可选值。
            SetError("非法 codec: " + options_.codec + "（可选 hevc/h264/jpeg/auto）");
            // 同步报告启动失败。
            return false;
        }

        // 构造主程序解码器配置，只传递 SDK 支持的参数。
        video::VideoDecoderConfig decoder_config;
        // 写入已解析的 codec 模式。
        decoder_config.codec_mode = codec_mode;
        // 传递内嵌 HEVC VPS/SPS/PPS 使用开关。
        decoder_config.use_builtin_hevc_param_sets = options_.use_builtin_hevc_param_sets;
        // 传递外部参数集路径；为空时由底层按开关决定。
        decoder_config.hevc_param_sets_file = options_.hevc_param_sets_file;

        // 管理器在构造时即绑定 UDP endpoint 并建解码器；失败在 catch 中统一转成 last_error。
        try {
            // 选择实际监听地址。
            const std::string bind_address =
                    // 空字符串回退到所有 IPv4 网卡；非空值不做 DNS 主机名解析，只接受 IP 地址。
                    options_.bind_address.empty() ? "0.0.0.0" : options_.bind_address;
            // 把地址文本解析为 boost IP 地址；非法地址会抛异常并进入下方 catch。
            const auto address = boost::asio::ip::make_address(bind_address);
            // 组合监听 IP 与 UDP 端口，端口类型由选项保证为 uint16_t。
            const boost::asio::ip::udp::endpoint endpoint(address, options_.port);
            // 创建 UDP 分片重组、codec 探测和解码管理器。
            manager_ = std::make_unique<video::VideoStreamManager>(
                    // 绑定本实例 io_context 与监听 endpoint。
                    io_, endpoint,
                    // 注册解码帧回调；lambda 捕获 this，生命周期由 Stop/join 保证。
                    [this](const AVFrame *frame, video::VideoStreamManager::TimePoint at) {
                        // 把 AVFrame 交给 RGBA 转换与最新帧发布逻辑。
                        OnFrame(frame, at);
                    // 结束回调 lambda 与参数列表中的回调项。
                    },
                    // 传入解码器配置并完成管理器构造。
                    decoder_config);
        // 捕获地址解析、绑定、bad_alloc 或管理器构造抛出的标准异常。
        } catch (const std::exception &error) {
            // 保存具体失败原因；不在此向调用方抛出。
            SetError(std::string("创建视频接收器失败: ") + error.what());
            // 释放构造失败后可能部分初始化的管理器及 socket/解码器。
            manager_.reset();
            // 同步报告启动失败。
            return false;
        }

        // 解码器不可用时没有任何恢复路径（auto 模式也会在这里暴露），直接失败而不是起线程空转。
        if (!manager_->decoder_available()) {
            // 优先保留底层解码器错误。
            SetError(manager_->decoder_error().empty() ? "视频解码器不可用"
                                                       // 底层错误为空时使用通用“解码器不可用”。
                                                       : manager_->decoder_error());
            // 解码器不可用：释放已绑定的管理器，避免启动失败后仍占用 UDP 端口。
            manager_.reset();
            // 同步报告启动失败。
            return false;
        }

        // io_context 在 Stop() 中已被 stop()，再次 run 前必须 restart，否则新线程会立刻返回。
        io_.restart();
        // 在线程启动前置运行标志，供 IsRunning 与 Stop 使用。
        running_.store(true, std::memory_order_release);
        // 创建后台 IO 线程；管理器与协程通过 io_ 驱动。
        io_thread_ = std::thread([this]() {
            // 线程入口异常边界，防止异常逃出线程导致进程终止。
            try {
                // 运行 UDP 接收、重组、解码及回调，直到 io_.stop 或无工作。
                io_.run();
            // 捕获 IO 线程所有未处理异常。
            } catch (...) {
                // IO 线程不得因异常终止进程；错误由 last_error 反映。
            }
        // std::thread 构造结束，线程开始执行 lambda。
        });
        // 立即返回成功，不等待新帧。
        return true;
    }

    /**
     * @brief 停止接收并回收 IO 线程；可重复调用。
     * @note 首次成功停止会置 stopped_once_，从而拒绝再次 Start()：io_context 中可能残留
     *       已取消的协程，复用会持有悬空句柄。
     * @note 唤醒所有等待者，避免 stop 之后 wait_for_frame 一直阻塞到超时。
     */
    void Stop() {
        // 原子清除运行标志；若原来就是 false，进入重复停止/启动失败清理分支。
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            // 未在运行：可能是重复 stop，也可能是 Start() 中途失败后遗留的 manager_。
            if (manager_ != nullptr) {
                // 通知管理器取消接收并停止内部异步操作。
                manager_->stop();
                // join 完成后释放管理器，避免解码回调仍在使用其时销毁。
                manager_.reset();
            }
            // 不发布不完整或未初始化的 rgba。
            return;
        }
        // 先停止管理器的接收/解码活动，再停止 io_context。
        if (manager_ != nullptr) manager_->stop();
        // 唤醒挂起的 async_recv/async_wait，使 io_.run 尽快返回。
        io_.stop();
        // 非 IO 线程调用时等待线程退出，确保返回后不再有回调访问 this；在 IO 线程自身调用会自 join，需调用方避免。
        if (io_thread_.joinable()) io_thread_.join();
        // join 完成后释放管理器，避免解码回调仍在使用其时销毁。
        manager_.reset();
        // 标记正常停止过，后续 Start 明确拒绝，要求重建实例。
        stopped_once_ = true;
        // 锁外广播帧到达，唤醒所有等待者竞争 frame_mutex_。
        frame_cv_.notify_all();
    }

    // 是否处于接收状态；只反映 Start/Stop 的意图，不代表已有可用帧。
    [[nodiscard]] bool IsRunning() const {
        // 读取启动/停止状态，不表示 socket 已收到数据或已有帧。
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
        // 等待期间持有帧互斥锁；condition_variable.wait_for 会原子释放并在唤醒后重新获取。
        std::unique_lock<std::mutex> lock(frame_mutex_);
        // 在指定毫秒内等待。
        const bool ready = frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                              // 谓词处理虚假唤醒：只有成功发布过帧才算 ready。
                                              [this]() { return has_frame_; });
        // 超时且仍无帧时返回 false；注意停止本身不会让该谓词变 true。
        if (!ready) return false;
        // 复制完整最新帧给调用方。
        frame = latest_;
        // 立即返回成功，不等待新帧。
        return true;
    }

    // 立即返回最新帧副本；尚无帧返回 false（不阻塞）。
    bool LatestFrame(VideoFrame &frame) const {
        // 锁定最新帧、序号和 has_frame_ 的统一更新。
        std::lock_guard<std::mutex> lock(frame_mutex_);
        // 从未成功发布帧时不读取默认空帧。
        if (!has_frame_) return false;
        // 复制完整最新帧给调用方。
        frame = latest_;
        // 立即返回成功，不等待新帧。
        return true;
    }

    // 已发布帧数（等于最新帧的 sequence）；加锁读取以避免撕裂。
    [[nodiscard]] std::uint64_t FrameCount() const {
        // 锁定最新帧、序号和 has_frame_ 的统一更新。
        std::lock_guard<std::mutex> lock(frame_mutex_);
        // 返回已发布帧序号；首帧为 1，等于最新帧 sequence。
        return sequence_;
    }

    // 最近一次错误副本。
    [[nodiscard]] std::string LastError() const {
        // 锁定错误文本写入。
        std::lock_guard<std::mutex> lock(error_mutex_);
        // 返回错误字符串副本，调用方不持有内部引用。
        return last_error_;
    }

// 内部实现。
private:
    /**
     * @brief 解码回调：把解码器输出的 YUV 帧转成 RGBA 并发布为"最新一帧"。
     * @param frame 解码后的 AVFrame，仅在回调期间有效（下方会拷贝像素）。
     * @param 第二个参数是管理器给的时间戳，本模块不使用（保留签名以匹配回调类型）。
     * @note 在 IO/解码线程执行；不阻塞、不做重试，失败只写 last_error 并丢弃该帧。
     * @note 转换优先 libyuv（SIMD），不满足条件时退回 swscale。
     */
    void OnFrame(const AVFrame *frame, video::VideoStreamManager::TimePoint) {
        // 空帧或非正尺寸无法转换；直接丢弃且不更新“最新帧”。
        if (frame == nullptr || frame->width <= 0 || frame->height <= 0) return;
        // 缓存正宽度，后续计算与输出使用同一值。
        const int width = frame->width;
        // 缓存正高度。
        const int height = frame->height;
        // width*4 会作为行跨距传给 libyuv/sws（int 参数），先卡上界避免乘法溢出。
        if (width > std::numeric_limits<int>::max() / 4) {
            // 记录宽度保护错误。
            SetError("视频宽度超出可转换范围");
            // 不发布不完整或未初始化的 rgba。
            return;
        }
        // 使用 size_t 计算 RGBA 字节数，降低 32 位 int 乘法溢出风险。
        const std::size_t pixel_bytes =
                // width*height*4；height 为正 int，在 64 位 size_t 下通常不会溢出，巨大分配由 vector 抛 bad_alloc。
                static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;

        // 每帧分配独立缓冲：消费者会在锁内拷贝 latest_，复用同一块内存会与拷贝竞争。
        std::vector<std::uint8_t> rgba(pixel_bytes);

        // 优先 libyuv SIMD 转换；ABGR 在小端平台的内存字节序就是 RGBA。
        bool converted = false;
        // libyuv 要求宽高为偶数且 stride 为正（上下翻转的帧 stride 为负），否则走 swscale 兜底。
        const bool even_dimensions = (width % 2 == 0) && (height % 2 == 0);
        // 检查 YUV 各平面行跨距是否为正。
        const bool positive_strides =
                // Y 与 UV 平面必须有正 stride。
                frame->linesize[0] > 0 && frame->linesize[1] > 0 &&
                // I420 还需检查第三个 V 平面；NV12 只有两个平面，不检查 linesize[2]。
                (frame->format != AV_PIX_FMT_YUV420P || frame->linesize[2] > 0);
        // 仅在尺寸和 stride 满足快速路径条件时尝试 libyuv。
        if (even_dimensions && positive_strides) {
            // NV12：Y 平面与交错 UV 平面。
            if (frame->format == AV_PIX_FMT_NV12) {
                // 传入 Y 数据与 stride。
                converted = libyuv::NV12ToABGR(frame->data[0], frame->linesize[0],
                                               // 传入 U 平面。
                                               frame->data[1], frame->linesize[1],
                                               // 写入连续 RGBA 输出并检查 libyuv 返回码。
                                               rgba.data(), width * 4, width, height) == 0;
            // I420/YUV420P：Y、U、V 三个独立平面。
            } else if (frame->format == AV_PIX_FMT_YUV420P) {
                // 传入 Y 平面。
                converted = libyuv::I420ToABGR(frame->data[0], frame->linesize[0],
                                               // 传入 U 平面。
                                               frame->data[1], frame->linesize[1],
                                               // 传入 V 平面。
                                               frame->data[2], frame->linesize[2],
                                               // 写入连续 RGBA 输出并检查 libyuv 返回码。
                                               rgba.data(), width * 4, width, height) == 0;
            }
        }

        // 兜底：非 NV12/YUV420P、奇数尺寸或 libyuv 失败时仍走 swscale。
        if (!converted) {
            // 复用或创建与源格式/尺寸匹配的转换上下文。
            SwsContext *sws = sws_getCachedContext(
                    // 源宽高/格式与目标宽高相同，仅转换像素格式。
                    sws_, width, height, static_cast<AVPixelFormat>(frame->format), width, height,
                    // 目标为 RGBA，使用双线性缩放算法；尺寸相同，不做几何缩放。
                    AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            // 上下文创建失败（如不支持的像素格式或内存不足）。
            if (sws == nullptr) {
                // 记录转换资源错误。
                SetError("YUV->RGBA 转换上下文创建失败");
                // 不发布不完整或未初始化的 rgba。
                return;
            }
            // 保存缓存上下文供后续帧复用；只在解码线程访问。
            sws_ = sws;

            // swscale 目标平面数组；RGBA 是打包格式，仅使用第 0 个平面。
            std::uint8_t *destination[4] = {rgba.data(), nullptr, nullptr, nullptr};
            // 目标行跨距为 width*4，无额外行 padding。
            int destination_linesize[4] = {width * 4, 0, 0, 0};
            // 转换整张源图像；从第 0 行开始，共 height 行。
            const int scaled = sws_scale(sws, frame->data, frame->linesize, 0, height, destination,
                                         // 传入目标平面与 stride，返回输出高度/行数。
                                         destination_linesize);
            // 没有输出行表示转换失败。
            if (scaled <= 0) {
                // 记录 swscale 失败。
                SetError("YUV->RGBA 转换失败");
                // 不发布不完整或未初始化的 rgba。
                return;
            }
        }

        // 用独立作用域限定帧锁，确保 notify_all 前解锁。
        {
            // 锁内一次性更新尺寸/序号/像素，保证消费者读到的三者属于同一帧。
            std::lock_guard<std::mutex> lock(frame_mutex_);
            // 发布与像素一致的宽度。
            latest_.width = width;
            // 发布与像素一致的高度。
            latest_.height = height;
            // 先递增序号再写入；首帧序号为 1。
            latest_.sequence = ++sequence_;
            // 移动独立像素缓冲，避免再次复制整帧。
            latest_.rgba = std::move(rgba);
            // 标记已有可消费帧；一旦置位不会因后续丢帧而清除。
            has_frame_ = true;
        }
        // 通知放在锁外，避免被唤醒的线程立刻又阻塞在同一把锁上。
        frame_cv_.notify_all();
    }

    // 覆盖式记录错误文本，供任意线程通过 last_error() 读取。
    void SetError(std::string text) {
        // 锁定错误文本写入。
        std::lock_guard<std::mutex> lock(error_mutex_);
        // 移动保存最新错误，旧错误被覆盖。
        last_error_ = std::move(text);
    }

    // 以下成员在 start/stop 所在线程与 IO 线程之间使用：
    // manager_ 只在 Stop() 里 reset，且在此之前已 join IO 线程，避免释放仍在使用的解码器。
    VideoReceiverOptions options_;
    // 驱动 UDP 与管理器异步操作；Stop 时 stop，重启策略受 stopped_once_ 限制。
    boost::asio::io_context io_;
    // 主程序视频管线实例；在 join IO 线程后才 reset。
    std::unique_ptr<video::VideoStreamManager> manager_;
    // 执行 io_.run 的后台线程。
    std::thread io_thread_;

    // 帧缓冲：写入发生在解码线程，读取来自任意线程，统一由 frame_mutex_ 保护。
    mutable std::mutex frame_mutex_;
    // 帧到达通知，配合 wait_for 超时使用。
    mutable std::condition_variable frame_cv_;
    // 最近一次成功转换的完整帧；其 rgba 由 frame_mutex_ 保护。
    VideoFrame latest_;
    // 是否至少成功发布过一帧，仅在 frame_mutex_ 下读写。
    bool has_frame_ = false;
    // 累计发布序号，仅在 frame_mutex_ 下读写。
    std::uint64_t sequence_ = 0;

    // 错误文本与运行标志：running_ 决定 Start/Stop 的幂等性，stopped_once_ 禁止 stop 后重启。
    mutable std::mutex error_mutex_;
    // 最近错误文本，由 error_mutex_ 保护。
    std::string last_error_;
    // Start/Stop 的运行状态与幂等交换标志。
    std::atomic<bool> running_{false};
    // 是否正常停止过；仅 start/stop 调用线程访问，禁止 stop 后重启。
    bool stopped_once_ = false;
    // 仅在解码线程访问
    SwsContext *sws_ = nullptr;
};

// 构造只保存参数：socket 与解码器要到 start() 才创建，因此构造阶段不会失败。
VideoReceiver::VideoReceiver(VideoReceiverOptions options)
    // 创建 pimpl 并移动选项；impl_ 独占内部资源。
    : impl_(std::make_unique<Impl>(std::move(options))) {}

// 析构交给 Impl：先 Stop() 回收线程，再释放 pimpl。
VideoReceiver::~VideoReceiver() = default;

// 以下成员函数都是对 Impl 的一行转发，同步与错误处理都在 Impl 内完成。
bool VideoReceiver::start() { return impl_->Start(); }

// 转发停止请求。
void VideoReceiver::stop() { impl_->Stop(); }

// 转发运行状态查询。
bool VideoReceiver::is_running() const { return impl_->IsRunning(); }

// 等待首帧；返回的是最新帧副本，不等同于"下一帧"。
bool VideoReceiver::wait_for_frame(VideoFrame &frame, const std::uint32_t timeout_ms) const {
    // 转发等待并复制最新帧；返回后 frame 由调用方独占。
    return impl_->WaitForFrame(frame, timeout_ms);
}

// 转发非阻塞最新帧复制。
bool VideoReceiver::latest_frame(VideoFrame &frame) const { return impl_->LatestFrame(frame); }

// 转发帧序号/计数查询。
std::uint64_t VideoReceiver::frame_count() const { return impl_->FrameCount(); }

// 转发错误文本副本。
std::string VideoReceiver::last_error() const { return impl_->LastError(); }

// 结束 SDK 命名空间。
}  // namespace rm2027
