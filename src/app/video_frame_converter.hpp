// video_frame_converter.hpp：FFmpeg AVFrame(YUV) -> RGBA 转换器与像素缓冲池。
// 职责：校验并转换解码帧、按尺寸提供可复用像素缓冲、回收队列及主线程用完的缓冲。
// 线程模型：Convert 以及其内部 libyuv/swscale 状态只由视频解码线程访问；
//   AcquireFrame 在解码/自测生产线程调用，ReleaseFrame 可由队列清理路径或主线程调用。
//   空闲缓冲池由 frame_pool_mutex_ 保护，借出计数为原子变量。
// 关键不变量：成功 AcquireFrame 并作为有效帧返回后，调用方最终应经 ReleaseFrame/Recycle 归还一次；
//   队列通过 VideoFrameRecycler 回收入口转移所有权，回收后的帧不得再次使用。
//   实现内 resize 异常及 Convert 的 sws 失败提前返回没有回退借出计数，详见 .cpp 对应分支。
// 上下游：上游为视频解码/自测生产线程，下游为 VideoFrameQueue 与主线程上传后的缓冲归还。

#pragma once

// 预编译头：项目常用标准库与平台类型。
#include <pch.hpp>

// LaunchOptions 等应用类型；同时提供 VideoFrame 定义。
#include "app/application_types.hpp"
// VideoFrameRecycler 接口与 VideoFrameQueue 的所有权约定。
#include "app/video_frame_queue.hpp"

// std::atomic：跨线程维护借出缓冲计数。
#include <atomic>
// std::size_t：池容量与尺寸计算类型。
#include <cstddef>
// std::expected：返回帧或具体转换错误，避免用异常穿越 FFmpeg 回调边界。
#include <expected>
// std::mutex：保护空闲缓冲池。
#include <mutex>
// std::vector：保存空闲像素缓冲。
#include <vector>

// FFmpeg 解码帧的不透明声明；头文件接口只用指针，不暴露 FFmpeg 头。
struct AVFrame;
// libswscale 转换上下文的不透明声明；具体指针保存在 Impl 中。
struct SwsContext;

// 应用层命名空间：视频转换错误与转换器均属于应用视频管线。
namespace RoboGo::app {

/**
 * @brief 视频帧转换失败的具体原因。
 * @note 这些值只用于错误分类与日志，不会作为异常抛出。
 */
enum class VideoConvertError {
    /// @brief 输入 AVFrame 指针为空。
    NullFrame,
    /// @brief 输入不是当前支持的 NV12 或 YUV420P 像素格式。
    UnsupportedPixelFormat,
    /// @brief libswscale 兜底路径未能创建或取得转换上下文。
    SwsContextFailed,
    /// @brief swscale 返回的转换行数不等于输入帧高度。
    IncompleteConversion,
};

/**
 * @brief 将转换错误枚举转换为稳定的英文日志文本。
 * @param error 要转换的错误值。
 * @return 以 null 结尾的静态字符串；未知枚举值返回 "unknown"。
 * @note 不分配内存，noexcept，可在日志与错误处理路径直接调用。
 */
[[nodiscard]] const char *ToString(VideoConvertError error) noexcept;

/**
 * @brief 把解码后的 YUV 帧转换为 RGBA，并复用像素缓冲。
 * @note final 禁止继续派生；对象内部使用 pimpl，持有 swscale 上下文和帧池。
 *       必须比其服务的 VideoFrameQueue 后析构，确保队列析构清空时回收器仍有效。
 */
class VideoFrameConverter final : public VideoFrameRecycler {
// 公共接口区：构造、帧租借/归还、池计数与转换能力。
public:
    /**
     * @brief 创建转换器实现；此时尚未创建 swscale 上下文。
     */
    VideoFrameConverter();
    /**
     * @brief 销毁实现并释放 swscale 上下文、空闲缓冲。
     * @note 调用前应确保没有生产线程仍在 Convert/Acquire，且所有队列回收已完成。
     */
    ~VideoFrameConverter();
    /// @brief 禁止拷贝：内部持有 FFmpeg 上下文、互斥锁与独占资源。
    VideoFrameConverter(const VideoFrameConverter &) = delete;
    /// @brief 禁止拷贝赋值：理由同拷贝构造。
    VideoFrameConverter &operator=(const VideoFrameConverter &) = delete;

    /**
     * @brief 从池中借出一个用于写入 RGBA 像素的帧。
     * @param width 图像宽度（像素），参与所需字节数计算。
     * @param height 图像高度（像素），参与所需字节数计算。
     * @return 持有像素缓冲、宽度和高度的 VideoFrame；所有权交给调用方。
     * @note 优先复用池中最后归还的 vector；缓冲大小不等于 width*height*4 时会 resize。
     *       同尺寸复用不清零，因为后续转换会覆盖像素；进入实现时借出计数原子加一。
     *       实现未校验宽高非负，也未检查尺寸乘法溢出；调用方须提供合法且可分配的尺寸。
     */
    [[nodiscard]] VideoFrame AcquireFrame(int width, int height);

    /**
     * @brief 把用完的帧缓冲归还池中，或在池满时随帧释放。
     * @param frame 右值帧引用；函数会移动其 buffer，调用后不得再使用该帧。
     * @note 每次借出的帧只能归还一次；进入实现时借出计数原子减一。
     *       池最多保存 4 个空闲 buffer，超过上限的 buffer 直接销毁。
     */
    void ReleaseFrame(VideoFrame &&frame);
    /**
     * @brief VideoFrameQueue 的回收入口。
     * @param frame 队列淘汰、清空或取出的旧帧，以右值移动进入回收器。
     * @note 队列在互斥锁内调用本函数；这里直接转交 ReleaseFrame，不在回收时重新入队。
     */
    void Recycle(VideoFrame &&frame) override { ReleaseFrame(std::move(frame)); }

    /**
     * @brief 查询当前已借出、尚未归还的缓冲数量。
     * @return 原子计数的宽松读取值，供性能面板显示。
     * @note 是瞬时快照；返回后其他线程可能立即 Acquire/Release。
     */
    [[nodiscard]] int PoolInUse() const;

    /**
     * @brief 把一帧 YUV AVFrame 转换为 RGBA。
     * @param frame 解码器输出的帧；仅本次调用期间访问，不取得 AVFrame 所有权。
     * @return 成功时返回持有 RGBA 缓冲的 VideoFrame；失败时返回具体错误。
     * @note 仅支持 NV12/YUV420P；满足偶数尺寸和正 stride 时优先 libyuv，失败或不适用时回落 swscale。
     *       成功返回的帧已计入借出数，调用方必须入队或 ReleaseFrame；失败路径的资源归属见实现。
     */
    std::expected<VideoFrame, VideoConvertError> Convert(const AVFrame *frame);

// 私有实现区：pimpl 隔离 FFmpeg/libswscale 类型与帧池状态。
private:
    /// @brief 私有实现：swscale 上下文、帧池与计数均隐藏在 .cpp 中。
    struct Impl;
    /// @brief 独占实现对象，保证 FFmpeg 类型不暴露到公共头。
    std::unique_ptr<Impl> impl_;
};

}  // namespace RoboGo::app
