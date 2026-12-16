// video_shards_manager.hpp：UDP 分片重组、16 位帧号回绕、有界乱序窗口与链路计数。
//
// 上游：io::VideoStreamReceiver 在 IO 线程回调 on_receive_shard（只拷贝入队，不做重组）。
// 下游：VideoStreamManager 的解码线程循环调用 handle_once，凑齐完整 AU 后同步回调。
// 线程约束：packet_queue 是唯一的跨线程通道；帧缓存与重组状态只在解码线程访问，无锁。
// 所有权：分片缓冲来自 packet_pool 或 new[]，一律由 ReleasePacketBuffer 归还/释放。
#pragma once

// 预编译头：标准容器、线程、计时与 spdlog 等公共依赖。
#include <pch.hpp>
// FFmpeg C 接口按 C 链接引入；本类只使用其中的基础类型/内存约定，不直接解码。
extern "C" {
// AVCodec 与 packet/frame 相关声明，保留视频模块统一的 FFmpeg 依赖。
#include <libavcodec/avcodec.h>
// FFmpeg 错误码与 AVERROR 系列定义。
#include <libavutil/error.h>
// 图像尺寸与行宽工具声明。
#include <libavutil/imgutils.h>
// av_malloc/av_free 等内存工具声明。
#include <libavutil/mem.h>
// 软件像素缩放/转换上下文声明；重组阶段不做转换。
#include <libswscale/swscale.h>
}
// moodycamel 阻塞无锁队列：IO 线程生产、解码线程等待消费。
#include <readerwriterqueue.h>

// steady_clock、map、unique_ptr 等也在 pch 中，这里显式列出本头文件直接使用的标准依赖。
#include <chrono>
#include <map>
#include <memory>
#include <mutex>

namespace RoboGo::video {

/**
 * @brief 一个 UDP 数据报的缓冲描述，也是队列和帧缓存之间转移的所有权凭证。
 * @note pooled=true 表示来自固定块池，释放时应归还而不是 delete[]；
 *       size 是本包有效字节数（含 8 字节报文头），不是底层块容量。
 * @warning data 为空表示 wake() 哨兵或分配失败，不能按普通数据报解析。
 */
struct QueuedPacket {
    // 数据缓冲首地址；nullptr 表示空哨兵/无效包。
    uint8_t *data = nullptr;
    // 有效数据长度；大包按实际长度分配，小包也可能小于固定块大小。
    size_t size = 0;
    // true=释放时归还/销毁池化固定块；false=data 指向 new uint8_t[size] 的大包。
    bool pooled = false;
};

/**
 * @brief 一个未完成帧的重组状态，map 的 key 为归一化后的 32 位帧号。
 * @note 收到任一分片时创建，凑齐并回调后 erase，超窗口未凑齐由 discard_old_frames 放弃。
 * @warning 只在解码线程（handle_once 调用栈）内读写；shards 按分片号有序，便于按序拼接。
 */
struct FrameShards {
    // 结构是否已初始化；try_emplace 新建时由 handle_once 置 true。
    bool is_valid = false;
    // 归一化后的 32 位帧 ID，与 pending_frames 的 key 相同。
    uint32_t frame_id = 0;
    // 报文头声明的完整 AU 字节数（不含 UDP 分片头），同一帧的后续分片必须一致。
    uint32_t frame_bytes = 0;
    // 已接收分片 payload 字节数之和；用于判断长度是否达到 frame_bytes 和防止溢出。
    uint32_t collected_frame_bytes = 0;
    // shard_id → 数据报；std::map 的顺序保证最终按 0,1,2... 拼接，重复 shard_id 不覆盖。
    std::map<uint16_t, QueuedPacket> shards;
};

/**
 * @brief 分片重组器：把 UDP 数据报还原成完整访问单元（AU），并归一化 16 位线上帧号。
 * @note 本类不自带线程；on_receive_shard 与 handle_once 通过无锁队列交接缓冲所有权。
 *       除 packet_pool 外，帧号状态、pending_frames、full_frame 和回调均只由解码线程访问。
 */
class VideoShardsManager {
public:  // 公开接口区：IO 线程投递分片，解码线程驱动重组。
    // 重组时间戳使用稳态时钟，避免系统时间跳变影响帧龄。
    using Clock = std::chrono::steady_clock;
    // 完整 AU 重组完成的时间点类型，同时作为解码/显示帧龄的起点。
    using TimePoint = Clock::time_point;
    /**
     * @brief 无时间戳帧回调类型。
     * @param frame 内部复用的 full_frame 引用，仅在同步回调期间有效。
     */
    using FrameCallback = std::function<void(const std::vector<uint8_t> &frame)>;
    /**
     * @brief 带重组完成时刻的帧回调类型。
     * @param frame 内部复用 AU 缓冲，回调返回后可能被下一帧 clear/覆盖。
     * @param reassembled_at 最后一个所需分片到达并通过完整性检查的时刻。
     * @note 两者同时设置时优先使用本回调。
     */
    using TimedFrameCallback = std::function<void(const std::vector<uint8_t> &frame,
                                                  TimePoint reassembled_at)>;  // timed 回调同时交付 AU 和重组完成时刻。

    /**
     * @brief 析构时归还未完成帧和队列中的全部分片缓冲。
     * @note 调用方需保证此刻没有其他线程在使用本对象；残余帧不计入 AbandonedFrames。
     */
    ~VideoShardsManager();

    // 设置无时间戳回调；应在启动解码线程前设置，运行中修改没有额外锁保护。
    void set_frame_callback(const FrameCallback &frame_callback);
    // 设置带时间戳回调；应在启动解码线程前设置，优先于普通帧回调。
    void set_timed_frame_callback(const TimedFrameCallback &frame_callback);

    /**
     * @brief UDP/IO 线程入口：校验并入队一个数据报，不执行重组。
     * @param data 接收协程的复用缓冲，仅在本次调用内有效。
     * @param size 数据报字节数。
     * @note 这里立即 memcpy 到独立缓冲；失败只计数/记录，不向 IO 线程抛异常。
     */
    void on_receive_shard(const uint8_t *data, size_t size);

    /**
     * @brief 解码线程入口：等待并处理一个数据报，必要时完成帧回调。
     * @return true=可继续处理（包括坏包、重复片、未凑齐等）；false=收到 wake() 空哨兵。
     * @note 无包时阻塞在 wait_dequeue；所有数据报异常路径都会归还其缓冲。
     */
    bool handle_once();

    // 从任意线程投递空哨兵，唤醒阻塞中的 handle_once；多余哨兵也会导致一次 false 返回。
    void wake();

    // codec 切换/流重置时清空未完成帧、帧号归一化状态和待处理数据报；不增加 abandoned 累计。
    void reset();

    // 返回无锁队列的近似深度，只用于监控；size_approx 不保证是精确瞬时值。
    [[nodiscard]] std::size_t queue_depth() const { return packet_queue.size_approx(); }
    // 返回当前未完成帧数量；只应在解码线程或停止后用于精确诊断。
    [[nodiscard]] std::size_t pending_frame_count() const { return pending_frames.size(); }

private:  // 私有实现区：重组窗口、缓冲池和回调状态不对外暴露。
    /**
     * @brief 清空 pending_frames 并复位帧号归一化状态。
     * @param count_abandoned true=把有数据的未完成帧计为被动放弃；false=主动重置不计数。
     * @note 保留 last_complete_frame_id，避免序号重置/回绕后的首帧被误报为巨大缺口。
     */
    void reset_stream_state(bool count_abandoned);
    // 非阻塞排空 packet_queue 并归还每个数据报；用于 reset 和析构。
    void drain_packet_queue();
    /**
     * @brief 丢弃已滑出重组窗口的未完成帧。
     * @param newest_frame_id 当前最新归一化帧号。
     * @note 这些帧视为后续分片基本不会再到达，逐帧计入 AbandonedFrames。
     */
    void discard_old_frames(uint32_t newest_frame_id);
    // 归还一帧的全部分片并把 FrameShards 复位；erase 前必须调用，否则池缓冲泄漏。
    void reset_frame_shards(FrameShards &frame_shards);

    // 固定池块大小：不超过 2048 字节的数据报复用该容量。
    static constexpr std::size_t kPacketPoolBlockSize = 2048;
    // 空闲池最多保留 1024 块；超出部分在归还时直接释放。
    static constexpr std::size_t kPacketPoolMaxBlocks = 1024;
    /**
     * @brief 取得一块可容纳 size 字节的分片缓冲。
     * @param size 数据报实际长度。
     * @return data=nullptr 表示分配失败；pooled 决定 ReleasePacketBuffer 的归还方式。
     */
    QueuedPacket AcquirePacketBuffer(std::size_t size);
    // 归还缓冲：pooled 且池未满则回池，否则由 unique_ptr 释放；非 pooled 使用 delete[]；
    // 最后把 packet 复位为空，防止重复释放。
    void ReleasePacketBuffer(QueuedPacket &packet);

    // 保护 packet_pool：IO 线程可能取块、解码线程可能还块，两个方向都会并发访问。
    std::mutex packet_pool_mutex;
    // 固定大小空闲块列表；unique_ptr<uint8_t[]> 负责最终 delete[]。
    std::vector<std::unique_ptr<uint8_t[]>> packet_pool;
    // 无锁阻塞队列：IO 线程生产、解码线程消费，QueuedPacket 的缓冲所有权随入队转移。
    moodycamel::BlockingReaderWriterQueue<QueuedPacket> packet_queue;

    // 16 位线上帧号归一化基准：fixed_frame_id = fixed_frame_id_start + raw_frame_id。
    // 仅在解码线程维护；回绕或大幅倒退时调整基准。
    uint32_t fixed_frame_id_start = 0;
    // 已观察到的最大归一化帧号（重组窗口水位），只前进（大幅倒退重置时除外）。
    uint32_t max_frame_id = 0;
    // 是否已经收到首个可用于初始化帧号窗口的分片。
    bool is_current_frame_id_valid = false;
    // 最近一个完整帧的归一化帧号，用于统计帧间缺口；reset_stream_state 刻意保留。
    std::optional<uint32_t> last_complete_frame_id;

    // 最多保留的未完成帧窗口大小；同时参与判断回绕、旧帧和过期帧。
    static constexpr std::size_t cache_frame_size = 20;
    // 帧长上限（64MiB）：线上 frame_bytes 是不可信输入，超限直接判坏包，避免巨额分配/等待。
    static constexpr uint32_t max_frame_bytes = 64u * 1024u * 1024u;
    // 归一化帧号 → 未完成帧；map 按帧号有序，过期清理时可顺序遍历并 erase。
    std::map<uint32_t, FrameShards> pending_frames;

    // 拼接完整 AU 的复用缓冲，避免每帧重新分配；回调期间作为 const 引用，返回后即可能失效。
    std::vector<uint8_t> full_frame;
    // 普通帧回调；与 timed_frame_callback 同时存在时不优先使用。
    FrameCallback frame_callback;
    // 带完成时刻的帧回调，VideoStreamManager 正常使用这一入口。
    TimedFrameCallback timed_frame_callback;
};

}  // namespace RoboGo::video
