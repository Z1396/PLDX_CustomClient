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
constexpr std::size_t kUdpHeaderBytes = 8;
constexpr std::size_t kPacketBacklogTrim = 256;
constexpr std::size_t kPacketBacklogHigh = 512;
}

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

bool VideoShardsManager::handle_once() {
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

    const uint16_t raw_frame_id = ntohs(*reinterpret_cast<const uint16_t *>(data));
    const uint16_t shard_id = ntohs(*reinterpret_cast<const uint16_t *>(data + 2));
    const uint32_t frame_bytes = ntohl(*reinterpret_cast<const uint32_t *>(data + 4));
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
        perf::AddVideoCounter(VideoCounter::BadPackets);
        SPDLOG_WARN("同一视频帧声明长度变化 frame_id={} old={} new={}",
                    fixed_frame_id, frame.frame_bytes, frame_bytes);
        ReleasePacketBuffer(packet);
        return true;
    }

    if (frame.shards.contains(shard_id)) {
        perf::AddVideoCounter(VideoCounter::DuplicateShards);
        ReleasePacketBuffer(packet);
        return true;
    }

    const uint32_t payload_bytes = static_cast<uint32_t>(size - kUdpHeaderBytes);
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

    full_frame.clear();
    full_frame.reserve(frame.frame_bytes);
    for (const auto &[id, shard] : frame.shards) {
        (void)id;
        full_frame.insert(full_frame.end(), shard.data + kUdpHeaderBytes,
                           shard.data + shard.size);
    }

    if (timed_frame_callback) {
        timed_frame_callback(full_frame, completed_at);
    } else if (frame_callback) {
        frame_callback(full_frame);
    }

    reset_frame_shards(frame);
    pending_frames.erase(fixed_frame_id);
    return true;
}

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

void VideoShardsManager::wake() {
    packet_queue.emplace(QueuedPacket{nullptr, 0, false});
}

void VideoShardsManager::reset() {
    reset_stream_state(false);
    drain_packet_queue();
}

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

void VideoShardsManager::drain_packet_queue() {
    QueuedPacket packet;
    while (packet_queue.try_dequeue(packet)) {
        ReleasePacketBuffer(packet);
    }
}

void VideoShardsManager::reset_frame_shards(FrameShards &frame_shards) {
    for (auto &item : frame_shards.shards | std::views::values) {
        ReleasePacketBuffer(item);
    }
    frame_shards = FrameShards{};
}

}  // namespace RoboGo::video
