// video_shards_manager.cpp：UDP 分片缓冲池、16 位帧号归一化与完整 AU 重组。
//
// 线程边界：on_receive_shard 在 IO 线程只做拷贝入队；handle_once 在解码线程消费队列，
// 维护 pending_frames/回绕状态并同步回调下游，因此重组逻辑无需加锁。
// 资源生命周期：每个分片缓冲要么在队列里、要么在 pending_frames 里，两条路径都必须在
// 丢弃时走 ReleasePacketBuffer，否则池会逐步耗尽，最终退化为每包新分配。
// std::views::values：遍历 FrameShards::shards 的 QueuedPacket 值。
#include <ranges>
// ntohs/ntohl：把网络字节序的帧号、分片号和帧长转为主机字节序。
#include <arpa/inet.h>
// FFmpeg C 接口按 C 链接引入；本文件不调用编解码函数。
extern "C" {
// AVCodec 等视频基础声明。
#include <libavcodec/avcodec.h>
// FFmpeg 错误码声明。
#include <libavutil/error.h>
// 图像尺寸工具声明。
#include <libavutil/imgutils.h>
// FFmpeg 内存工具声明。
#include <libavutil/mem.h>
// 像素转换接口声明。
#include <libswscale/swscale.h>
}

// 本类声明、QueuedPacket/FrameShards 及常量接口。
#include "video_shards_manager.hpp"
// 收包、坏包、重复片、缺帧、池命中和队列丢弃等性能计数。
#include "app/perf_stats.hpp"
// 视频模块命名空间。
namespace RoboGo::video {
// 性能统计命名空间别名。
namespace perf = RoboGo::app::perf;

// 匿名命名空间：仅本翻译单元使用的 UDP 头长度和队列积压治理阈值。
namespace {
// 线上固定 8 字节报文头（大端）：u16 frame_id | u16 shard_id | u32 frame_bytes。
constexpr std::size_t kUdpHeaderBytes = 8;
// 队列积压治理的目标低水位：一次丢弃到近似深度不高于 256，避免解码延迟持续累积。
constexpr std::size_t kPacketBacklogTrim = 256;
// 队列积压治理的触发高水位：近似深度达到 512 时开始丢旧包。
constexpr std::size_t kPacketBacklogHigh = 512;
}

// 析构即做一次彻底清理：先归还未完成帧的分片，再排空队列；不以“放弃帧”计数，
// 因为进程退出时的残留不代表链路质量问题。
VideoShardsManager::~VideoShardsManager() {
    // 清空 map 中每个未完成帧持有的分片；false 表示析构残留不计入 AbandonedFrames。
    reset_stream_state(false);
    // 再释放已入队但尚未消费的数据报，避免队列中的所有权随析构丢失。
    drain_packet_queue();
}

/**
 * @brief 设置完整 AU 的无时间戳回调。
 * @param callback 下游帧处理函数；应在启动解码线程前设置。
 * @note 与 timed 回调同时存在时，timed 优先；回调在解码线程同步执行。
 */
void VideoShardsManager::set_frame_callback(const FrameCallback &callback) {
    // 保存普通回调；与 timed 回调同时设置时，handle_once 优先调用 timed。
    frame_callback = callback;
}

/**
 * @brief 设置携带重组完成时刻的完整 AU 回调。
 * @param callback 下游帧处理函数；应在启动解码线程前设置。
 * @note 回调收到的 frame 引用只在本次调用期间有效。
 */
void VideoShardsManager::set_timed_frame_callback(const TimedFrameCallback &callback) {
    // 保存带重组时刻的回调；VideoStreamManager 在启动解码线程前完成设置。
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
    // 空地址或零长度数据报无法携带 8 字节分片头，直接判坏包。
    if (data == nullptr || size == 0) {
        // 累计坏包后返回；此处没有需要释放的缓冲。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 空指针或零长度数据报没有独立缓冲，直接结束 IO 侧处理。
        return;
    }
    // 记录 IO 侧处理起点，包含缓冲获取、拷贝和入队耗时。
    const auto started_at = std::chrono::steady_clock::now();
    // 每收到一个非空数据报累计 Packets（后续长度/字段校验失败仍保留收包计数）。
    perf::AddVideoCounter(VideoCounter::Packets);
    // 按数据报线上长度累计 Bytes，包含 UDP 分片协议头。
    perf::AddVideoCounter(VideoCounter::Bytes, size);

    // 从池或堆分配独立缓冲；IO 线程不解析报文，也不访问 pending_frames。
    QueuedPacket packet = AcquirePacketBuffer(size);
    // data=nullptr 只可能是分配失败（空输入已在前面过滤）。
    if (packet.data == nullptr) [[unlikely]] {
        // 分配失败按坏包计数并记录错误，不让异常穿出接收回调。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 分配失败只记录长度，不解引用空指针，也不向接收协程抛异常。
        SPDLOG_ERROR("视频分片缓冲分配失败 bytes={}", size);
        // 提前返回前仍上报本次处理耗时。
        perf::RecordPacketHandle(std::chrono::duration<double, std::milli>(
                                         // 日志参数续行：耗时计数。
                                         std::chrono::steady_clock::now() - started_at)
                                         // 日志参数续行：耗时整数部分。
                                         .count());
        // 分配失败的数据包不入队，IO 回调到此结束。
        return;
    }
    // 从接收协程的复用缓冲复制整个数据报（含协议头），之后原缓冲可安全复用。
    std::memcpy(packet.data, data, size);
    // 入队并转移 packet 中的指针；moodycamel 会构造队列元素，局部 packet 不再释放。
    // 这里依赖 QueuedPacket 的朴素复制：入队后不能再对局部 packet 调 Release。
    packet_queue.emplace(packet);
    // 上报成功路径的 IO 处理耗时。
    perf::RecordPacketHandle(std::chrono::duration<double, std::milli>(
                                     // 日志参数续行：耗时计数。
                                     std::chrono::steady_clock::now() - started_at)
                                     // 日志参数续行：耗时整数部分。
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
    // 不超过固定块大小的数据报优先走 2048 字节池化路径。
    if (size <= kPacketPoolBlockSize) {
        // 单独作用域限定互斥锁，分配新块时不持有 packet_pool_mutex。
        {
            // IO 线程取块与解码线程还块都在这把锁下进行。
            std::lock_guard<std::mutex> lock(packet_pool_mutex);
            // 空闲池非空时直接复用最后一块。
            if (!packet_pool.empty()) {
                // 把 unique_ptr 移出 vector，随后 pop 掉已空的尾部元素。
                std::unique_ptr<uint8_t[]> block = std::move(packet_pool.back());
                // 移除已经为空的 unique_ptr 槽位，保持池大小与实际空闲块一致。
                packet_pool.pop_back();
                // 累计池命中。
                perf::AddVideoCounter(VideoCounter::PoolHits);
                // release 把所有权交给返回的裸指针；size 是有效长度，pooled=true。
                return QueuedPacket{block.release(), size, true};
            }
        }
        // 池为空时在锁外分配，避免 new 的耗时阻塞其他线程归还缓冲。
        try {
            // 池为空：分配完整固定块，而不是只分配 size，以便后续复用于其他小包。
            std::unique_ptr<uint8_t[]> block(new uint8_t[kPacketPoolBlockSize]);
            // 累计池未命中（本次新建块）。
            perf::AddVideoCounter(VideoCounter::PoolMisses);
            // 移交所有权并标记为可回池。
            return QueuedPacket{block.release(), size, true};
        // 仅捕获固定块分配的 bad_alloc。
        } catch (const std::bad_alloc &) {
            // 固定块分配失败：返回空 QueuedPacket，不向 IO 线程抛出异常。
            // 仅处理 new 的 bad_alloc；返回空包，由调用方按分配失败丢弃。
            return {};
        }
    }
    // 大于 2048 的数据报按实际长度单独分配，不进入固定块池。
    try {
        // 分配 size 字节；packet.size 与分配长度一致，pooled=false。
        std::unique_ptr<uint8_t[]> block(new uint8_t[size]);
        // 累计大包分配次数。
        perf::AddVideoCounter(VideoCounter::LargePacketAllocations);
        // 移交所有权，释放时走 delete[] 而非回池。
        return QueuedPacket{block.release(), size, false};
    // 大包分配同样只把 bad_alloc 转换为空缓冲描述。
    } catch (const std::bad_alloc &) {
        // 大包 new[] 失败时返回空描述，调用方按坏包/分配失败处理。
        // 大包分配失败同样返回空描述，不向 IO 线程抛异常。
        return {};
    }
}

/**
 * @brief 归还一个分片缓冲（池化回池、大包 delete[]），并把 packet 复位为空。
 * @param packet 待归还缓冲；data 为空时直接返回，重复调用安全。
 * @note 池容量上限 kPacketPoolMaxBlocks，超过上限的块就地释放，防止峰值后长期占内存。
 */
void VideoShardsManager::ReleasePacketBuffer(QueuedPacket &packet) {
    // 空哨兵、分配失败或已经释放过的描述直接返回，保证重复调用安全。
    if (packet.data == nullptr) {
        // 空哨兵或已释放描述没有所有权可归还，直接安全返回。
        return;
    }
    // 池化块需要尝试回收；非池化大包直接释放。
    if (packet.pooled) {
        // 先用 unique_ptr 接管裸指针：若块不回池，离开作用域时会自动 delete[]。
        std::unique_ptr<uint8_t[]> block(packet.data);
        {
            // 与其他取/还块操作互斥。
            std::lock_guard<std::mutex> lock(packet_pool_mutex);
            // 仅在池低于容量上限时保留；超出上限则让 block 在锁外析构释放。
            if (packet_pool.size() < kPacketPoolMaxBlocks) {
                // 移入 vector；成功后所有权由 packet_pool 持有。
                packet_pool.push_back(std::move(block));
            }
        }
    // pooled=false 的数据报进入大包释放分支。
    } else {
        // 非池化大包不进入固定块池，直接释放其 new[] 内存。
        // 大包由 new uint8_t[size] 分配，必须使用匹配的 delete[]。
        delete[] packet.data;
    }
    // 复位 data/size/pooled，防止同一描述被再次释放或误当成有效数据。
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
    // 只在取包前检查近似队列深度；达到高水位才执行积压丢弃。
    if (packet_queue.size_approx() >= kPacketBacklogHigh) {
        // 本轮实际丢弃的数据报数量。
        std::size_t trimmed_count = 0;
        // 复用同一个描述接收 try_dequeue 取出的旧包。
        QueuedPacket stale_packet;
        // 目标是把近似深度降到 256；同时必须实际出队成功，避免空队列时陷入循环。
        while (packet_queue.size_approx() > kPacketBacklogTrim &&
               // 循环条件续行：尝试取出过期分片。
               packet_queue.try_dequeue(stale_packet)) {
            // 释放被丢弃数据报的缓冲，防止池块随积压丢弃而泄漏。
            ReleasePacketBuffer(stale_packet);
            // 累计本次丢弃数量。
            ++trimmed_count;
        }
        // 只有确实丢了包才计数和告警，避免空转刷日志。
        if (trimmed_count > 0) {
            // 按实际释放数量累计 QueueDroppedPackets。
            perf::AddVideoCounter(VideoCounter::QueueDroppedPackets, trimmed_count);
            // 记录跳帧保实时行为；这里丢弃的是队列中较早的数据报。
            SPDLOG_WARN("UDP 视频分片队列堆积，已丢弃旧 {} 个分片", trimmed_count);
        }
    }

    // 接收下一个数据报；队列为空时阻塞，直到 IO 线程入队或 wake() 投递哨兵。
    QueuedPacket packet;
    // 阻塞等待并移动构造队首元素；返回后 packet 持有该数据报缓冲所有权。
    packet_queue.wait_dequeue(packet);
    // 空指针是 wake() 的停止标志，不是普通坏包；返回 false 让解码线程退出循环。
    if (packet.data == nullptr) return false;

    // 保存数据指针和有效长度，后续解析与释放都围绕当前 packet。
    const uint8_t *data = packet.data;
    // size 包含 8 字节 UDP 分片头，不是 AU payload 长度。
    const size_t size = packet.size;
    // 必须严格大于 8 字节：等于 8 只有头而没有任何 AU payload，无法构成有效分片。
    if (size <= kUdpHeaderBytes) [[unlikely]] {
        // 累计坏包并记录长度。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 警告只有长度而没有有效分片头，提示发送端或协议版本不匹配。
        SPDLOG_WARN("收到无效视频分片 bytes={}", size);
        // 归还当前数据报后继续等待下一包。
        ReleasePacketBuffer(packet);
        // 坏包已处理完毕，handle_once 的调用方可以继续消费队列。
        return true;
    }

    // 报文字段一律按大端解析。注意：这里直接对网络缓冲做 reinterpret_cast 读多字节字段，
    // 依赖 x86 等允许非对齐访问的平台；换到对齐敏感架构需改为 memcpy 逐字段拷贝。
    // bytes[0..1]：16 位线上帧号，尚未做回绕归一化。
    const uint16_t raw_frame_id = ntohs(*reinterpret_cast<const uint16_t *>(data));
    // bytes[2..3]：帧内分片序号，map 按它排序并检查连续性。
    const uint16_t shard_id = ntohs(*reinterpret_cast<const uint16_t *>(data + 2));
    // bytes[4..7]：完整 AU 的声明字节数，不包含每个 UDP 数据报的 8 字节头。
    const uint32_t frame_bytes = ntohl(*reinterpret_cast<const uint32_t *>(data + 4));
    // 帧长来自网络，先做区间校验再谈重组：0 或超过上限（64MiB）都直接判坏包，
    // 避免被伪造的巨大长度拖进无意义的长时间等待与内存占用。
    if (frame_bytes == 0 || frame_bytes > max_frame_bytes) [[unlikely]] {
        // 累计坏包、记录原始帧号和非法长度。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 告警保留原始 16 位帧号和声明长度，避免在归一化前误导排查。
        SPDLOG_WARN("视频帧总长度非法 frame_id={} bytes={}", raw_frame_id, frame_bytes);
        // 丢弃并释放当前数据报。
        ReleasePacketBuffer(packet);
        // 继续处理后续数据报。
        return true;
    }

    // 以“最近前进的帧号”为基准归一化 16 位回绕；旧帧只允许落在当前窗口内。
    if (!is_current_frame_id_valid) {
        // 首个有效包建立窗口：原始帧号直接作为当前最大值，周期基准为 0。
        is_current_frame_id_valid = true;
        // 首个包的原始帧号作为初始水位。
        max_frame_id = raw_frame_id;
        // 初始周期基准为 0，即暂不叠加 65536 的整数倍。
        fixed_frame_id_start = 0;
    }
    // 默认按当前周期基准展开 16 位原始帧号；发生回绕时再调整基准。
    uint32_t fixed_frame_id = fixed_frame_id_start + raw_frame_id;
    // 回绕识别：raw 落在小值区、且按当前基准算出的 fixed 明显落后于水位（差 100 以上），
    // 说明 16 位计数器刚从 65535 翻到 0，于是把基准整体前移一个 65536 周期。
    if (fixed_frame_id + 100 < max_frame_id && raw_frame_id < cache_frame_size) {
        // 以当前水位 +1 对应回绕后的新帧，反推使 raw 接续在其后的新基准。
        // 注意：这里使用 max_frame_id 而不是固定加 65536，因此也覆盖窗口内检测到的周期跃迁。
        fixed_frame_id_start = max_frame_id + 1 - raw_frame_id;
        // 用新基准重新计算当前包的归一化帧号。
        fixed_frame_id = fixed_frame_id_start + raw_frame_id;
        // 记录回绕前后的 ID，便于分析缺帧与重置。
        SPDLOG_INFO("视频帧ID发生回绕 raw_frame_id={} fixed_frame_id={}", raw_frame_id, fixed_frame_id);
    }
    // 若当前帧仍比水位落后超过 20，视为序号大幅倒退或编码器重启，而不是普通迟到包。
    if (fixed_frame_id + static_cast<uint32_t>(cache_frame_size) < max_frame_id) {
        // 倒退超过一个窗口：视为编码器重启，丢弃旧缓存但不把主动 reset 算作放弃。
        reset_stream_state(false);
        // reset_stream_state 会使窗口无效，这里立即用当前 raw 重建基准。
        is_current_frame_id_valid = true;
        // 以导致重置的包建立新水位，不沿用旧流的最大帧号。
        max_frame_id = raw_frame_id;
        // 新流重新从周期 0 基准开始归一化。
        fixed_frame_id_start = 0;
        // 当前包直接使用原始帧号，避免重置后仍引用旧基准。
        fixed_frame_id = raw_frame_id;
        // 计入解码器/重组窗口重置事件。
        perf::AddVideoCounter(VideoCounter::DecoderResets);
        // 记录大幅倒退后的原始帧号。
        SPDLOG_WARN("视频流序号大幅倒退，已重置重组窗口 frame_id={}", raw_frame_id);
    }
    // 水位只前进不后退：迟到的旧帧号不会把窗口拉回去，否则会反复丢弃已累计的分片。
    max_frame_id = std::max(max_frame_id, fixed_frame_id);

    // 大幅倒退处理后再次检查：普通旧帧若已滑出当前窗口，直接丢弃，不创建/恢复 pending 状态。
    if (fixed_frame_id + static_cast<uint32_t>(cache_frame_size) < max_frame_id) {
        // 当前 packet 尚未交给 frame.shards，必须在这里独立释放。
        ReleasePacketBuffer(packet);
        // 继续处理下一个数据报。
        return true;
    }

    // 以当前帧号为基准清理更旧的未完成帧；其缓冲会归还并计入放弃统计。
    discard_old_frames(fixed_frame_id);

    // 查找或创建该帧的重组状态；inserted 区分首片与后续分片。
    auto [it, inserted] = pending_frames.try_emplace(fixed_frame_id);
    // 引用 map 中的帧对象；后续 erase(it) 前该引用有效。
    auto &frame = it->second;
    // 首片初始化帧级不变量。
    if (inserted) {
        // 标记结构有效。
        frame.is_valid = true;
        // 保存归一化帧号。
        frame.frame_id = fixed_frame_id;
        // 固化该帧声明的 AU 总长度，后续分片必须一致。
        frame.frame_bytes = frame_bytes;
    // 已存在的帧收到不同总长度，无法确定哪一个声明正确。
    } else if (frame.frame_bytes != frame_bytes) {
        // 同一帧号出现不同声明长度：帧号复用或数据损坏，继续拼接只会得到错位的 AU。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 同时打印新旧长度，便于确认是否为帧号复用或发送端组帧错误。
        SPDLOG_WARN("同一视频帧声明长度变化 frame_id={} old={} new={}",
                    // 日志参数续行：固定帧号、帧字节数与统计值。
                    fixed_frame_id, frame.frame_bytes, frame_bytes);
        // 只拒绝当前冲突分片，保留原帧已有数据，等待其他分片或窗口淘汰。
        ReleasePacketBuffer(packet);
        // 当前包已丢弃，继续处理后续数据报。
        return true;
    }

    // 重复分片只计数并丢弃：保留先到的内容，避免后到的同号片覆盖已累计的字节数。
    if (frame.shards.contains(shard_id)) {
        // 累计重复分片。
        perf::AddVideoCounter(VideoCounter::DuplicateShards);
        // 当前 packet 未插入 map，需单独归还。
        ReleasePacketBuffer(packet);
        // 重复片不改变已收集字节数，继续等待缺失分片。
        return true;
    }

    // 当前 UDP 数据报携带的 AU payload 长度：总长度减去 8 字节固定头。
    const uint32_t payload_bytes = static_cast<uint32_t>(size - kUdpHeaderBytes);
    // 先做上界检查再累加：声明总长是不可信输入，若累计值超出说明分片数量与长度矛盾。
    // 第一个条件防御已累计值异常；第二个条件用减法避免 payload 与 collected 直接相加溢出。
    if (frame.collected_frame_bytes > frame.frame_bytes ||
        // 条件续行：有效载荷超过剩余可写字节。
        payload_bytes > frame.frame_bytes - frame.collected_frame_bytes) {
        // 累计坏包并释放当前超限分片；已有分片仍保留给后续合法包。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 只归还当前被拒绝的数据报，不释放 frame 中此前已接收的分片。
        ReleasePacketBuffer(packet);
        // 继续处理后续分片或新帧。
        return true;
    }

    // 检查通过后才增加累计 payload 字节数。
    frame.collected_frame_bytes += payload_bytes;
    // 以 shard_id 为 key 保存整个数据报（含头），并把 packet 的所有权转入 map。
    frame.shards.emplace(shard_id, packet);

    // 累计字节不足声明长度：继续等待后续分片，不触发回调。
    if (frame.collected_frame_bytes < frame.frame_bytes) {
        // 当前包已存入 frame.shards，函数返回时不能再次释放 packet。
        return true;
    }

    // 字节数达到声明值后仍要求 shard_id 从 0 连续，防止重复/错位片拼成损坏 AU。
    // 若超过声明长度，前面的上界检查已拒绝，因此这里主要确认恰好相等。
    bool complete = frame.collected_frame_bytes == frame.frame_bytes;
    // 期望的下一个分片号从 0 开始。
    uint32_t expected_shard = 0;
    // map 按 shard_id 升序遍历；只检查 key 连续，不依赖 UDP 到达顺序。
    for (const auto &[id, shard] : frame.shards) {
        // 出现跳号（或异常起始号）说明仍缺片，即使字节总数因异常包达到长度也不能交付。
        if (id != expected_shard) {
            // 分片序列存在空洞或乱序缺片，即使总字节数足够也不能交付。
            complete = false;
            // 不再继续检查，后续统一放弃该帧。
            break;
        }
        // 序号匹配，期望值加一。
        ++expected_shard;
    }
    // 长度或分片连续性任一不满足，都不能把拼接结果交给解码器。
    if (!complete) {
        // 长度已够但分片 ID 异常：不再保留，等待后续新帧冲刷，避免永久占槽。
        perf::AddVideoCounter(VideoCounter::BadPackets);
        // 包含当前 data，统一由分片映射释放。
        reset_frame_shards(frame);
        // 从 map 删除已清空的帧；it 在此后失效，函数马上返回。
        pending_frames.erase(it);
        // 异常帧已清理，继续处理后续数据报。
        return true;
    }

    // 所有分片已到齐且连续：记录重组完成时刻，作为后续解码/显示帧龄的统一时间起点。
    const auto completed_at = Clock::now();
    // 只有存在上一完整帧且当前帧号更大时，才计算前向缺口。
    if (last_complete_frame_id.has_value() && fixed_frame_id > *last_complete_frame_id) {
        // 相邻完整帧应为 last+1；不相邻说明中间有帧未完整重组。
        if (*last_complete_frame_id + 1 != fixed_frame_id) {
            // 缺口数=两帧之间的帧号数量，不含上一帧和当前帧；无符号减法已保证当前更大。
            const uint64_t gap = static_cast<uint64_t>(fixed_frame_id) -
                                 *last_complete_frame_id - 1;
            // 按实际缺少的帧号数量累计，而不是每次缺口事件只 +1。
            perf::AddVideoCounter(VideoCounter::FrameGaps, gap);
            // 记录缺口区间和帧数。
            SPDLOG_WARN("视频帧缺口 {} -> {}，缺少 {} 帧",
                        *last_complete_frame_id, fixed_frame_id, gap);
        }
        // 完整帧水位前进到当前帧。
        last_complete_frame_id = fixed_frame_id;
    // 首个完整帧没有前序可比，不计算缺口，只初始化水位。
    } else if (!last_complete_frame_id.has_value()) {
        // 只在尚无完整帧基线时写入，后续迟到的小帧号不会回退该水位。
        last_complete_frame_id = fixed_frame_id;
    }
    // 迟到的更小帧号只参与重组，不做无符号缺口下溢，也不回退完整帧水位。
    // 无论是否统计缺口，只要通过完整性检查就累计 CompleteFrames。
    perf::AddVideoCounter(VideoCounter::CompleteFrames);

    // 清空上一个完整 AU，但保留 vector 容量以复用内存。
    full_frame.clear();
    // 按声明的 AU 总长度预留；若容量已足够则不会重新分配。
    full_frame.reserve(frame.frame_bytes);
    // 按分片号有序拼接（map 的 key 保证 0..N 顺序），逐片剥掉 8 字节报文头。
    for (const auto &[id, shard] : frame.shards) {
        // 拼接顺序已由 map 保证，显式忽略未使用的 id。
        (void)id;
        // 把每个数据报头部之后的 payload 追加到 AU 末尾；end 使用实际 size 而非池块容量。
        // 源区间跳过 8 字节报文头，结束指针使用本数据报的实际有效长度。
        full_frame.insert(full_frame.end(), shard.data + kUdpHeaderBytes,
                           // 拷贝参数续行：源分片结尾地址。
                           shard.data + shard.size);
    }

    // timed 回调优先：下游需要用重组完成时刻计算帧龄；两者都未设置时该帧只能丢弃。
    if (timed_frame_callback) {
        // 同步调用下游；full_frame 与 completed_at 只在本次调用及回调转存前有效。
        timed_frame_callback(full_frame, completed_at);
    // 未设置 timed 回调时，检查兼容的普通帧回调。
    } else if (frame_callback) {
        // timed 不存在但普通回调存在：交付 AU，不携带重组完成时刻。
        // 未设置 timed 时兼容普通回调，不传递时间戳。
        frame_callback(full_frame);
    }

    // 回调返回后释放该帧所有分片，full_frame 本身保留到下一帧复用。
    reset_frame_shards(frame);
    // 按 key 删除已完成的帧；此时不能再使用之前的 it 作为 erase 参数以外的操作。
    pending_frames.erase(fixed_frame_id);
    // 继续处理队列中的后续数据报。
    return true;
}

/**
 * @brief 丢弃已滑出重组窗口的未完成帧（key + cache_frame_size <= 新水位）。
 * @param newest_frame_id 当前已确认的最新归一化帧号。
 * @note 这些帧是被动丢失的（后续分片不会再到达），因此计入 AbandonedFrames；
 *       与 reset() 的主动清理区分开，避免把 codec 切换算成链路问题。
 */
void VideoShardsManager::discard_old_frames(const uint32_t newest_frame_id) {
    // 显式迭代器遍历：删除当前元素时需要用 erase 返回值更新 it。
    for (auto it = pending_frames.begin(); it != pending_frames.end();) {
        // 帧号 + 窗口大小 <= 新水位，说明它已落后窗口，后续迟到分片也会被拒绝。
        if (it->first + static_cast<uint32_t>(cache_frame_size) <= newest_frame_id) {
            // 每个被放弃的未完成帧计数 +1，而不是按丢失分片数计数。
            perf::AddVideoCounter(VideoCounter::AbandonedFrames);
            // 先归还 map 中所有 QueuedPacket，再 erase 节点。
            reset_frame_shards(it->second);
            // erase 返回下一个有效迭代器，避免使用失效的 it。
            it = pending_frames.erase(it);
        // 未达到过期条件时保留该帧。
        } else {
            // 当前帧仍在窗口内，检查 map 中下一个（帧号更大的）元素。
            // 只有未删除节点时才递增迭代器，避免使用 erase 后失效的位置。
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
    // 空 data 是停止哨兵；size/pooled 为默认值，handle_once 看到后直接返回 false。
    packet_queue.emplace(QueuedPacket{nullptr, 0, false});
}

/**
 * @brief 清空重组状态与待处理数据报（codec 切换、序号大幅倒退时调用）。
 * @note 不递增 AbandonedFrames：主动重置是设计内行为，计入会让链路丢帧指标失真。
 * @note 与 handle_once 同线程调用（解码线程），因此无需与队列消费互斥。
 */
void VideoShardsManager::reset() {
    // 清空未完成帧与帧号窗口；主动 codec/流重置不计 AbandonedFrames。
    reset_stream_state(false);
    // 排空重置前已入队的旧分片，防止它们在新流开始后被当成新格式数据。
    drain_packet_queue();
}

/**
 * @brief 内部统一的清空实现：归还未完成帧的全部分片并复位帧号归一化状态。
 * @param count_abandoned true 表示调用方认为这些帧属被动丢失（计入统计）。
 */
void VideoShardsManager::reset_stream_state(const bool count_abandoned) {
    // 逐个处理未完成帧；map 的 key 只用于定位，这里不需要读取。
    for (auto &[id, frame] : pending_frames) {
        // 显式忽略结构化绑定中的帧号，避免未使用警告。
        (void)id;
        // 只有调用方要求被动放弃统计且该帧确实收到过 payload 时才计数。
        if (count_abandoned && frame.collected_frame_bytes > 0) {
            // 每个有数据的未完成帧计一次放弃。
            perf::AddVideoCounter(VideoCounter::AbandonedFrames);
        }
        // 无论是否计数，都归还该帧所有分片并复位计数。
        reset_frame_shards(frame);
    }
    // 删除所有已清空的帧节点。
    pending_frames.clear();
    // 帧号归一化基准与水位恢复初始值。
    fixed_frame_id_start = 0;
    // 最大已观察帧号归零；下一个有效包会重新建立水位。
    max_frame_id = 0;
    // 标记窗口尚未初始化，下一个包会重新建立基准。
    is_current_frame_id_valid = false;
    // 保留 last_complete_frame_id：序号重置只清空分片，不应把回绕后的首帧误算成 127 个缺口。
    // 清空已拼接 AU 的内容但保留容量；它不属于 pending_frames，也没有独立堆分片需要归还。
    full_frame.clear();
}

// 排空队列中的残余数据报并归还缓冲；不处理内容，用于重置与析构路径。
void VideoShardsManager::drain_packet_queue() {
    // 复用一个描述接收出队元素。
    QueuedPacket packet;
    // try_dequeue 非阻塞：队列暂时为空即结束；并发生产者若仍在入队，需要由调用方先停止 IO。
    while (packet_queue.try_dequeue(packet)) {
        // 释放数据报或忽略空哨兵；Release 后 packet 被复位，可继续下一轮。
        ReleasePacketBuffer(packet);
    }
}

// 归还该帧所有已收分片的缓冲，再整体复位为默认值（shards 清空、字节计数归零）。
void VideoShardsManager::reset_frame_shards(FrameShards &frame_shards) {
    // values 视图只遍历 map 中的 QueuedPacket，不接触 shard_id。
    for (auto &item : frame_shards.shards | std::views::values) {
        // 按 pooled 标志回池或 delete[]，并把 item 复位。
        ReleasePacketBuffer(item);
    }
    // 默认赋值同时清空 map、清零帧号/长度/累计字节和 is_valid；map 析构释放节点。
    frame_shards = FrameShards{};
}

}  // namespace RoboGo::video
