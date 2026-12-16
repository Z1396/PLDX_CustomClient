// video_frame_converter.cpp：YUV->RGBA 转换与像素缓冲池的实现。
// 职责：把解码线程给出的 NV12/YUV420P AVFrame 转成可上传的 RGBA VideoFrame，
//   并复用大块 vector 像素缓冲，避免每帧分配及整帧清零。
// 线程模型：convert、sws_context_ 与 libyuv_logged_ 只由视频解码线程访问；
//   AcquireFrame 可由解码/自测生产线程调用，ReleaseFrame 可由解码线程的队列清理路径或主线程调用。
//   frame_pool_ 由 frame_pool_mutex_ 保护，frames_in_use_ 为原子计数。
// 关键不变量：成功 Convert 后帧缓冲处于“已借出”状态，所有权沿调用方/队列/主线程转移，
//   最终应 ReleaseFrame 或经 VideoFrameQueue 回收一次。sws_context_ 仅在兜底转换中惰性创建。
//   注意：AcquireFrame 之后的 sws 失败与转换行数不足提前返回不会调用 ReleaseFrame，
//   局部帧由 C++ 析构释放，但 frames_in_use_ 不会因这两条路径减一。

// 对应的公共接口、错误枚举和回收器声明。
// 上下游：上游为 VideoStreamManager/自测线程的 AVFrame 或尺寸请求，下游为 VideoFrameQueue、平台纹理上传和帧池回收。

#include "app/video_frame_converter.hpp"

// FFmpeg C 头按 C 链接约定引入。
extern "C" {
// AVFrame：解码器输出的 YUV 平面数据及尺寸、格式、stride。
#include <libavcodec/avcodec.h>
// 图像工具声明；本文件使用 AVPixelFormat 相关定义。
#include <libavutil/imgutils.h>
// SwsContext 与 sws_scale/sws_getCachedContext：libyuv 不可用时的转换兜底。
#include <libswscale/swscale.h>
}
// libyuv：NV12/I420 到 ABGR 的 SIMD 转换路径。
#include <libyuv.h>

// perf::ScopedTimer：统计转换耗时并在作用域退出时上报。
#include "app/perf_stats.hpp"
// SPDLOG：记录首次启用 libyuv 等运行信息。
#include "logging/logging.hpp"

namespace RoboGo::app {

/**
 * @brief 将转换错误码翻译为只读英文文本。
 * @param error 待翻译的错误枚举。
 * @return 对应静态字符串；未覆盖的枚举值返回 "unknown"。
 * @note 不访问转换器状态，也不分配内存；所有 switch 分支都立即返回。
 */
[[nodiscard]] const char *ToString(const VideoConvertError error) noexcept {
    // 按错误值选择固定文案。
    switch (error) {
        // 上游传入空 AVFrame。
        case VideoConvertError::NullFrame:              return "null frame";
        // 像素格式不是本实现支持的两种 4:2:0 布局。
        case VideoConvertError::UnsupportedPixelFormat: return "unsupported pixel format";
        // swscale 上下文创建/缓存获取失败。
        case VideoConvertError::SwsContextFailed:       return "sws context creation failed";
        // swscale 输出行数不足。
        case VideoConvertError::IncompleteConversion:   return "incomplete conversion";
    }
    // 防御未列入 switch 的枚举值；正常四种错误已在上方返回。
    return "unknown";
}

// AvFrameRgbaConverter —— 将 FFmpeg 解码得到的 AVFrame(YUV) 转换为 RGBA 像素缓冲，
// 并复用像素缓冲池；画面 180° 翻转由绘制时的 UV 完成，不在这里碰像素。
// 只在 IO 线程的帧回调里使用，故内部不加锁(池访问除外)
/**
 * @brief VideoFrameConverter 的内部实现。
 * @note 类型名沿现有代码保留为 VideoFrameConverter::Impl；转换状态仅解码线程使用，
 *       只有空闲缓冲池需要跨线程加锁。对象析构前必须确保转换和回收调用均已停止。
 */
struct VideoFrameConverter::Impl {
// 对外只暴露"转换"与帧池
public:
    /**
     * @brief 默认构造实现。
     * @note sws_context_ 初始为空，帧池为空，借出计数为 0；首次需要 swscale 时才创建上下文。
     */
    // 无内部线程配置，默认构造即可
    Impl() = default;

    /**
     * @brief 析构时释放 sws 上下文，防止内存泄漏。
     * @note frame_pool_ 中的 vector 由成员析构自动释放；此时不应再有线程借用或归还帧。
     */
    // 与 sws_getCachedContext 配对释放
    ~Impl() {
        // SwsContext sws_context_：FFmpeg libswscale 库的核心上下文结构体，
        // 本质上是不透明句柄，封装了图像缩放、像素格式转换与色彩空间转换所需的全部参数和状态。
        // 仅当上下文已创建时才释放
        if (sws_context_ != nullptr) {
            // sws_freeContext：释放 SwsContext 所占资源，与 sws_getContext 配对。
            // 释放内部查找表与滤镜参数，不做帧数据拷贝
            sws_freeContext(sws_context_);
            // 置空，避免悬空指针
            sws_context_ = nullptr;
        }
    }

    /**
     * @brief 从池中取一个可写的帧缓冲，尺寸不符时重新分配，同尺寸直接复用且不清零。
     * @param width 目标图像宽度，单位像素。
     * @param height 目标图像高度，单位像素。
     * @return 带 width/height 和 RGBA buffer 的帧，所有权交给调用方。
     * @note needed 按 width*height*4 计算；只有现有 vector 大小恰好等于 needed 才直接复用，
     *       否则调用 resize。借出计数在进入函数时加一，复用缓冲的移动在池锁内完成。
     *       不清零是因为随后的整帧转换会覆盖有效像素；若 resize 抛异常，函数不会返回帧，
     *       已增加的借出计数也没有回退。实现未校验宽高非负或尺寸乘法溢出，
     *       调用方须提供合法且可分配的尺寸。
     */
    [[nodiscard]] VideoFrame AcquireFrame(const int width, const int height) {
        // 借出计数：在管道里流通的缓冲；先计数，再尝试取池内存。
        frames_in_use_.fetch_add(1, std::memory_order_relaxed);
        // 本次从池中取出的 vector；空 vector 表示池未提供可复用缓冲。
        std::vector<uint8_t> buffer;
        {
            // 解码线程取、渲染线程还，需要互斥；作用域结束即释放池锁。
            std::lock_guard<std::mutex> lock(frame_pool_mutex_);
            // 池里有存货
            if (!frame_pool_.empty()) {
                // 取最后一个（后进先出，缓存更热）；移动 vector 不复制像素。
                buffer = std::move(frame_pool_.back());
                // 从池中移除已搬空的尾部元素。
                frame_pool_.pop_back();
            }
        }

        // 紧密 RGBA 所需字节数：宽 × 高 × 每像素 4 字节；先把两个 int 转为 size_t 再相乘。
        const std::size_t needed = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        // 输出帧；尺寸和时间点先采用默认值，随后填写宽高。
        VideoFrame video_frame;
        // 接管复用缓冲；若未命中池，buffer 为空，后续 resize 会分配。
        video_frame.buffer = std::move(buffer);
        // 首次分配或分辨率变化：现有大小不等于所需大小时调整。
        if (video_frame.buffer.size() != needed) {
            // resize 可能分配并初始化新元素；同尺寸命中时不会执行，避免每帧清零约 8MB。
            video_frame.buffer.resize(needed);
        }
        // 记录宽度，转换 stride 与上传均使用该值。
        video_frame.width = width;
        // 记录高度，转换输出行数与上传均使用该值。
        video_frame.height = height;
        // 交给调用方写入；此处不归还缓冲，借出状态保持。
        return video_frame;
    }

    /**
     * @brief 把用完的帧缓冲归还池中（纹理上传完成或帧被队列淘汰后调用）。
     * @param frame 右值帧引用；池有空位时移动其 buffer，池满时不移动。
     * @note 借出计数先减一，再竞争池锁。池最多保存 4 个 vector；池满时直接返回，
     *       buffer 留存在调用方帧对象中，最终随该对象析构释放。
     *       调用方必须保证每个借出帧只归还一次，且不要对未借出的帧调用。
     */
    void ReleaseFrame(VideoFrame &&frame) {
        // 归还计数：无论入池还是池满销毁，这次借出都结束了，因此先减一。
        frames_in_use_.fetch_sub(1, std::memory_order_relaxed);
        // 与 AcquireFrame 共用同一把锁，保护 frame_pool_ 的大小、尾部访问和 push。
        std::lock_guard<std::mutex> lock(frame_pool_mutex_);
        // 池已满：不再保留更多大缓冲。
        if (frame_pool_.size() >= kMaxPooledFrames) {
            // 直接返回；本函数没有移动 frame.buffer，调用方帧对象析构时释放内存。
            return;
        }
        // 池未满：把 buffer 移动到池尾，帧对象中的 vector 变为空。
        frame_pool_.push_back(std::move(frame.buffer));
    }

    /**
     * @brief 查询当前已借出、尚未完成 Release 的缓冲数量。
     * @return 原子计数的 int 快照。
     * @note 使用 relaxed 内存序：性能显示只需要计数本身，不依赖它同步像素数据。
     */
    [[nodiscard]] int PoolInUse() const { return frames_in_use_.load(std::memory_order_relaxed); }

    /**
     * @brief 把一帧 YUV AVFrame 转换为 RGBA 的 VideoFrame。
     * @param frame 解码线程持有的源帧；函数只读取其 data/linesize/format/width/height。
     * @return 成功返回已借出的 RGBA 帧；空帧、格式不支持、sws 失败或转换不完整时返回错误。
     * @note 思路：校验入参 -> 从池取缓冲 -> 优先 libyuv SIMD 转换（不适用/失败回落 sws）-> 输出 RGBA。
     *       成功返回的帧仍计入 frames_in_use_，由调用方负责归还。
     *       AVFrame 是解码后的原始画面容器，AVPacket 是输入解码器的压缩数据；本函数不接管 AVFrame。
     */
    // 失败带原因，且不抛异常穿越 FFmpeg 回调
    std::expected<VideoFrame, VideoConvertError> convert(const AVFrame *frame) {
        // 统计本帧 YUV->RGBA 耗时（析构时上报，提前 return 也会记）。
        RoboGo::app::perf::ScopedTimer convert_timer(&RoboGo::app::perf::RecordConvert);
        // 空帧直接拒绝；此时尚未 AcquireFrame，不涉及借出计数。
        if (frame == nullptr) {
            // 上游解码失败时可能给出空指针。
            return std::unexpected(VideoConvertError::NullFrame);
        }

        // 仅支持 NV12（semi-planar 半平面） / YUV420P（I420，planar 三平面） 两种常见图传像素格式，其它格式视为不可处理。
        // 两种 4:2:0 布局，覆盖绝大多数图传编码输出；同样发生在 AcquireFrame 之前。
        if (frame->format != AV_PIX_FMT_NV12 && frame->format != AV_PIX_FMT_YUV420P) {
            // 不支持则直接放弃该帧，不创建输出缓冲。
            return std::unexpected(VideoConvertError::UnsupportedPixelFormat);
        }

        // 从池中取缓冲（同尺寸不清零、不重新分配）；从此处起 frames_in_use_ 已加一。
        VideoFrame video_frame = AcquireFrame(frame->width, frame->height);
        // 目标每行字节数（RGBA，紧密排列）；int 乘法沿用源宽与每像素 4 字节。
        const int destination_stride = video_frame.width * 4;

        // 优先走 libyuv 的 SIMD 转换：NV12/I420 -> ABGR。
        // 在小端平台上 ABGR 的内存字节序即为 R,G,B,A，与 Vulkan R8G8B8A8_UNORM 一致。
        // false 表示尚未成功转换；不满足快速路径条件或 libyuv 返回失败时由 swscale 兜底。
        bool converted = false;
        // libyuv 的这两条入口要求宽高均为偶数；奇数尺寸改走 swscale。
        const bool even_dimensions = (frame->width % 2 == 0) && (frame->height % 2 == 0);
        // 前两个平面 stride 必须为正；YUV420P 还要求第三个平面 stride 为正，NV12 不检查 data[2]。
        const bool positive_strides =
                // 三个条件分别检查 Y、UV 以及 I420 第三平面的 stride；为 0 或负值不进入 libyuv。
                frame->linesize[0] > 0 && frame->linesize[1] > 0 &&
                // YUV420P 额外要求 V 平面 stride 为正，NV12 不读取第三个平面。
                (frame->format != AV_PIX_FMT_YUV420P || frame->linesize[2] > 0);
        // 只有尺寸和 stride 条件都满足才尝试 libyuv，避免把不支持的布局交给快速路径。
        if (even_dimensions && positive_strides) {
            // 已验证格式只能是 NV12 或 YUV420P，这里分别选择对应的 libyuv 入口。
            if (frame->format == AV_PIX_FMT_NV12) {
                // NV12：data[0] 为 Y 平面，data[1] 为交错 UV 平面；返回 0 视为成功。
                converted = libyuv::NV12ToABGR(
                                    // sws_scale 参数续行：源 Y 平面。
                                    frame->data[0], frame->linesize[0],
                                    // sws_scale 参数续行：源 U 平面。
                                    frame->data[1], frame->linesize[1],
                                    // sws_scale 参数续行：目标缓冲与行跨度。
                                    video_frame.buffer.data(), destination_stride,
                                    // sws_scale 参数续行：目标宽高。
                                    video_frame.width, video_frame.height) == 0;
            // 其余已验证格式按 YUV420P/I420 三平面处理。
            } else {
                // YUV420P/I420：data[0..2] 分别为 Y、U、V 平面；返回 0 视为成功。
                converted = libyuv::I420ToABGR(
                                    // sws_scale 参数续行：源 Y 平面。
                                    frame->data[0], frame->linesize[0],
                                    // sws_scale 参数续行：源 U 平面。
                                    frame->data[1], frame->linesize[1],
                                    // sws_scale 参数续行：源 V 平面。
                                    frame->data[2], frame->linesize[2],
                                    // sws_scale 参数续行：目标缓冲与行跨度。
                                    video_frame.buffer.data(), destination_stride,
                                    // sws_scale 参数续行：目标宽高。
                                    video_frame.width, video_frame.height) == 0;
            }
            // 仅在转换成功且此前未记录过时输出一次启用日志。
            if (converted && !libyuv_logged_) {
                // 记录当前进程已实际走到 libyuv 成功路径，而不只是编译时链接了库。
                SPDLOG_INFO("YUV->RGBA 转换已启用 libyuv SIMD 路径");
                // 置位后后续帧不再重复打印；该标志仅解码线程访问。
                libyuv_logged_ = true;
            }
        }

        // 兜底：奇数尺寸、负 stride 或 libyuv 失败时仍走 swscale，保证兼容性。
        if (!converted) {
            // SwsContext 是 FFmpeg swscale 模块的图像转换上下文句柄，专门做像素格式转换、缩放、裁剪。
            // 使用 SWS_FAST_BILINEAR 保证实时性；sws_getCachedContext 在参数不变时会直接复用旧上下文。
            // 参数不变则返回原上下文，避免每帧重建开销
            sws_context_ = sws_getCachedContext(
                    // sws_scale 参数续行：缩放上下文。
                    sws_context_,
                    // 源：宽、高、像素格式(NV12/YUV420P)
                    frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                    // 目标：同宽同高，RGBA 交错格式(每像素 4 字节)
                    frame->width, frame->height, AV_PIX_FMT_RGBA,
                    // 快速双线性：质量够用且开销低；后三个为滤镜参数(不使用)
                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
            // 上下文创建失败(如内存不足)
            if (sws_context_ == nullptr) {
                // 放弃该帧，下帧会再次尝试创建。
                // 注意：video_frame 已在上方 Acquire，本提前返回不会调用 ReleaseFrame；
                // 其 buffer 随局部对象析构，frames_in_use_ 已增加的计数不会在这里减一。
                return std::unexpected(VideoConvertError::SwsContextFailed);
            }

            // sws_scale 需要目标平面指针数组；RGBA 交错格式只有一个目标平面。
            uint8_t *dest_data[1] = {video_frame.buffer.data()};
            // 目标每行字节数(紧密排列，无 padding)
            int dest_linesize[1] = {destination_stride};
            // 执行 YUV -> RGBA 的实际转换；返回转换出的行数。
            // 转换上下文
            const int scaled_height = sws_scale(sws_context_,
                                                // 源平面指针与每行字节数(YUV 各平面 stride)
                                                frame->data, frame->linesize,
                                                // 从第 0 行开始，转换整帧高度
                                                0, frame->height,
                                                // 目标平面指针与 stride
                                                dest_data, dest_linesize);
            // 行数不符说明转换异常
            // 正常情况下应等于输入高度
            if (scaled_height != frame->height) {
                // 转换不完整则丢弃该帧。
                // 与 sws 上下文失败相同：这里没有 ReleaseFrame，局部 buffer 直接析构，
                // 已增加的借出计数不会由该错误路径回退。
                return std::unexpected(VideoConvertError::IncompleteConversion);
            }
        }
        // 180° 方向翻转不在这里做：绘制时把 UV 首尾对调即可，解码线程不再多扫一遍 8MB 像素。
        // 返回转换完成的帧；所有权转移给调用方，借出计数保持，等待入队后回收或主线程释放。
        return video_frame;
    }

// 内部状态
private:
    // 池容量：队列上限也是 4，刚好对应
    static constexpr std::size_t kMaxPooledFrames = 4;
    // 保护 frame_pool_ 的互斥量；不保护 swscale 上下文。
    std::mutex frame_pool_mutex_;
    // 空闲像素缓冲池（每个约 8MB），只保存已归还且可移动复用的 vector。
    std::vector<std::vector<uint8_t>> frame_pool_;
    // sws 上下文(惰性创建并复用，仅作 libyuv 失败时的兜底)；仅解码线程访问。
    SwsContext *sws_context_ = nullptr;
    // 已借出缓冲数（解码线程加、渲染线程减）；跨线程使用原子计数。
    std::atomic<int> frames_in_use_{0};
    // 是否已记录一次 libyuv 路径启用日志（仅解码线程访问）。
    bool libyuv_logged_ = false;
};

/**
 * @brief 构造公共转换器并创建内部实现。
 * @note make_unique 完成 Impl 的默认构造；此时不分配帧缓冲或 sws 上下文。
 */
VideoFrameConverter::VideoFrameConverter() : impl_(std::make_unique<Impl>()) {}

/**
 * @brief 析构公共转换器；默认实现负责销毁 Impl 及其 swscale 上下文和池。
 * @note 调用方必须保证队列已停止清理且没有其他线程正在访问 impl_。
 */
VideoFrameConverter::~VideoFrameConverter() = default;

/**
 * @brief 公共帧租借接口，转交 Impl::AcquireFrame。
 * @param width 图像宽度。
 * @param height 图像高度。
 * @return 已取得所有权的 RGBA 帧。
 */
VideoFrame VideoFrameConverter::AcquireFrame(const int width, const int height) {
    // 转发到解码实现；锁池、必要时 resize 并增加借出计数。
    return impl_->AcquireFrame(width, height);
}

/**
 * @brief 公共帧归还接口，转交 Impl::ReleaseFrame。
 * @param frame 待归还帧的右值引用。
 */
void VideoFrameConverter::ReleaseFrame(VideoFrame &&frame) {
    // 移动语义继续向下传递；是否真正移动 buffer 取决于池是否已满。
    impl_->ReleaseFrame(std::move(frame));
}

/**
 * @brief 获取帧池借出计数。
 * @return 当前尚未 Release 的缓冲数量快照。
 */
int VideoFrameConverter::PoolInUse() const {
    // 转发原子计数读取。
    return impl_->PoolInUse();
}

/**
 * @brief 公共 YUV→RGBA 转换接口。
 * @param frame 解码线程提供的 AVFrame，生命周期由调用方保证覆盖本调用。
 * @return 成功返回 RGBA 帧，失败返回 VideoConvertError。
 */
std::expected<VideoFrame, VideoConvertError> VideoFrameConverter::Convert(const AVFrame *frame) {
    // 转发到仅解码线程使用的 convert；不在公共层额外加锁。
    return impl_->convert(frame);
}

}  // namespace RoboGo::app
