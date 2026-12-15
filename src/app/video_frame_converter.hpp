// video_frame_converter.hpp：FFmpeg AVFrame(YUV) -> RGBA 转换器与像素缓冲池。

#pragma once

#include <pch.hpp>

#include "app/application_types.hpp"
#include "app/video_frame_queue.hpp"

#include <atomic>
#include <cstddef>
#include <expected>
#include <mutex>
#include <vector>

struct AVFrame;
struct SwsContext;

namespace RoboGo::app {

// 视频帧转换失败的具体原因。
enum class VideoConvertError {
    NullFrame,
    UnsupportedPixelFormat,
    SwsContextFailed,
    IncompleteConversion,
};

[[nodiscard]] const char *ToString(VideoConvertError error) noexcept;

// 把解码后的 YUV 帧转换为 RGBA，并复用像素缓冲。
class VideoFrameConverter final : public VideoFrameRecycler {
public:
    VideoFrameConverter();
    ~VideoFrameConverter();
    VideoFrameConverter(const VideoFrameConverter &) = delete;
    VideoFrameConverter &operator=(const VideoFrameConverter &) = delete;

    // 从池中借出一个至少 width*height*4 的缓冲。
    [[nodiscard]] VideoFrame AcquireFrame(int width, int height);

    // 把用完的缓冲归还池中。
    void ReleaseFrame(VideoFrame &&frame);
    // VideoFrameQueue 的回收入口。
    void Recycle(VideoFrame &&frame) override { ReleaseFrame(std::move(frame)); }

    // 当前已借出、尚未归还的缓冲数。
    [[nodiscard]] int PoolInUse() const;

    // 把一帧 YUV AVFrame 转换为 RGBA。
    std::expected<VideoFrame, VideoConvertError> Convert(const AVFrame *frame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace RoboGo::app
