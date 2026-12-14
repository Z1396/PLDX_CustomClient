// video_shards_manager.hpp：UDP 分片重组、16 位帧号回绕、有界乱序窗口与链路计数。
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

// UDP 分片缓冲：pooled=true 表示来自固定块池，释放时应归还而不是 delete[]。
struct QueuedPacket {
    uint8_t *data = nullptr;
    size_t size = 0;
    bool pooled = false;
};

struct FrameShards {
    bool is_valid = false;
    uint32_t frame_id = 0;
    uint32_t frame_bytes = 0;
    uint32_t collected_frame_bytes = 0;
    std::map<uint16_t, QueuedPacket> shards;
};

class VideoShardsManager {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using FrameCallback = std::function<void(const std::vector<uint8_t> &frame)>;
    using TimedFrameCallback = std::function<void(const std::vector<uint8_t> &frame,
                                                  TimePoint reassembled_at)>;

    ~VideoShardsManager();

    void set_frame_callback(const FrameCallback &frame_callback);
    void set_timed_frame_callback(const TimedFrameCallback &frame_callback);

    // UDP/IO 线程调用；只拷贝入队，不执行重组。
    void on_receive_shard(const uint8_t *data, size_t size);

    // 解码线程调用；无包时阻塞，收到 wake() 哨兵返回 false。
    bool handle_once();

    void wake();

    // codec 切换/流重置时清空未完成帧和待处理数据报；不增加 abandoned 累计。
    void reset();

    [[nodiscard]] std::size_t queue_depth() const { return packet_queue.size_approx(); }
    [[nodiscard]] std::size_t pending_frame_count() const { return pending_frames.size(); }

private:
    void reset_stream_state(bool count_abandoned);
    void drain_packet_queue();
    void discard_old_frames(uint32_t newest_frame_id);
    void reset_frame_shards(FrameShards &frame_shards);

    // 分片缓冲池：绝大多数 UDP 包 <= 2KB，用固定块复用避免每包 new[]/delete[]。
    // 超过块大小的包仍走普通 new[]，由 pooled 标记区分释放方式。
    static constexpr std::size_t kPacketPoolBlockSize = 2048;
    static constexpr std::size_t kPacketPoolMaxBlocks = 1024;
    QueuedPacket AcquirePacketBuffer(std::size_t size);
    void ReleasePacketBuffer(QueuedPacket &packet);

    std::mutex packet_pool_mutex;
    std::vector<std::unique_ptr<uint8_t[]>> packet_pool;
    moodycamel::BlockingReaderWriterQueue<QueuedPacket> packet_queue;

    uint32_t fixed_frame_id_start = 0;
    uint32_t max_frame_id = 0;
    bool is_current_frame_id_valid = false;
    std::optional<uint32_t> last_complete_frame_id;

    // 最多保留 cache_frame_size 个未完成帧；key 为归一化帧 ID。
    static constexpr std::size_t cache_frame_size = 20;
    static constexpr uint32_t max_frame_bytes = 64u * 1024u * 1024u;
    std::map<uint32_t, FrameShards> pending_frames;

    std::vector<uint8_t> full_frame;
    FrameCallback frame_callback;
    TimedFrameCallback timed_frame_callback;
};

}  // namespace RoboGo::video
