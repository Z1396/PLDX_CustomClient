// logging_internal.hpp：日志模块跨翻译单元共享的抓包状态与序列化辅助。
//
// logging.cpp 负责初始化/关闭与路径查询，network_capture.cpp 负责抓包编码与写盘，
// 两者共用的全局状态、文件头魔数与"小端写入"模板统一放在这里。
#pragma once

#include <readerwriterqueue.h>
#include <pch.hpp>

#include "logging.hpp"

namespace RoboGo::logging::detail {

// 单条网络抓包记录的内存表示（采集线程填充、写盘线程消费）。
struct NetworkCaptureRecord {
    // 采集时刻，微秒时间戳
    std::uint64_t timestamp_us = 0;
    // 传输类型编码（见 encode_transport）
    std::uint8_t transport = 0;
    // 方向编码（见 encode_direction）
    std::uint8_t direction = 0;
    // 通道名（如 MQTT topic / "video-stream"）
    std::string channel;
    // 对端地址（"host:port"）
    std::string peer;
    // 原始报文负载
    std::vector<std::uint8_t> payload;
};

// call_once 保护，保证 initialize 只执行一次
inline std::once_flag g_initialize_once;
// 日志根目录
inline std::filesystem::path g_log_root_directory;
// 本次会话日志目录
inline std::filesystem::path g_log_directory;
// 抓包文件路径
inline std::filesystem::path g_network_capture_path;
// 会话 ID
inline std::string g_session_id;
// 抓包文件输出流（二进制）
inline std::ofstream g_network_capture_stream;
// 后台抓包写线程
inline std::thread g_network_capture_thread;
// 抓包无锁队列容量
inline constexpr std::size_t kNetworkCaptureQueueSize = 8192;
// 采集->写的无锁队列
inline moodycamel::BlockingReaderWriterQueue<NetworkCaptureRecord> g_network_capture_queue{kNetworkCaptureQueueSize};
// 距上次 flush 已写入的记录数
inline std::size_t g_records_since_flush = 0;
// 抓包线程停止请求
inline std::atomic<bool> g_network_stop_requested = false;
// 当前抓包档位（跨线程读，用原子）
inline std::atomic<CaptureMode> g_capture_mode{CaptureMode::MqttOnly};
// 初始化完成标志
inline bool g_is_initialized = false;
// 本次运行是否真的在抓包（文件打开成功且档位非 Off）
inline std::atomic<bool> g_capture_enabled{false};

// 抓包文件头魔数（"RBNCAP1\n"），用于识别文件类型与版本
inline constexpr std::array<char, 8> kCaptureMagic = {'R', 'B', 'N', 'C', 'A', 'P', '1', '\n'};
// 抓包文件格式版本
inline constexpr std::uint32_t kCaptureVersion = 2;

/**
 * @brief 以“小端”字节序把整数追加到字节缓冲。
 * @note 思路：逐字节取低 8 位并右移，依次 push，实现与平台无关的小端序列化。
 */
template<typename Integer>
// 以小端格式向字节缓冲追加整数。
void append_little_endian(std::vector<std::uint8_t> &buffer, Integer value) {
    // 编译期断言：只接受整型，防止误传浮点/指针
    static_assert(std::is_integral_v<Integer>, "Integer type required");

    // 转成无符号类型，右移才是逻辑移位
    using UnsignedInteger = std::make_unsigned_t<Integer>;
    // 保留原始位模式
    UnsignedInteger unsigned_value = static_cast<UnsignedInteger>(value);
    // 逐字节输出，低位先出
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        // 取第 index 个字节
        buffer.push_back(static_cast<std::uint8_t>((unsigned_value >> (index * 8)) & 0xFF));
    }
}

/**
 * @brief 以“小端”把整数直接写入文件流。
 * @note 思路：先序列化到临时缓冲，再整体 write，减少多次 IO 调用。
 */
template<typename Integer>
// 以小端格式向文件流写入整数。
void write_little_endian(std::ofstream &stream, Integer value) {
    // 临时字节缓冲
    std::vector<std::uint8_t> buffer;
    // 预留固定字节数，避免扩容
    buffer.reserve(sizeof(Integer));
    // 复用上面的序列化逻辑
    append_little_endian(buffer, value);
    // ofstream::write 只接受 char*，故重新解释
    stream.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
}

// 抓包写线程入口（定义在 network_capture.cpp，由 logging.cpp 的 initialize 启动）。
void network_capture_loop();

}  // namespace RoboGo::logging::detail
