// video_frame_queue.hpp：解码/自测生产线程与主线程之间的有界 RGBA 帧队列。
// 职责：转移 VideoFrame 所有权，在入队过满、只取最新、断流清空和析构时淘汰旧帧。
// 线程模型：Push 可由真实解码线程或自测线程调用；TakeLatest 由主线程调用；
//   Clear 可由解码线程的流重置回调或析构路径调用。mutex_ 串行化所有入队与出队操作，
//   出队侧由此统一满足 ReaderWriterQueue 的单消费者约束。depth() 不加锁，只读近似值。
// 关键不变量：队列本身不复制像素；每个成功移交的帧最终只能由“被淘汰、被 Clear、
//   被 TakeLatest 丢弃”之一调用 recycler_.Recycle 一次，或由 TakeLatest 作为最新帧返回。
//   返回给主线程的最新帧已脱离队列，必须由调用方在上传后另行 Release/Recycle，不能再次入队。
// 上下游：上游为解码/自测生产线程，下游为主线程 TakeLatest、流重置 Clear 以及 Recycler 帧池。

#pragma once

// 预编译头：标准库基础类型与项目通用配置。
#include <pch.hpp>

// VideoFrame：队列中移动传递的像素缓冲所有者。
#include "app/video_frame.hpp"

// moodycamel::ReaderWriterQueue：底层队列实现，这里通过入队前丢旧策略维持目标深度。
#include <readerwriterqueue.h>

// std::size_t：容量、循环与丢弃计数类型。
#include <cstddef>
// std::mutex / std::lock_guard：统一保护所有 try_dequeue 与 emplace 边界。
#include <mutex>
// std::optional：TakeLatest 空队列与最新帧的返回载体。
#include <optional>

namespace RoboGo::app {

/**
 * @brief 帧缓冲回收接口，由 VideoFrameConverter 实现。
 * @note 回收器不负责决定队列策略；它只接收已经从队列移除、不会再被显示的帧。
 *       实现必须消费右值帧（移动缓冲或让其析构），且不得把同一帧重新放回队列。
 */
class VideoFrameRecycler {
// 回收器公共接口：队列只负责淘汰策略，不决定缓冲如何复用或释放。
public:
    /**
     * @brief 虚析构：允许通过接口安全销毁实现对象。
     */
    virtual ~VideoFrameRecycler() = default;

    /**
     * @brief 回收一个已从队列移除的帧。
     * @param frame 右值帧；实现负责移动其缓冲或任其随调用结束销毁。
     * @note 队列每移除一个待淘汰帧只调用一次；调用后原对象不得再使用。
     */
    virtual void Recycle(VideoFrame &&frame) = 0;
};

/**
 * @brief 保留最新画面的线程安全帧队列。
 * @note 不拷贝 VideoFrame，也不拥有 recycler_；回收器必须比队列存活更久。
 *       队列析构函数会调用 Clear，因此成员析构期间仍可通过有效引用回收缓冲。
 */
class VideoFrameQueue {
// 队列公共接口：构造、入队、取最新、清空与近似深度查询。
public:
    /**
     * @brief 构造队列并绑定回收器、目标容量。
     * @param recycler 队列淘汰旧帧时使用的回收器，生命周期必须覆盖本队列。
     * @param capacity Push 前的目标队列深度，默认 4；达到该深度时先尝试淘汰最旧帧。
     * @note 构造函数不预分配像素缓冲，也不取得 recycler 所有权。
     *       capacity 不会被校验为正数；若为 0，Push 仍会先尝试清空，队列为空时 break，
     *       随后依然放入新帧，因此“0 容量”不表示拒绝入队或队列始终为空。
     */
    explicit VideoFrameQueue(VideoFrameRecycler &recycler, std::size_t capacity = 4)
        // 保存回收器引用和目标容量；函数体不分配帧或校验 capacity。
        : recycler_(recycler), capacity_(capacity) {}

    /**
     * @brief 析构前排空队列并回收剩余帧。
     * @note Clear 是幂等的；析构函数体执行时 recycler_ 与 mutex_ 仍有效。
     *       已经由 TakeLatest 返回给调用方的帧不在队列中，不由析构处理。
     */
    ~VideoFrameQueue() { Clear(); }

    /// @brief 禁止拷贝：队列含互斥锁，且帧所有权不能被复制。
    VideoFrameQueue(const VideoFrameQueue &) = delete;
    /// @brief 禁止拷贝赋值：理由同拷贝构造。
    VideoFrameQueue &operator=(const VideoFrameQueue &) = delete;

    /**
     * @brief 入队一帧；队列达到目标深度时先丢最旧帧。
     * @param frame 按值接收调用方移动来的帧，随后被移动入队；调用方原对象不再持有它。
     * @return 本次为腾出位置而实际出队并回收的旧帧数。
     * @note 全程持有 mutex_，与 TakeLatest/Clear 互斥。
     *       size_approx 是近似深度；若达到容量却 try_dequeue 失败，会停止淘汰并继续入队，
     *       避免在暂时为空的队列上无限循环。返回值供调用方累计丢弃统计。
     */
    std::size_t Push(VideoFrame frame) {
        // 独占队列锁：容量判断、旧帧出队、回收和新帧入队是一个连续边界。
        std::lock_guard<std::mutex> lock(mutex_);
        // 本次入队顶掉的旧帧数量。
        std::size_t dropped = 0;
        // 近似深度达到容量就持续尝试丢最旧帧，为新帧腾出位置。
        while (queue_.size_approx() >= capacity_) {
            // 接收从队首移出的旧帧；其缓冲随后交给回收器。
            VideoFrame discarded;
            // 队列实际已无法出队时直接停止淘汰，防止空转；随后仍尝试放入新帧。
            if (!queue_.try_dequeue(discarded)) break;
            // 旧帧已脱离队列：移动给回收器，完成这一条所有权路径。
            recycler_.Recycle(std::move(discarded));
            // 每成功淘汰并回收一帧，丢弃计数加一。
            ++dropped;
        }
        // 新帧移动进底层队列；锁在本次调用返回时释放。
        queue_.emplace(std::move(frame));
        // 只返回顶掉的旧帧数，不包含转换前主动丢帧或 TakeLatest 内部淘汰数。
        return dropped;
    }

    /**
     * @brief 排空队列并只把最后入队的一帧返回给主线程。
     * @return 有帧时返回最新帧；队列为空时返回 std::nullopt。
     * @note 全程持有 mutex_。遍历中每当取得更新的一帧，就把此前暂存的较旧帧立即回收。
     *       循环结束后，所有未返回的帧均恰好经过 Recycle；返回帧的所有权转交给调用方。
     */
    [[nodiscard]] std::optional<VideoFrame> TakeLatest() {
        // 与 Push/Clear 共用同一把锁，保证底层队列只有一个消费者边界。
        std::lock_guard<std::mutex> lock(mutex_);
        // 暂存当前见到的最新帧；最终若有值则移动给调用方。
        std::optional<VideoFrame> latest;
        // 复用的出队载体，每次成功出队都会接收下一帧。
        VideoFrame current;
        // 持续从队首取出，直到底层队列为空或本次无法继续出队。
        while (queue_.try_dequeue(current)) {
            // latest 已有值时，它是比 current 更旧的帧，不能作为显示结果。
            if (latest.has_value()) recycler_.Recycle(std::move(*latest));
            // 用刚出队的帧替换暂存值；旧 latest 已在上方移动回收。
            latest = std::move(current);
        }
        // 返回最后一次成功出队的帧；无帧时 latest 保持空。锁随返回释放。
        return latest;
    }

    /**
     * @brief 清空当前排队的全部帧，并把每个缓冲归还回收器。
     * @note 由 codec 切换/断流重置回调与析构调用；与主线程 TakeLatest 使用同一把锁。
     *       不改变回收器、容量或队列对象本身，清空后仍可继续 Push。
     */
    void Clear() {
        // 独占锁：防止与 Push 或主线程取帧并发操作底层队列。
        std::lock_guard<std::mutex> lock(mutex_);
        // 复用出队对象，逐个接收待销毁的旧帧。
        VideoFrame discarded;
        // 每成功取出一帧就移动回收；try_dequeue 失败表示当前没有更多可取出的元素。
        while (queue_.try_dequeue(discarded)) recycler_.Recycle(std::move(discarded));
    }

    /**
     * @brief 查询底层队列的近似深度。
     * @return 当前排队帧数的近似值，并转换为 int 供 UI/性能统计使用。
     * @note 不加 mutex_，也不与某次 Push/TakeLatest 构成原子快照；不能用于严格所有权判断。
     *       转换前丢帧策略和性能面板只需要这个近似水位。
     */
    [[nodiscard]] int depth() const { return static_cast<int>(queue_.size_approx()); }

// 私有状态区：回收器引用、容量、互斥锁和底层移动语义队列。
private:
    /// @brief 帧回收器引用；不拥有对象，生命周期必须长于本队列。
    VideoFrameRecycler &recycler_;
    /// @brief Push 时使用的目标深度；默认 4，可由构造函数覆盖。
    std::size_t capacity_ = 4;
    /// @brief 串行化所有入队/出队与回收操作；depth() 的近似查询不加此锁。
    mutable std::mutex mutex_;
    /// @brief 底层移动语义帧队列；实际像素由 VideoFrame 的 vector 持有。
    moodycamel::ReaderWriterQueue<VideoFrame> queue_;
};

}  // namespace RoboGo::app
