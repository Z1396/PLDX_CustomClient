// video_frame_queue_test.cpp：有界帧队列的所有权归还与并发清空压力测试。
//
// 测试策略：用只计数、不保留像素的回收器观察每条帧的最终去向。先在确定性的容量 2
// 场景核对“顶掉/TakeLatest 内部淘汰/调用方归还/Clear”四条路径合计恰好一次；
// 再让生产者并发 Push/Clear、消费者并发 TakeLatest，最终排空并断言 4000 次 Push
// 对应恰好 4000 次回收。测试不验证画面内容，只验证所有权不丢、不重。
#include "app/video_frame_queue.hpp"  // 被测 VideoFrameQueue 与回收接口。

#include <atomic>  // 跨线程回收计数、启动标志和完成标志。
#include <cstdio>  // 输出失败信息与最终统计。
#include <thread>  // 创建并发生产者和消费者线程。

namespace {

using RoboGo::app::VideoFrame;          // 移动传递的帧所有权类型。
using RoboGo::app::VideoFrameQueue;     // 被测有界最新帧队列。

// 测试回收器：只统计调用次数；(void)frame 让空实现明确消费右值引用。
class CountingRecycler final : public RoboGo::app::VideoFrameRecycler {
// 公共接口：实现 Recycler 回调。
public:
    // 每移交一个待销毁帧调用一次；不保存 frame，避免额外延长生命周期。
    void Recycle(VideoFrame &&frame) override {
        (void)frame;  // 像素缓冲随形参析构，本测试只关心归还次数。
        ++recycled;   // 原子自增以支持并发压力场景。
    }

    std::atomic<int> recycled{0};  // 累计回收次数；初值 0。
};

// 构造带 16 字节像素缓冲的最小帧，确保每次 Push 都涉及真实所有权转移。
VideoFrame MakeFrame() {
    VideoFrame frame;          // 空帧对象。
    frame.width = 2;           // 宽 2 像素。
    frame.height = 2;          // 高 2 像素。
    frame.buffer.assign(16, 0x7f);  // 填充非空数据，模拟 2×2 的 RGBA 缓冲。
    return frame;              // 返回值移动给调用方，不复制像素。
}

}  // namespace

// 依次执行确定性所有权计数和并发生命周期压力测试。
int main() {
    int checks = 0;    // 断言数；仅主线程执行断言。
    int failures = 0;  // 失败数。
    // 断言辅助 lambda：条件不成立时累计失败。
    const auto check = [&](bool condition, const char *what) {
        ++checks;  // 累计检查。
        // 条件不成立时累计失败并输出检查点。
        if (!condition) {
            ++failures;                     // 失败计数加一。
            std::printf("FAIL %s\n", what);  // 打印失败检查点。
        }
    };

    CountingRecycler recycler;  // 确定性场景的回收计数器。
    {
        VideoFrameQueue queue(recycler, 2);              // 目标容量为 2。
        check(queue.Push(MakeFrame()) == 0, "first push no drop");   // 第一帧不触发淘汰。
        check(queue.Push(MakeFrame()) == 0, "second push fills capacity");  // 第二帧刚好填满。
        check(queue.Push(MakeFrame()) == 1, "third push drops oldest");  // 第三帧必须顶掉一个最旧帧。
        auto latest = queue.TakeLatest();                // 取最新帧，同时回收队列中较旧的另一帧。
        check(latest.has_value(), "latest frame returned");  // 第三帧应作为最新帧返回。
        if (latest.has_value()) recycler.Recycle(std::move(*latest));  // 调用方负责归还已脱离队列的返回帧。
        check(queue.TakeLatest() == std::nullopt, "queue drained");  // 再取应为空，确认上一次已排空。
        // 这里只关心 Clear 的归还行为，返回值（被顶掉的帧数）不参与断言。
        (void)queue.Push(MakeFrame());  // 再放入一帧作为 Clear 的输入。
        queue.Clear();                  // 主动清空该帧。
        check(queue.depth() == 0, "clear empties queue");  // 近似深度应为 0。
    }
    // 第三帧顶掉 1、TakeLatest 丢弃旧帧 1、调用方归还最新帧 1、Clear 1。
    check(recycler.recycled.load() == 4, "every queued frame recycled exactly once");  // 四次 Push 对应四条且仅四条回收。

    CountingRecycler concurrent_recycler;  // 并发场景独立计数，避免与上一场景混淆。
    {
        VideoFrameQueue queue(concurrent_recycler, 4);  // 容量 4，生产者会频繁触发丢旧。
        std::atomic<bool> start{false};  // 两线程共同等待的起跑信号。
        std::atomic<bool> done{false};   // 生产者完成标志，消费者据此进入最终排空。
        // 启动生产者线程：自旋等待起跑信号后连续 Push。
        std::thread producer([&] {
            while (!start.load(std::memory_order_acquire)) {}  // 自旋等待主线程放行，尽量同时开始。
            // 连续 Push 4000 帧，周期性并发 Clear。
            for (int i = 0; i < 4000; ++i) {
                (void)queue.Push(MakeFrame());       // 每次 Push 恰好移交一个新帧；忽略本次顶掉数量。
                if ((i % 17) == 0) queue.Clear();    // 周期性并发清空，覆盖 Push/Clear 竞争。
            }
            done.store(true, std::memory_order_release);  // 发布 4000 次 Push 已完成的事实。
        // 生产者线程结束。
        });
        // 启动消费者线程：持续 TakeLatest 直到生产者完成且队列排空。
        std::thread consumer([&] {
            while (!start.load(std::memory_order_acquire)) {}  // 与生产者等待同一起跑信号。
            // 循环条件：生产者未完成或队列仍有帧。
            while (!done.load(std::memory_order_acquire) || queue.depth() > 0) {
                auto frame = queue.TakeLatest();  // 持续取最新帧；TakeLatest 内部回收被跳过的旧帧。
                if (frame.has_value()) concurrent_recycler.Recycle(std::move(*frame));  // 归还本次返回的最新帧。
            }
        // 消费者线程结束。
        });
        start.store(true, std::memory_order_release);  // 同时释放生产者和消费者。
        producer.join();                               // 等待全部 Push/Clear 结束。
        consumer.join();                               // 等待消费者观察到 done 并退出。
        // 排空竞争结束后队列中可能残留的帧。
        while (auto remaining = queue.TakeLatest()) {
            concurrent_recycler.Recycle(std::move(*remaining));  // 兜底归还竞争结束后仍留在队列中的帧。
        }
        queue.Clear();  // 幂等清空，回收可能在近似 depth 检查后残留的帧。
    }
    // 每次 Push 的帧最终只能由“顶掉/Clear/TakeLatest/调用方归还”之一回收一次。
    check(concurrent_recycler.recycled.load() == 4000,
          "each of 4000 pushes recycled exactly once");  // 多于 4000 是重复回收，少于 4000 是泄漏。

    std::printf("video_frame_queue: %d checks, %d failed\n", checks, failures);  // 输出统计。
    return failures == 0 ? 0 : 1;  // 任一所有权或队列行为断言失败即返回非 0。
}
