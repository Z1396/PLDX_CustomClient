// network_capture.cpp：网络报文按自定义二进制格式的抓取、编码与落盘。
//
// 从 logging.cpp 拆出：采集线程把记录入队，本文件的写线程按周期批量落盘。
#include <readerwriterqueue.h>
#include <pch.hpp>

#include "logging.hpp"
// 跨 TU 共享的抓包状态与序列化辅助
#include "logging_internal.hpp"

// 进入日志命名空间
namespace RoboGo::logging {
// 抓包格式实现细节命名空间。
namespace detail {

// 单条记录魔数（"REC2"），用于校验每条记录边界
constexpr std::array<char, 4> kRecordMagic = {'R', 'E', 'C', '2'};
// 队列等待超时（用于及时响应停止）
constexpr auto kNetworkCaptureWaitTimeout = std::chrono::milliseconds(1);
// 未知传输类型
constexpr std::uint8_t kTransportUnknown = 0;
// MQTT
constexpr std::uint8_t kTransportMqtt = 1;
// UDP 视频
constexpr std::uint8_t kTransportUdpVideo = 2;
// 未知方向
constexpr std::uint8_t kDirectionUnknown = 0;
// 接收
constexpr std::uint8_t kDirectionRx = 1;
// 发送
constexpr std::uint8_t kDirectionTx = 2;

/**
 * @brief 把传输类型字符串编码为单字节枚举值。
 */
// 字符串→编码，便于紧凑落盘
std::uint8_t encode_transport(std::string_view transport) {
    // MQTT 传输类型
    if (transport == "mqtt") {
        // 编码 1
        return kTransportMqtt;
    }
    // UDP 视频传输类型
    if (transport == "udp-video") {
        // 编码 2
        return kTransportUdpVideo;
    }
    // 未知传输类型
    return kTransportUnknown;
}

/**
 * @brief 把方向字符串编码为单字节枚举值。
 */
// 字符串→编码
std::uint8_t encode_direction(std::string_view direction) {
    // 接收方向
    if (direction == "rx") {
        // 编码 1
        return kDirectionRx;
    }
    // 发送方向
    if (direction == "tx") {
        // 编码 2
        return kDirectionTx;
    }
    // 未知方向
    return kDirectionUnknown;
}

/**
 * @brief 计算数据的 CRC32（IEEE 802.3 多项式，查表法）。
 * @note 思路：首次调用惰性构建 256 项反射表；随后逐字节查表异或，结果取反。
 */
// 入参为待校验的字节视图
std::uint32_t crc32(std::span<const std::uint8_t> data) {
    // 静态局部变量：仅初始化一次的生成多项式表（反射 0xEDB88320）
    // 立即执行的 lambda，首次进入时构建
    static std::array<std::uint32_t, 256> table = [] {
        // 结果表，值初始化全 0
        std::array<std::uint32_t, 256> generated{};
        // 对 0~255 每个字节值建表
        for (std::uint32_t index = 0; index < generated.size(); ++index) {
            // 以该字节值作为初始余数
            std::uint32_t value = index;
            // 逐位做除法模拟
            for (int bit = 0; bit < 8; ++bit) {
                // 最低位为 1 才需要异或多项式
                if ((value & 1U) != 0U) {
                    // 反射多项式 0xEDB88320 即标准 0x04C11DB7 的位反转
                    value = 0xEDB88320U ^ (value >> 1U);
                // 最低位为 0
                } else {
                    // 仅右移一位
                    value >>= 1U;
                }
            }
            // 保存该字节对应的表项
            generated[index] = value;
        }
        // 返回构建完成的表
        return generated;
    // 末尾 () 立即调用 lambda
    }();

    // CRC 初值全 1
    std::uint32_t value = 0xFFFFFFFFU;
    // 逐字节流式计算
    for (const std::uint8_t byte : data) {
        // 查表 + 右移 8 位
        value = table[(value ^ byte) & 0xFFU] ^ (value >> 8U);
    }
    // 末尾取反，得到标准 CRC32
    return value ^ 0xFFFFFFFFU;
}

/**
 * @brief 将 NetworkCaptureRecord 抓包记录，序列化为二进制的 body 载荷（不含CRC，CRC由上层 write_record 后续追加）协议排布规则（全部小端序）
 *        ：[uint64 timestamp_us] [uint8 transport] [uint8 direction] [uint16 channel_len] [uint16
 *        peer_len] [uint32 payload_len] [channel字符串字节] [peer字符串字节] [payload原始数据包字节]变长字段说明：channel、
 *        peer、payload 长度不固定，所以先存【长度】，再存【内容】；长度字段有上限约束，超出上限时直接截断内容，防止越界、溢出：channel / peer 长度用 uint16
 *        存储 → 最大 65535 字节payload 长度用 uint32 存储 → 最大 4294967295 字节所有多字节整数统一按小端写入，保证跨平台解析一致性（不受CPU本机大小端影响）
 */
// 返回可变长字节缓冲
std::vector<std::uint8_t> build_record_body(const NetworkCaptureRecord &record) {
    // 截断 channel 字符串长度：不能超过 uint16 能表示的最大值，然后强转成 uint16
    // min 保证不溢出
    const auto channel_length = static_cast<std::uint16_t>(std::min<std::size_t>(record.channel.size(), std::numeric_limits<std::uint16_t>::max()));
    // 截断 peer 字符串长度，同上，上限 uint16
    // 超长部分丢弃
    const auto peer_length = static_cast<std::uint16_t>(std::min<std::size_t>(record.peer.size(), std::numeric_limits<std::uint16_t>::max()));
    // 截断 payload 裸数据长度，上限 uint32
    // 4GB 上限
    const auto payload_length = static_cast<std::uint32_t>(std::min<std::size_t>(record.payload.size(), std::numeric_limits<std::uint32_t>::max()));

    // 输出缓冲
    std::vector<std::uint8_t> body;
    // 预分配内存：提前算好总字节数，避免vector多次扩容拷贝，提升序列化性能
    body.reserve(sizeof(std::uint64_t) + sizeof(std::uint8_t) * 2 + sizeof(std::uint16_t) * 2 + sizeof(std::uint32_t)
                 // 固定头 + 三个变长字段
                 + channel_length + peer_length + payload_length);

    // 1. 写入 微秒级时间戳 uint64（小端）
    // 显式指定模板参数，确保 8 字节宽度
    append_little_endian<std::uint64_t>(body, record.timestamp_us);
    // 2. 写入传输层类型（uint8，比如TCP/UDP）
    // 单字节直接追加
    body.push_back(record.transport);
    // 3. 写入流向标记（uint8：入包/出包）
    // 单字节直接追加
    body.push_back(record.direction);
    // 4. 写入 channel 长度 uint16（小端）
    // 长度前置，便于解析
    append_little_endian<std::uint16_t>(body, channel_length);
    // 5. 写入 peer 长度 uint16（小端）
    // 长度前置
    append_little_endian<std::uint16_t>(body, peer_length);
    // 6. 写入 payload 长度 uint32（小端）
    // 长度前置
    append_little_endian<std::uint32_t>(body, payload_length);

    // 7. 拷贝 channel 的字节内容（只拷贝截断后的长度）
    // 区间插入
    body.insert(body.end(), record.channel.begin(), record.channel.begin() + static_cast<std::ptrdiff_t>(channel_length));
    // 8. 拷贝 peer 的字节内容
    // 只拷截断长度
    body.insert(body.end(), record.peer.begin(), record.peer.begin() + static_cast<std::ptrdiff_t>(peer_length));
    // 9. 拷贝抓包原始payload（UDP/TCP裸报文）
    // 同样截断
    body.insert(body.end(), record.payload.begin(), record.payload.begin() + static_cast<std::ptrdiff_t>(payload_length));

    // 返回组装好的 body
    return body;
}

/**
 * @brief 把一条抓包记录，按照自定义二进制文件格式写入输出流文件单条记录整体格式（顺序全部小端）：[魔数 kRecordMagic] [uint32 body_size] [uint32
 *        body_crc32] [body二进制数据]
 * @note 思路：先调用 build_record_body 生成 body 二进制，算出body长度、CRC校验值，按协议依次写入头部信息 + body；后续复盘读文件时，依靠魔数同步、
 *        CRC校验判断数据是否损坏
 */
// 在写盘线程中调用
void write_record(std::ofstream &stream, const NetworkCaptureRecord &record) {
    // 序列化record，生成body二进制载荷（body内部格式见build_record_body）
    // 生成 body
    const std::vector<std::uint8_t> body = build_record_body(record);
    // body字节长度，强转为uint32存入文件头
    // 截断为 32 位长度
    const std::uint32_t body_size = static_cast<std::uint32_t>(body.size());
    // 对body完整数据计算crc32，用于回放解析时校验数据完整性
    // span 可由 vector 隐式构造
    const std::uint32_t body_crc = crc32(body);

    // 写入魔数：用来解析的时候做帧同步，快速定位一条记录的起始位置，防止粘包/错位
    // 4 字节记录魔数
    stream.write(kRecordMagic.data(), static_cast<std::streamsize>(kRecordMagic.size()));
    // 写入body长度（小端uint32），解析时用来读取后面body的字节数
    // 长度字段
    write_little_endian<std::uint32_t>(stream, body_size);
    // 写入body的crc校验值（小端uint32）
    // 校验字段
    write_little_endian<std::uint32_t>(stream, body_crc);
    // 写入body原始二进制；ofstream::write入参是const char*，所以用reinterpret_cast做二进制重解释转换
    // 输出 body 本体
    stream.write(reinterpret_cast<const char *>(body.data()), static_cast<std::streamsize>(body.size()));
}

/**
 * @brief 按需把缓冲区数据刷入磁盘，落盘抓包文件
 * @note 思路：磁盘IO很慢，不写一条刷一次；策略：强制刷新标志 或者 累计写满32条记录再flush平衡磁盘性能（减少频繁系统调用）和崩溃丢数据风险，防止程序异常退出时数据还留在页缓存里没写到硬盘
 */
// force_flush 为 true 时无条件刷盘
void flush_capture_stream(bool force_flush) {
    // 文件没有打开，直接返回
    // is_open 判断流是否关联了有效文件
    if (!g_network_capture_stream.is_open()) {
        // 未打开则无需刷新
        return;
    }
    // 满足条件：主动强制刷新 或者 已经累计写了32条记录
    // 阈值 32 条为经验值
    if (force_flush || g_records_since_flush >= 32) {
        // 把C++流缓冲区的数据提交给操作系统页缓存
        g_network_capture_stream.flush();
        // 清空计数，重新开始累计
        g_records_since_flush = 0;
    }
}

/**
 * @brief 网络抓包后台写盘线程主循环
 * @note 思路：阻塞式从无锁队列取抓包记录；每次取到一条后，一次性把队列里积压的全部记录批量写完，减少多次flush、减少线程切换开销；写完按阈值触发落盘
 * @note 退出条件：wait_dequeue_timed 超时后检查停止标志，一旦置位就 break，**不会等队列排空**。
 *       因此 stop 之后仍在队列里的记录会丢；退出前只 flush 已经写进流缓冲的部分。
 */
// 该函数运行在独立线程中
void network_capture_loop() {
    // 记录线程生命周期，便于排查卡死
    SPDLOG_INFO("网络抓包线程已启动");

    // 临时变量，存放从队列取出的单条抓包记录
    NetworkCaptureRecord record;
    // 无限循环，靠停止标志 + break 退出
    for (;;) {
        // 带超时阻塞等待队列数据：最多阻塞等待 kNetworkCaptureWaitTimeout(1ms)
        // wait_dequeue_timed：超时没拿到数据返回false；拿到数据返回true
        // 超时返回 false
        if (!g_network_capture_queue.wait_dequeue_timed(record, kNetworkCaptureWaitTimeout)) {
            // 超时的时候，检查停止标记（acquire内存序，保证能看到其他线程设置的停止信号）
            // acquire 保证读到最新写入
            if (g_network_stop_requested.load(std::memory_order_acquire)) {
                // 收到停止请求，跳出循环准备退出
                break;
            }
            // 单纯超时、没数据，回到循环继续等待
            continue;
        }

        // 成功取出一条记录，写入文件，计数+1
        // 序列化并写入流缓冲
        write_record(g_network_capture_stream, record);
        // 累计待刷盘记录数
        g_records_since_flush += 1;

        // 【批量消费优化】：继续尝试非阻塞取队列剩下积压的所有记录，一次性写完
        // 避免队列短时间涌入大量包时，多次进入等待、多次触发flush，降低IO压力
        // try_dequeue 非阻塞，队列空立即返回 false
        while (g_network_capture_queue.try_dequeue(record)) {
            // 批量写盘
            write_record(g_network_capture_stream, record);
            // 继续累计
            g_records_since_flush += 1;
        }
        // 批量写完一批，尝试flush（非强制，满足32条阈值才真正刷盘）
        // 传 false 表示按阈值决定
        flush_capture_stream(false);
    }  // 结束主循环

    // 线程退出前：强制刷盘，保证剩余缓存数据交给OS；关闭文件流
    // 退出前必须强制刷盘，防止丢数据
    flush_capture_stream(true);
    // 再次确认流有效
    if (g_network_capture_stream.is_open()) {
        // 关闭文件，析构前显式关闭更清晰
        g_network_capture_stream.close();
    }
    // 记录线程正常退出
    SPDLOG_INFO("网络抓包线程已退出");
}

}  // namespace detail

// 引入抓包内部实现细节命名空间。
using namespace RoboGo::logging::detail;

/**
 * @brief 把一笔网络报文入队（供抓包线程写盘）。
 * @note 思路：未初始化或已请求停止则跳过；填充记录各字段，尝试入队，队列满则告警丢弃（不阻塞采集方）。
 */
// 传输类型字符串"udp-video"
void log_network_payload(std::string_view transport,
                         // 方向字符串"rx"
                         std::string_view direction,
                         // 通道名"video-stream"
                         std::string_view channel,
                         // 原始字节
                         std::span<const std::uint8_t> payload,
                         // 对端地址
                         std::string_view peer) {
    // 未就绪/未启用/正在关闭则跳过
    if (!g_is_initialized || !g_capture_enabled.load(std::memory_order_acquire) || g_network_stop_requested.load(std::memory_order_acquire)) {
        // 直接返回，避免向已关闭的文件写入
        return;
    }
    // 档位过滤：默认只抓 MQTT，图传 UDP 分片不落盘（每场可省下约 1GB 写入）。
    // 读一次档位，避免重复原子读
    const CaptureMode mode = g_capture_mode.load(std::memory_order_acquire);
    // 抓包已关闭（含"打开文件失败后自动降级"）
    if (mode == CaptureMode::Off) {
        // 直接丢弃
        return;
    }
    // 只抓 MQTT 时跳过图传分片
    if (mode == CaptureMode::MqttOnly && transport == "udp-video") {
        // 直接丢弃
        return;
    }

    // 构造一条待入队记录
    NetworkCaptureRecord record;
    // 取当前壁钟时刻
    const auto timestamp = std::chrono::system_clock::now();
    // 记录微秒级时间戳
    // 转成 64 位无符号整数
    record.timestamp_us = static_cast<std::uint64_t>(
            // 自纪元起的微秒数
            std::chrono::duration_cast<std::chrono::microseconds>(timestamp.time_since_epoch()).count());
    // 字符串→单字节编码
    record.transport = encode_transport(transport);
    // 字符串→单字节编码
    record.direction = encode_direction(direction);
    // 拷贝通道名
    record.channel.assign(channel);
    // 拷贝对端地址
    record.peer.assign(peer);
    // 拷贝原始载荷字节
    record.payload.assign(payload.begin(), payload.end());

    // 非阻塞入队；满则丢弃并告警，保护实时业务不被日志拖慢
    // emplace 失败表示队列已满
    if (!g_network_capture_queue.emplace(std::move(record))) {
        // 告警并给出丢弃规模
        SPDLOG_WARN("网络抓包队列已满，丢弃记录 channel={} peer={} bytes={}",
                    // 丢弃记录的通道
                    channel,
                    // 丢弃记录的对端地址
                    peer,
                    // 丢弃的字节数
                    payload.size());
    }
}

}  // namespace RoboGo::logging
