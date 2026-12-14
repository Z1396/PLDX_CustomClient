// video_frame_converter.cpp：YUV->RGBA 转换与像素缓冲池的实现。

#include "app/video_frame_converter.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#include <libyuv.h>

#include "app/perf_stats.hpp"
#include "logging/logging.hpp"

namespace RoboGo::app {

[[nodiscard]] const char *ToString(const VideoConvertError error) noexcept {
    switch (error) {
        case VideoConvertError::NullFrame:              return "null frame";
        case VideoConvertError::UnsupportedPixelFormat: return "unsupported pixel format";
        case VideoConvertError::SwsContextFailed:       return "sws context creation failed";
        case VideoConvertError::IncompleteConversion:   return "incomplete conversion";
    }
    return "unknown";
}

// AvFrameRgbaConverter —— 将 FFmpeg 解码得到的 AVFrame(YUV) 转换为 RGBA 像素缓冲，
// 并复用像素缓冲池；画面 180° 翻转由绘制时的 UV 完成，不在这里碰像素。
// 只在 IO 线程的帧回调里使用，故内部不加锁(池访问除外)
struct VideoFrameConverter::Impl {
// 对外只暴露"转换"与帧池
public:
    // 无内部线程配置，默认构造即可
    Impl() = default;

    /**
     * @brief 析构时释放 sws 上下文，防止内存泄漏。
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
     * @brief 从池中取一个可写的帧缓冲（尺寸不符才重新分配，同尺寸直接复用，不清零）。为什么要池：原来每帧都构造新的 VideoFrame，`resize(宽*高*4)` 会把 8.29MB
     *        全部填 0，而紧接着 sws_scale 又整帧覆盖它——实测这次清零要 0.71ms/帧（本机 1920x1080）。
     */
    [[nodiscard]] VideoFrame AcquireFrame(const int width, const int height) {
        // 借出计数：在管道里流通的缓冲
        frames_in_use_.fetch_add(1, std::memory_order_relaxed);
        // 待复用的像素缓冲
        std::vector<uint8_t> buffer;
        {
            // 解码线程取、渲染线程还，需要互斥
            std::lock_guard<std::mutex> lock(frame_pool_mutex_);
            // 池里有存货
            if (!frame_pool_.empty()) {
                // 取最后一个（后进先出，缓存更热）
                buffer = std::move(frame_pool_.back());
                // 从池中移除
                frame_pool_.pop_back();
            }
        }

        const std::size_t needed = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
        // 输出帧
        VideoFrame video_frame;
        // 接管复用缓冲
        video_frame.buffer = std::move(buffer);
        // 首次分配或分辨率变化
        if (video_frame.buffer.size() != needed) {
            // 只有这一步会清零，且一生只发生几次
            video_frame.buffer.resize(needed);
        }
        // 记录宽度
        video_frame.width = width;
        // 记录高度
        video_frame.height = height;
        // 交给调用方写入
        return video_frame;
    }

    /**
     * @brief 把用完的帧缓冲归还池中（纹理上传完成后调用）。
     * @note 说明：池容量有上限，超出部分直接随帧销毁，避免异常情况下把显存/内存一直攥着。
     */
    void ReleaseFrame(VideoFrame &&frame) {
        // 归还计数：池满直接丢弃时缓冲已不在管道里
        frames_in_use_.fetch_sub(1, std::memory_order_relaxed);
        // 与 AcquireFrame 共用同一把锁
        std::lock_guard<std::mutex> lock(frame_pool_mutex_);
        // 池已满
        if (frame_pool_.size() >= kMaxPooledFrames) {
            // 直接丢弃（析构会释放这块内存）
            return;
        }
        // 缓冲归池
        frame_pool_.push_back(std::move(frame.buffer));
    }

    /**
     * @brief 当前已借出、尚未归还的像素缓冲数量（性能面板用）。
     */
    [[nodiscard]] int PoolInUse() const { return frames_in_use_.load(std::memory_order_relaxed); }

    /**
     * @brief 把一帧 YUV AVFrame 转换为 RGBA 的 VideoFrame。
     * @note 思路：校验入参 -> libyuv SIMD 转换（失败回落 sws）-> 输出 RGBA。
     * @return 成功返回像素数据，失败返回带具体原因的 unexpected。AVFrame（libavutil）：存放【解码之后、未压缩的原始画面/音频】的容器，即 YUV 帧载体，与 AVPacket
     *        成对。AVPacket：压缩数据（H.264 码流包，输入给解码器）AVFrame：解码出来的裸数据（YUV/RGB，解码器输出）
     */
    // 失败带原因，且不抛异常穿越 FFmpeg 回调
    std::expected<VideoFrame, VideoConvertError> convert(const AVFrame *frame) {
        // 统计本帧 YUV->RGBA 耗时（析构时上报，提前 return 也会记）
        RoboGo::app::perf::ScopedTimer convert_timer(&RoboGo::app::perf::RecordConvert);
        // 空帧直接拒绝
        if (frame == nullptr) {
            // 上游解码失败时可能给出空指针
            return std::unexpected(VideoConvertError::NullFrame);
        }

        // 仅支持 NV12（semi-planar 半平面） / YUV420P（I420，planar 三平面） 两种常见图传像素格式，其它格式视为不可处理。
        // 两种 4:2:0 布局，覆盖绝大多数图传编码输出
        if (frame->format != AV_PIX_FMT_NV12 && frame->format != AV_PIX_FMT_YUV420P) {
            // 不支持则直接放弃该帧
            return std::unexpected(VideoConvertError::UnsupportedPixelFormat);
        }

        // 从池中取缓冲（同尺寸不清零、不重新分配）
        VideoFrame video_frame = AcquireFrame(frame->width, frame->height);
        // 目标每行字节数（RGBA，紧密排列）
        const int destination_stride = video_frame.width * 4;

        // 优先走 libyuv 的 SIMD 转换：NV12/I420 -> ABGR。
        // 在小端平台上 ABGR 的内存字节序即为 R,G,B,A，与 Vulkan R8G8B8A8_UNORM 一致。
        bool converted = false;
        const bool even_dimensions = (frame->width % 2 == 0) && (frame->height % 2 == 0);
        const bool positive_strides =
                frame->linesize[0] > 0 && frame->linesize[1] > 0 &&
                (frame->format != AV_PIX_FMT_YUV420P || frame->linesize[2] > 0);
        if (even_dimensions && positive_strides) {
            if (frame->format == AV_PIX_FMT_NV12) {
                converted = libyuv::NV12ToABGR(
                                    frame->data[0], frame->linesize[0],
                                    frame->data[1], frame->linesize[1],
                                    video_frame.buffer.data(), destination_stride,
                                    video_frame.width, video_frame.height) == 0;
            } else {
                converted = libyuv::I420ToABGR(
                                    frame->data[0], frame->linesize[0],
                                    frame->data[1], frame->linesize[1],
                                    frame->data[2], frame->linesize[2],
                                    video_frame.buffer.data(), destination_stride,
                                    video_frame.width, video_frame.height) == 0;
            }
            if (converted && !libyuv_logged_) {
                SPDLOG_INFO("YUV->RGBA 转换已启用 libyuv SIMD 路径");
                libyuv_logged_ = true;
            }
        }

        // 兜底：奇数尺寸、负 stride 或 libyuv 失败时仍走 swscale，保证兼容性。
        if (!converted) {
            // SwsContext 是 FFmpeg swscale 模块的图像转换上下文句柄，专门做像素格式转换、缩放、裁剪。
            // 使用 SWS_FAST_BILINEAR 保证实时性；sws_getCachedContext 在参数不变时会直接复用旧上下文。
            // 参数不变则返回原上下文，避免每帧重建开销
            sws_context_ = sws_getCachedContext(
                    // 旧上下文；首次为 nullptr
                    sws_context_,
                    // 源：宽、高、像素格式(NV12/YUV420P)
                    frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                    // 目标：同宽同高，RGBA 交错格式(每像素 4 字节)
                    frame->width, frame->height, AV_PIX_FMT_RGBA,
                    // 快速双线性：质量够用且开销低；后三个为滤镜参数(不使用)
                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
            // 上下文创建失败(如内存不足)
            if (sws_context_ == nullptr) {
                // 放弃该帧，下帧会再次尝试创建
                return std::unexpected(VideoConvertError::SwsContextFailed);
            }

            // sws_scale 需要目标平面指针数组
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
                // 转换不完整则丢弃该帧
                return std::unexpected(VideoConvertError::IncompleteConversion);
            }
        }
        // 180° 方向翻转不在这里做：绘制时把 UV 首尾对调即可，解码线程不再多扫一遍 8MB 像素。
        // 返回转换完成的帧
        return video_frame;
    }

// 内部状态
private:
    // 池容量：队列上限也是 4，刚好对应
    static constexpr std::size_t kMaxPooledFrames = 4;
    // 保护 frame_pool_ 的互斥量
    std::mutex frame_pool_mutex_;
    // 空闲像素缓冲池（每个约 8MB）
    std::vector<std::vector<uint8_t>> frame_pool_;
    // sws 上下文(惰性创建并复用，仅作 libyuv 失败时的兜底)
    SwsContext *sws_context_ = nullptr;
    // 已借出缓冲数（解码线程加、渲染线程减）
    std::atomic<int> frames_in_use_{0};
    // 是否已记录一次 libyuv 路径启用日志（仅解码线程访问）
    bool libyuv_logged_ = false;
};

VideoFrameConverter::VideoFrameConverter() : impl_(std::make_unique<Impl>()) {}

VideoFrameConverter::~VideoFrameConverter() = default;

VideoFrame VideoFrameConverter::AcquireFrame(const int width, const int height) {
    return impl_->AcquireFrame(width, height);
}

void VideoFrameConverter::ReleaseFrame(VideoFrame &&frame) {
    impl_->ReleaseFrame(std::move(frame));
}

int VideoFrameConverter::PoolInUse() const {
    return impl_->PoolInUse();
}

std::expected<VideoFrame, VideoConvertError> VideoFrameConverter::Convert(const AVFrame *frame) {
    return impl_->convert(frame);
}

}  // namespace RoboGo::app
