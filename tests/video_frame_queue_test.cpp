// video_frame_queue_test.cpp：有界帧队列的所有权归还与并发清空压力测试。
#include "app/video_frame_queue.hpp"

#include <atomic>
#include <cstdio>
#include <thread>

namespace {

using RoboGo::app::VideoFrame;
using RoboGo::app::VideoFrameQueue;

class CountingRecycler final : public RoboGo::app::VideoFrameRecycler {
public:
    void Recycle(VideoFrame &&frame) override {
        (void)frame;
        ++recycled;
    }

    std::atomic<int> recycled{0};
};

VideoFrame MakeFrame() {
    VideoFrame frame;
    frame.width = 2;
    frame.height = 2;
    frame.buffer.assign(16, 0x7f);
    return frame;
}

}  // namespace

int main() {
    int checks = 0;
    int failures = 0;
    const auto check = [&](bool condition, const char *what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::printf("FAIL %s\n", what);
        }
    };

    CountingRecycler recycler;
    {
        VideoFrameQueue queue(recycler, 2);
        check(queue.Push(MakeFrame()) == 0, "first push no drop");
        check(queue.Push(MakeFrame()) == 0, "second push fills capacity");
        check(queue.Push(MakeFrame()) == 1, "third push drops oldest");
        auto latest = queue.TakeLatest();
        check(latest.has_value(), "latest frame returned");
        if (latest.has_value()) recycler.Recycle(std::move(*latest));
        check(queue.TakeLatest() == std::nullopt, "queue drained");
        // 这里只关心 Clear 的归还行为，返回值（被顶掉的帧数）不参与断言。
        (void)queue.Push(MakeFrame());
        queue.Clear();
        check(queue.depth() == 0, "clear empties queue");
    }
    // 第三帧顶掉 1、TakeLatest 丢弃旧帧 1、调用方归还最新帧 1、Clear 1。
    check(recycler.recycled.load() == 4, "every queued frame recycled exactly once");

    CountingRecycler concurrent_recycler;
    {
        VideoFrameQueue queue(concurrent_recycler, 4);
        std::atomic<bool> start{false};
        std::atomic<bool> done{false};
        std::thread producer([&] {
            while (!start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 4000; ++i) {
                (void)queue.Push(MakeFrame());
                if ((i % 17) == 0) queue.Clear();
            }
            done.store(true, std::memory_order_release);
        });
        std::thread consumer([&] {
            while (!start.load(std::memory_order_acquire)) {}
            while (!done.load(std::memory_order_acquire) || queue.depth() > 0) {
                auto frame = queue.TakeLatest();
                if (frame.has_value()) concurrent_recycler.Recycle(std::move(*frame));
            }
        });
        start.store(true, std::memory_order_release);
        producer.join();
        consumer.join();
        while (auto remaining = queue.TakeLatest()) {
            concurrent_recycler.Recycle(std::move(*remaining));
        }
        queue.Clear();
    }
    // 每次 Push 的帧最终只能由“顶掉/Clear/TakeLatest/调用方归还”之一回收一次。
    check(concurrent_recycler.recycled.load() == 4000,
          "each of 4000 pushes recycled exactly once");

    std::printf("video_frame_queue: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
