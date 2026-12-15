// video_shards_manager.cpp：UDP 分片缓冲池、16 位帧号归一化与完整 AU 重组。
//
// 线程边界：on_receive_shard 在 IO 线程只做拷贝入队；handle_once 在解码线程消费队列，
// 维护 pending_frames/回绕状态并同步回调下游，因此重组逻辑无需加锁。
// 资源生命周期：每个分片缓冲要么在队列里、要么在 pending_frames 里，两条路径都必须在
// 丢弃时走 ReleasePacketBuffer，否则池会逐步耗尽，最终退化为每包新分配。
#include <ranges>
#include <arpa/inet.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

#include "video_shards_manager.hpp"
#include "app/perf_stats.hpp"
namespace RoboGo::video {
namespace perf = RoboGo::app::perf;

namespace {
// 线上固定 8 字节报文头（大端）：u16 frame_id | u16 shard_id | u32 frame_bytes。
constexpr std::size_t kUdpHeaderBytes = 8;
// 队列积压治理：超过高水位时只保留最新的一部分，避免解码跟不上时延迟无限增长。
constexpr std::size_t kPacketBacklogTrim = 256;
constexpr std::size_t kPacketBacklogHigh = 512;
}

// 析构即做一次彻底清理：先归还未完成帧的分片，再排空队列；不以“放弃帧”计数，
// 因为进程退出时的残留不代表链路质量问题。
VideoShardsManager::~VideoShardsManager() {
    reset_stream_state(false);
    drain_packet_queue();
}

void VideoShardsManager::set_frame_callback(const FrameCallback &callback) {
    frame_callback = callback;
}

void VideoShardsManager::set_timed_frame_callback(const TimedFrameCallback &callback) {
    timed_frame_callback = callback;
}

/**
 * @brief 接收一个 UDP 数据报：校验入参、拷贝进池化缓冲后入队，不做任何解析。
 * @param data 数据报首地址（接收协程的复用缓冲，仅本次调用有效）。
 * @param size 数据报长度（字节）。
 * @return 无。所有失败路径只递增计数并返回，不抛异常，避免拖垮 IO 线程。
 * @note 本函数跑在 IO 线程，必须保持短小：唯一的重活是一次 memcpy。
 */
void VideoShardsManager::on_receive_shard(const uint8_t *data, const size_t size) {
    if (data == nullptr || size == 0) {
        perf::AddVideoCounter(VideoCounter::BadPackets);
        return;
    }
    const auto started_at = std::chrono::steady_clock::now();
    perf::AddVideoCounter(VideoCounter::Packets);
    perf::AddVideoCounter(VideoCounter::Bytes, size);

    QueuedPacket packet = AcquirePacketBuffer(size);
    if (packet.data == nullptr) [[unlikely]] {
        perf::AddVideoCounter(VideoCounter::BadPackets);
        SPDLOG_ERROR("视频分片缓冲分配失败 bytes={}", size);
        perf::RecordPacketHandle(std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - started_at)
                                         .count());
        return;
    }
    std::memcpy(packet.data, data, size);
    packet_queue.emplace(packet);
    perf::RecordPacketHandle(std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - started_at)
                                     .count());
}

/**
 * @brief 从池中取得一块至少 size 字节的缓冲。
 * @param size 本包实际长度。
 * @return QueuedPacket：data=nullptr 表示分配失败，调用方必须丢弃该包；
 *         pooled 表示归还方式（回池 or delete[]）。
 * @note 固定块（2KB）覆盖绝大多数 UDP 包，命不中时才新分配，仍标记 pooled 以便后续回池；
 *       大包走普通 new[]，避免把小包池撑大。池本身由 packet_pool_mutex 保护，
 *       因为 IO 线程与解码线程可能同时取/还。
 */
QueuedPacket VideoShardsManager::AcquirePacketBuffer(const size_t size) {
    if (size <= kPacketPoolBlockSize) {
        {
            std::lock_guard<std::mutex> lock(packet_pool_mutex);
            if (!packet_pool.empty()) {
                std::unique_ptr<uint8_t[]> block = std::move(packet_pool.back());
                packet_pool.pop_back();
                perf::AddVideoCounter(VideoCounter::PoolHits);
                return QueuedPacket{block.release(), size, true};
            }
        }
        try {
            std::unique_ptr<uint8_t[]> block(new uint8_t[kPacketPoolBlockSize]);
            perf::AddVideoCounter(VideoCounter::PoolMisses);
            return QueuedPacket{block.release(), size, true};
        } catch (const std::bad_alloc &) {
            return {};
        }
    }
    try {
        std::unique_ptr<uint8_t[]> block(new uint8_t[size]);
        perf::AddVideoCounter(VideoCounter::LargePacketAllocations);
        return QueuedPacket{block.release(), size, false};
    } catch (const std::bad_alloc &) {
        return {};
    }
}

/**
 * @brief 归还一个分片缓冲（池化回池、大包 delete[]），并把 packet 复位为空。
 * @param packet 待归还缓冲；data 为空时直接返回，重复调用安全。
 * @note 池容量上限 kPacketPoolMaxBlocks，超过上限的块就地释放，防止峰值后长期占内存。
 */
void VideoShardsManager::ReleasePacketBuffer(QueuedPacket &packet) {
    if (packet.data == nullptr) {
        return;
    }
    if (packet.pooled) {
        std::unique_ptr<uint8_t[]> block(packet.data);
        {
            std::lock_guard<std::mutex> lock(packet_pool_mutex);
            if (packet_pool.size() < kPacketPoolMaxBlocks) {
                packet_pool.push_back(std::move(block));
            }
        }
    } else {
        delete[] packet.data;
    }
    packet = QueuedPacket{};
}

/**
 * @brief 从队列取出一个数据报并推进重组状态机（解码线程调用）。
 * @return false 仅在收到 wake() 的停止哨兵时返回；其余情况（含坏包、重复片、
 *         未凑齐、凑齐后可回调）均返回 true，调用方据此决定是否继续循环。
 * @note 无包时在 wait_dequeue 上阻塞，因此 wake() 是唯一的解除阻塞手段。
 * @note 所有异常路径都会先归还缓冲再返回；pending_frames 里保留的缓冲由
 *       discard_old_frames / reset_frame_shards 负责回收。
 */
bool VideoShardsManager::handle_once() {
    // 解码跟不上时队列会无限增长并把画面延迟越拖越大：超过高水位就一次性丢到低水位，
    // 用“跳帧”换“实时”，比让用户看到几秒前的画面更合理。
    if (packet_queue.size_approx() >= kPacketBacklogHigh) {
        std::size_t trimmed_count = 0;
        QueuedPacket stale_packet;
        while (packet_queue.size_approx() > kPacketBacklogTrim &&
               packet_queue.try_dequeue(stale_packet)) {
            ReleasePacketBuffer(stale_packet);
            ++trimmed_count;
        }
        if (trimmed_count > 0) {
            perf::AddVideoCounter(VideoCounter::QueueDroppedPackets, trimmed_count);
            SPDLOG_WARN("UDP 视频分片队列堆积，已丢弃旧 {} 个分片", trimmed_count);
        }
    }

    QueuedPacket packet;
    packet_queue.wait_dequeue(packet);
    if (packet.data == nullptr) return false;

    const uint8_t *data = packet.data;
    const size_t size = packet.size;
    if (size <= kUdpHeaderBytes) [[unlikely]] {
        perf::AddVideoCounter(VideoCounter::BadPackets);
        SPDLOG_WARN("收到无效视频分片 bytes={}", size);
        ReleasePacketBuffer(packet);
        return true;
    }

    // 报文字段一律按大端解析。注意：这里直接对网络缓冲做 reinterpret_cast 读多字节字段，
    // 依赖 x86 等允许非对齐访问的平台；换到对齐敏感架构需改为 memcpy 逐字段拷贝。
    const uint16_t raw_frame_id = ntohs(*reinterpret_cast<const uint16_t *>(data));
    const uint16_t shard_id = ntohs(*reinterpret_cast<const uint16_t *>(data + 2));
    const uint32_t frame_bytes = ntohl(*reinterpret_cast<const uint32_t *>(data + 4));
    // 帧长来自网络，先做区间校验再谈重组：0 或超过上限（64MiB）都直接判坏包，
    // 避免被伪造的巨大长度拖进无意义的长时间等待与内存占用。
    if (frame_bytes == 0 || frame_bytes > max_frame_bytes) [[unlikely]] {
        perf::AddVideoCounter(VideoCounter::BadPackets);
        SPDLOG_WARN("视频帧总长度非法 frame_id={} bytes={}", raw_frame_id, frame_bytes);
        ReleasePacketBuffer(packet);
        return true;
    }

    // 以“最近前进的帧号”为基准归一化 16 位回绕；旧帧只允许落在当前窗口内。
    if (!is_current_frame_id_valid) {
        is_current_frame_id_valid = true;
        max_frame_id = raw_frame_id;
        fixed_frame_id_start = 0;
    }
    uint32_t fixed_frame_id = fixed_frame_id_start + raw_frame_id;
    // 回绕识别：raw 落在小值区、且按当前基准算出的 fixed 明显落后于水位（差 100 以上），
    // 说明 16 位计数器刚从 65535 翻到 0，于是把基准整体前移一个 65536 周期。
    if (fixed_frame_id + 100 < max_frame_id && raw_frame_id < cache_frame_size) {
        fixed_frame_id_start = max_frame_id + 1 - raw_frame_id;
        fixed_frame_id = fixed_frame_id_start + raw_frame_id;
        SPDLOG_INFO("视频帧ID发生回绕 raw_frame_id={} fixed_frame_id={}", raw_frame_id, fixed_frame_id);
    }
    if (fixed_frame_id + static_cast<uint32_t>(cache_frame_size) < max_frame_id) {
        // 倒退超过一个窗口：视为编码器重启，丢弃旧缓存但不把主动 reset 算作放弃。
        reset_stream_state(false);
        is_current_frame_id_valid = true;
        max_frame_id = raw_frame_id;
        fixed_frame_id_start = 0;
        fixed_frame_id = raw_frame_id;
        perf::AddVideoCounter(VideoCounter::DecoderResets);
        SPDLOG_WARN("视频流序号大幅倒退，已重置重组窗口 frame_id={}", raw_frame_id);
    }
    // 水位只前进不后退：迟到的旧帧号不会把窗口拉回去，否则会反复丢弃已累计的分片。
    max_frame_id = std::max(max_frame_id, fixed_frame_id);

    // 丢弃早已滑出窗口的过期分片。
    if (fixed_frame_id + static_cast<uint32_t>(cache_frame_size) < max_frame_id) {
        ReleasePacketBuffer(packet);
        return true;
    }

    discard_old_frames(fixed_frame_id);

    auto [it, inserted] = pending_frames.try_emplace(fixed_frame_id);
    auto &frame = it->second;
    if (inserted) {
        frame.is_valid = true;
        frame.frame_id = fixed_frame_id;
        frame.frame_bytes = frame_bytes;
    } else if (frame.frame_bytes != frame_bytes) {
        // 同一帧号出现不同声明长度：帧号复用或数据损坏，继续拼接只会得到错位的 AU。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        SPDLOG_WARN("同一视频帧声明长度变化 frame_id={} old={} new={}",
                    fixed_frame_id, frame.frame_bytes, frame_bytes);
        ReleasePacketBuffer(packet);
        return true;
    }

    // 重复分片只计数并丢弃：保留先到的内容，避免后到的同号片覆盖已累计的字节数。
    if (frame.shards.contains(shard_id)) {
        perf::AddVideoCounter(VideoCounter::DuplicateShards);
        ReleasePacketBuffer(packet);
        return true;
    }

    const uint32_t payload_bytes = static_cast<uint32_t>(size - kUdpHeaderBytes);
    // 先做上界检查再累加：声明总长是不可信输入，若累计值超出说明分片数量与长度矛盾。
    if (frame.collected_frame_bytes > frame.frame_bytes ||
        payload_bytes > frame.frame_bytes - frame.collected_frame_bytes) {
        perf::AddVideoCounter(VideoCounter::BadPackets);
        ReleasePacketBuffer(packet);
        return true;
    }

    frame.collected_frame_bytes += payload_bytes;
    frame.shards.emplace(shard_id, packet);

    if (frame.collected_frame_bytes < frame.frame_bytes) {
        return true;
    }

    // 字节数达到声明值后仍要求 shard_id 从 0 连续，防止重复/错位片拼成损坏 AU。
    bool complete = frame.collected_frame_bytes == frame.frame_bytes;
    uint32_t expected_shard = 0;
    for (const auto &[id, shard] : frame.shards) {
        if (id != expected_shard) {
            complete = false;
            break;
        }
        ++expected_shard;
    }
    if (!complete) {
        // 长度已够但分片 ID 异常：不再保留，等待后续新帧冲刷，避免永久占槽。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 包含当前 data，统一由分片映射释放。
        reset_frame_shards(frame);
        pending_frames.erase(it);
        return true;
    }

    const auto completed_at = Clock::now();
    if (last_complete_frame_id.has_value() && fixed_frame_id > *last_complete_frame_id) {
        if (*last_complete_frame_id + 1 != fixed_frame_id) {
            const uint64_t gap = static_cast<uint64_t>(fixed_frame_id) -
                                 *last_complete_frame_id - 1;
            perf::AddVideoCounter(VideoCounter::FrameGaps, gap);
            SPDLOG_WARN("视频帧缺口 {} -> {}，缺少 {} 帧",
                        *last_complete_frame_id, fixed_frame_id, gap);
        }
        last_complete_frame_id = fixed_frame_id;
    } else if (!last_complete_frame_id.has_value()) {
        last_complete_frame_id = fixed_frame_id;
    }
    // 迟到的更小帧号只参与重组，不做无符号缺口下溢，也不回退完整帧水位。
    perf::AddVideoCounter(VideoCounter::CompleteFrames);

    // 按分片号有序拼接（map 的 key 保证 0..N 顺序），逐片剥掉 8 字节报文头。
    full_frame.clear();
    full_frame.reserve(frame.frame_bytes);
    for (const auto &[id, shard] : frame.shards) {
        (void)id;
        full_frame.insert(full_frame.end(), shard.data + kUdpHeaderBytes,
                           shard.data + shard.size);
    }

    // timed 回调优先：下游需要用重组完成时刻计算帧龄；两者都未设置时该帧只能丢弃。
    if (timed_frame_callback) {
        timed_frame_callback(full_frame, completed_at);
    } else if (frame_callback) {
        frame_callback(full_frame);
    }

    reset_frame_shards(frame);
    pending_frames.erase(fixed_frame_id);
    return true;
}

/**
 * @brief 丢弃已滑出重组窗口的未完成帧（key + cache_frame_size <= 新水位）。
 * @param newest_frame_id 当前已确认的最新归一化帧号。
 * @note 这些帧是被动丢失的（后续分片不会再到达），因此计入 AbandonedFrames；
 *       与 reset() 的主动清理区分开，避免把 codec 切换算成链路问题。
 */
void VideoShardsManager::discard_old_frames(const uint32_t newest_frame_id) {
    for (auto it = pending_frames.begin(); it != pending_frames.end();) {
        if (it->first + static_cast<uint32_t>(cache_frame_size) <= newest_frame_id) {
            perf::AddVideoCounter(VideoCounter::AbandonedFrames);
            reset_frame_shards(it->second);
            it = pending_frames.erase(it);
        } else {
            ++it;
        }
    }
}

/**
 * @brief 向队列投递一个空哨兵，用于唤醒阻塞在 wait_dequeue 上的解码线程。
 * @note 线程安全（无锁队列）；多余的哨兵只会让 handle_once 提前返回 false，
 *       因此必须在置停止标志之后再调用，否则解码线程会提前退出。
 */
void VideoShardsManager::wake() {
    packet_queue.emplace(QueuedPacket{nullptr, 0, false});
}

/**
 * @brief 清空重组状态与待处理数据报（codec 切换、序号大幅倒退时调用）。
 * @note 不递增 AbandonedFrames：主动重置是设计内行为，计入会让链路丢帧指标失真。
 * @note 与 handle_once 同线程调用（解码线程），因此无需与队列消费互斥。
 */
void VideoShardsManager::reset() {
    reset_stream_state(false);
    drain_packet_queue();
}

/**
 * @brief 内部统一的清空实现：归还未完成帧的全部分片并复位帧号归一化状态。
 * @param count_abandoned true 表示调用方认为这些帧属被动丢失（计入统计）。
 */
void VideoShardsManager::reset_stream_state(const bool count_abandoned) {
    for (auto &[id, frame] : pending_frames) {
        (void)id;
        if (count_abandoned && frame.collected_frame_bytes > 0) {
            perf::AddVideoCounter(VideoCounter::AbandonedFrames);
        }
        reset_frame_shards(frame);
    }
    pending_frames.clear();
    fixed_frame_id_start = 0;
    max_frame_id = 0;
    is_current_frame_id_valid = false;
    // 保留 last_complete_frame_id：序号重置只清空分片，不应把回绕后的首帧误算成 127 个缺口。
    full_frame.clear();
}

// 排空队列中的残余数据报并归还缓冲；不处理内容，用于重置与析构路径。
void VideoShardsManager::drain_packet_queue() {
    QueuedPacket packet;
    while (packet_queue.try_dequeue(packet)) {
        ReleasePacketBuffer(packet);
    }
}

// 归还该帧所有已收分片的缓冲，再整体复位为默认值（shards 清空、字节计数归零）。
void VideoShardsManager::reset_frame_shards(FrameShards &frame_shards) {
    for (auto &item : frame_shards.shards | std::views::values) {
        ReleasePacketBuffer(item);
    }
    frame_shards = FrameShards{};
}

}  // namespace RoboGo::video
