// video_shards_manager.hpp：UDP 分片重组、16 位帧号回绕、有界乱序窗口与链路计数。
//
// 上游：io::VideoStreamReceiver 在 IO 线程回调 on_receive_shard（只拷贝入队，不做重组）。
// 下游：VideoStreamManager 的解码线程循环调用 handle_once，凑齐完整 AU 后同步回调。
// 线程约束：packet_queue 是唯一的跨线程通道；帧缓存与重组状态只在解码线程访问，无锁。
// 所有权：分片缓冲来自 packet_pool 或 new[]，一律由 ReleasePacketBuffer 归还/释放。
#pragma once

#include <pch.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}
#include <readerwriterqueue.h>

#include <chrono>
#include <map>
#include <memory>
#include <mutex>

namespace RoboGo::video {

// UDP 分片缓冲：pooled=true 表示来自固定块池，释放时应归还而不是 delete[]；size 是有效字节数。
// 所有权：在队列与 std::map 之间转移，谁持有谁负责归还——泄漏会直接耗尽分片池。
struct QueuedPacket {
    uint8_t *data = nullptr;
    size_t size = 0;
    bool pooled = false;
};

// 一个未完成帧的重组状态，key 为归一化后的 32 位帧号。
// 生命周期：收到任一分片时创建，凑齐并回调后 erase，超窗口未凑齐由 discard_old_frames 放弃。
// 线程安全：只在解码线程（handle_once 调用栈）内读写；shards 按分片号有序，便于按序拼接。
struct FrameShards {
    bool is_valid = false;
    uint32_t frame_id = 0;
    uint32_t frame_bytes = 0;
    uint32_t collected_frame_bytes = 0;
    std::map<uint16_t, QueuedPacket> shards;
};

// 分片重组器：把 UDP 数据报还原成完整访问单元（AU），并把 16 位线上帧号归一化为 32 位。
// 注意：本类不自带线程，on_receive_shard 与 handle_once 只通过无锁队列交接缓冲所有权。
class VideoShardsManager {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    // 帧回调：仅在解码线程、凑齐 AU 后同步调用；frame 是内部复用缓冲，返回后即失效。
    using FrameCallback = std::function<void(const std::vector<uint8_t> &frame)>;
    // 带时间戳版本：额外给出重组完成时刻（用于帧龄统计）；两者同时设置时优先本回调。
    using TimedFrameCallback = std::function<void(const std::vector<uint8_t> &frame,
                                                  TimePoint reassembled_at)>;

    // 归还所有缓存分片与队列中未处理的数据报；调用方需保证此刻没有其他线程在使用本对象。
    ~VideoShardsManager();

    // 应在启动解码线程前设置；运行中修改无锁保护（只在解码线程读取回调）。
    void set_frame_callback(const FrameCallback &frame_callback);
    void set_timed_frame_callback(const TimedFrameCallback &frame_callback);

    // UDP/IO 线程调用；只拷贝入队，不执行重组。
    // data 来自接收协程的复用缓冲，仅在本次调用内有效，因此这里立即 memcpy。
    void on_receive_shard(const uint8_t *data, size_t size);

    // 解码线程调用；无包时阻塞，收到 wake() 哨兵返回 false。
    // 返回 true 表示可以继续下一轮（包含坏包/丢弃等异常路径），false 只代表收到停止哨兵。
    bool handle_once();

    // 线程安全：从任意线程插入空哨兵包，让阻塞中的 handle_once 立即返回。
    void wake();

    // codec 切换/流重置时清空未完成帧和待处理数据报；不增加 abandoned 累计。
    void reset();

    // 仅用于监控与测试；读取时不加锁，数值相对并发写者只是近似快照。
    [[nodiscard]] std::size_t queue_depth() const { return packet_queue.size_approx(); }
    [[nodiscard]] std::size_t pending_frame_count() const { return pending_frames.size(); }

private:
    // count_abandoned=true 表示调用方判定这些未完成帧是被动丢失（计入统计）；
    // reset()/序号大幅倒退等主动清理传 false，避免污染“链路丢帧”指标。
    void reset_stream_state(bool count_abandoned);
    void drain_packet_queue();
    // 丢弃已滑出重组窗口的帧，避免长期未凑齐的帧永久占用缓存槽与缓冲块。
    void discard_old_frames(uint32_t newest_frame_id);
    // 归还一帧的全部分片缓冲并复位该结构；erase 前必须先调用，否则缓冲泄漏到池外。
    void reset_frame_shards(FrameShards &frame_shards);

    // 分片缓冲池：绝大多数 UDP 包 <= 2KB，用固定块复用避免每包 new[]/delete[]。
    // 超过块大小的包仍走普通 new[]，由 pooled 标记区分释放方式。
    static constexpr std::size_t kPacketPoolBlockSize = 2048;
    static constexpr std::size_t kPacketPoolMaxBlocks = 1024;
    // 取一块 size 字节的缓冲：<= 块大小时优先复用池，池空则新分配并标记 pooled；
    // 分配失败返回 data=nullptr，由调用方计入 BadPackets 后丢弃该包。
    QueuedPacket AcquirePacketBuffer(std::size_t size);
    // 归还缓冲：pooled 且池未满则回收，否则 delete[]；调用后 packet 被复位为空。
    void ReleasePacketBuffer(QueuedPacket &packet);

    // 保护 packet_pool 的互斥量：IO 线程取块、解码线程还块，两个方向都会并发访问池。
    std::mutex packet_pool_mutex;
    std::vector<std::unique_ptr<uint8_t[]>> packet_pool;
    // 无锁阻塞队列：IO 线程生产、解码线程消费，缓冲所有权随 QueuedPacket 一并转移。
    moodycamel::BlockingReaderWriterQueue<QueuedPacket> packet_queue;

    // 16 位线上帧号归一化状态：fixed_frame_id = fixed_frame_id_start + raw_frame_id，仅在解码线程维护。
    uint32_t fixed_frame_id_start = 0;
    uint32_t max_frame_id = 0;
    bool is_current_frame_id_valid = false;
    // 最近一个完整帧的归一化帧号，用于检测缺口；reset 时刻意保留，避免回绕首帧被算成大缺口。
    std::optional<uint32_t> last_complete_frame_id;

    // 最多保留 cache_frame_size 个未完成帧；key 为归一化帧 ID，其中的缓冲由本表独占。
    static constexpr std::size_t cache_frame_size = 20;
    // 帧长上限（64MiB）：线上帧长字段来自网络，超限视为坏包而不是尝试分配。
    static constexpr uint32_t max_frame_bytes = 64u * 1024u * 1024u;
    std::map<uint32_t, FrameShards> pending_frames;

    // 拼接完整 AU 的复用缓冲，避免每帧重新分配；回调期间作为引用参数，返回后即失效。
    std::vector<uint8_t> full_frame;
    FrameCallback frame_callback;
    TimedFrameCallback timed_frame_callback;
};

}  // namespace RoboGo::video
