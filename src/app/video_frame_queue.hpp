// video_frame_queue.hpp：解码/自测生产线程与主线程之间的有界 RGBA 帧队列。
#pragma once

#include <pch.hpp>

#include "app/video_frame.hpp"

#include <readerwriterqueue.h>

#include <cstddef>
#include <mutex>
#include <optional>

namespace RoboGo::app {

// 帧缓冲回收接口由 VideoFrameConverter 实现；队列只负责所有权转移和计数。
class VideoFrameRecycler {
public:
    virtual ~VideoFrameRecycler() = default;
    virtual void Recycle(VideoFrame &&frame) = 0;
};

// ReaderWriterQueue 本身只允许单消费者；清空可能来自解码线程，因此所有出队统一串行化。
class VideoFrameQueue {
public:
    explicit VideoFrameQueue(VideoFrameRecycler &recycler, std::size_t capacity = 4)
        : recycler_(recycler), capacity_(capacity) {}

    ~VideoFrameQueue() { Clear(); }

    VideoFrameQueue(const VideoFrameQueue &) = delete;
    VideoFrameQueue &operator=(const VideoFrameQueue &) = delete;

    // 队列满时先丢最旧帧；返回被顶掉的帧数，供调用方累计统计。
    std::size_t Push(VideoFrame frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t dropped = 0;
        while (queue_.size_approx() >= capacity_) {
            VideoFrame discarded;
            if (!queue_.try_dequeue(discarded)) break;
            recycler_.Recycle(std::move(discarded));
            ++dropped;
        }
        queue_.emplace(std::move(frame));
        return dropped;
    }

    // 排空并只保留最新帧，其余立即归还。
    [[nodiscard]] std::optional<VideoFrame> TakeLatest() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::optional<VideoFrame> latest;
        VideoFrame current;
        while (queue_.try_dequeue(current)) {
            if (latest.has_value()) recycler_.Recycle(std::move(*latest));
            latest = std::move(current);
        }
        return latest;
    }

    // codec 切换/断流时由解码线程调用；与主线程 TakeLatest 使用同一把锁。
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        VideoFrame discarded;
        while (queue_.try_dequeue(discarded)) recycler_.Recycle(std::move(discarded));
    }

    [[nodiscard]] int depth() const { return static_cast<int>(queue_.size_approx()); }

private:
    VideoFrameRecycler &recycler_;
    std::size_t capacity_ = 4;
    mutable std::mutex mutex_;
    moodycamel::ReaderWriterQueue<VideoFrame> queue_;
};

}  // namespace RoboGo::app
