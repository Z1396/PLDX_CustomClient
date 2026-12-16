// logging.cpp：日志模块实现——spdlog 初始化与关闭、日志目录与会话 ID 管理。
//
// 网络抓包的编码与写盘已拆到 network_capture.cpp；两者共享的抓包状态
// 与序列化辅助放在 logging_internal.hpp。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <readerwriterqueue.h>
// [/pch-split]
// 本编译单元的主头文件(声明 initialize/shutdown 等)
#include "logging.hpp"
// 内嵌的 messages.proto 原始文本(用于落盘保存)
#include "embedded_messages_proto.h"
// 抓包标志位与 BuildNetworkCaptureFlags
#include "network_capture_format.hpp"
// 跨 TU 共享的抓包状态与序列化辅助
#include "logging_internal.hpp"

// 进入日志命名空间
namespace RoboGo::logging {

// 本文件与抓包模块共用的内部状态
using namespace RoboGo::logging::detail;

// spdlog 异步队列容量
constexpr std::size_t kSpdlogQueueSize = 8192;
// 默认日志根目录（相对程序运行目录）
constexpr std::string_view kDefaultLogRootDirectory = "logs";

/**
 * @brief 线程安全地把 time_t 转为本地时间的 std::tm。
 * @note 思路：使用 POSIX localtime_r，避免非线程安全的 localtime。
 */
// 入参为秒级时间戳
std::tm local_time(std::time_t time_point) {
    // 存放本地时间分解结果的临时结构
    std::tm result{};
    // POSIX 平台：线程安全的本地时间转换
    localtime_r(&time_point, &result);
    // 返回填充好的本地时间分解结构
    return result;
}

/**
 * @brief 生成会话 ID（"年月日_时分秒_毫秒"），保证每次启动目录唯一。
 * @note 思路：取系统时钟，拆分为本地日历时间与毫秒尾数，格式化拼接。
 */
// 返回形如 2026-11-01_16-45-03.042 的字符串
std::string make_session_id() {
    // 获取当前系统时钟的时间点（C++ chrono 时间对象）
    // 系统壁钟时刻，可映射为日历时间
    const auto now = std::chrono::system_clock::now();

    // 把 chrono 的时间点转成老式 time_t（秒级时间戳）
    // 丢掉不足一秒的部分
    const std::time_t time_point = std::chrono::system_clock::to_time_t(now);

    // time_t → tm结构体，tm里面拆开存年、月、日、时、分、秒（本地时区时间）
    // 调用上方的线程安全转换
    const std::tm local_tm = local_time(time_point);

    // 拿到从纪元开始到现在总毫秒数，对1000取模，单独取出【毫秒部分 0~999】
    // duration 取模得到毫秒尾数
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

    // 字符串流，用来拼接字符串，类似printf但是输出到string
    // 用于拼接会话 ID 字符串的输出流
    std::ostringstream stream;

    // 格式化输出%Y-%m-%d_%H-%M-%S 就是 年-月-日_时-分-秒
    // 用下划线/减号替代冒号与空格，保证日志目录名跨工具链都易读。
    // put_time 按 strftime 风格格式化 tm
    stream << std::put_time(&local_tm, "%Y-%m-%d_%H-%M-%S")
           // 秒与毫秒之间的分隔点
           << "."
           // 确保毫秒部分有3位，不足补0
           << std::setw(3)
           // 不够3位前面补0
           << std::setfill('0')
           // 毫秒，比如42 → 变成 042
           << milliseconds.count();

    // 把流里面拼接好的文本转成std::string返回
    // str() 取出流内部累积的字符串
    return stream.str();
}


/**
 * @brief 解析日志根目录。
 * @note 思路：优先读取环境变量 ROBOGO_LOG_ROOT，未设置或为空则回退默认 "logs"。
 */
// 允许部署时用环境变量重定向日志位置
std::filesystem::path resolve_log_root_directory() {
    // 优先读取环境变量 ROBOGO_LOG_ROOT，若设置且非空则返回其值且[0] != '\0'(非空字符串)
    // C++17 if 初始化语句同时完成取值与判空
    if (const char *env_value = std::getenv("ROBOGO_LOG_ROOT"); env_value != nullptr && env_value[0] != '\0') {
        // 返回环境变量值
        // 使用环境变量指定的日志根目录
        return std::filesystem::path(env_value);
    }
    // 回退默认 "logs"
    // 回退到默认 "logs" 目录
    return std::filesystem::path(kDefaultLogRootDirectory);
}

/**
 * @brief 初始化日志与抓包子系统（仅执行一次）。
 * @note 思路：解析根目录与生成会话 ID，建立会话目录；保存当前 proto 定义便于旧日志解析；配置 spdlog 异步双 sink；按抓包档位决定是否打开抓包文件（Off 不创建文件，
 *        失败只告警不抛异常）；启动抓包后台线程。
 */
// 进程启动时调用
void initialize(std::string_view application_name, const bool invert_udp_video, const CaptureMode capture_mode) {
    //std::call_once表示调用一次，后续调用不会执行
    // 用 once_flag 保证多线程下也只执行一次
    std::call_once(g_initialize_once, [application_name, invert_udp_video, capture_mode]() {
        // 解析日志根目录：环境变量 ROBOGO_LOG_ROOT 优先，否则用相对工作目录的 "logs"（不是安装目录）。
        // 环境变量优先，否则 "logs"
        g_log_root_directory = resolve_log_root_directory();
        // 生成会话 ID：当前时间戳（毫秒级），用于区分不同运行实例的日志文件
        // 形如 2026-11-01_16-45-03.042
        g_session_id = make_session_id();
        // 会话目录：日志根目录下的会话 ID 子目录
        // 用于存储该会话的所有日志文件
        // path 的 operator/ 拼接子路径
        g_log_directory = g_log_root_directory / g_session_id;

        // 创建根目录(就是项目根目录下的logs目录)
        // 用于存储该会话的所有日志文件
        // 递归创建，已存在不报错
        std::filesystem::create_directories(g_log_root_directory);
        // 会话目录(会话 ID(当前时间戳（毫秒级）))
        // 递归创建会话目录
        std::filesystem::create_directories(g_log_directory);

        // 应用文本日志文件
        const auto app_log_path = g_log_directory / "robogo.log";
        // 二进制抓包文件
        g_network_capture_path = g_log_directory / "network_capture.bin";

        // 保存当前 proto 定义到日志目录，用于后续日志分析
        // 即使 proto 文件后续变更，旧日志仍可基于保存的 proto 进行解析
        // 局部作用域：让 proto_stream 及时析构关闭文件
        {
            // 目标 proto 文件路径
            const auto proto_path = g_log_directory / "messages.proto";
            // std::ios::binary 以二进制模式打开入文件，std::ios::trunc 以截断模式打开文件，如果文件存在则先删除文件内容
            // 按位或组合打开模式
            std::ofstream proto_stream(proto_path, std::ios::binary | std::ios::trunc);
            // 打开成功
            if (proto_stream.is_open()) {
                // 把内嵌的 proto 文本原样写入，供离线解析历史日志
                // 内入二进制数据，避免被解释为文本
                // 例如：42 → 042
                // 123 → 0123
                // reinterpret_cast 将 void* 转换为 const char*，确保二进制数据不被解释为文本,粗暴二进制重新解释，完全不做类型检查，只改编译器对这块内存的解读方式，非常危险
                // static_cast 将 size_t 转换为 std::streamsize，确保与文件流类型兼容
                // 内嵌 proto 文本首地址
                proto_stream.write(reinterpret_cast<const char *>(embedded_messages_proto_data),
                                   // 内嵌文本长度
                                   static_cast<std::streamsize>(embedded_messages_proto_data_len));
                // 立即关闭，确保内容落盘
                proto_stream.close();
                // 记录保存结果
                SPDLOG_INFO("已保存 proto 定义到日志目录 path={} size={}B",
                            // string() 把 path 转为本地编码字符串
                            proto_path.string(), embedded_messages_proto_data_len);
            // 打开失败(权限/磁盘)
            } else {
                // 仅告警，不影响后续日志
                SPDLOG_WARN("无法写入 proto 文件到日志目录 path={}", proto_path.string());
            }
        }  // 结束 proto 保存作用域(离开时 proto_stream 析构)

        // 应用日志文件 sink：纯文件输出。文件 sink 不做颜色渲染，pattern 里的 %^%l%$ 只会原样输出级别文本，
        // 真正着色的是控制台 sink —— 两边看起来不一样是正常的，不是配置漏了。
        // _mt 表示多线程安全；true 表示追加写
        auto app_file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(app_log_path.string(), true);
        // %e 毫秒，%^%l%$ 级别，%v 正文
        app_file_sink->set_pattern("%Y-%m-%d %H:%M:%S.%e [%^%l%$] %v");

        // sink 列表，先放入文件 sink
        std::vector<spdlog::sink_ptr> sinks{app_file_sink};
        // 控制台 sink：带颜色，便于开发期观察
        // 控制台 ANSI 颜色输出
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        // 与文件 sink 保持一致的格式
        console_sink->set_pattern("%Y-%m-%d %H:%M:%S.%e [%^%l%$] %v");
        // 加入控制台 sink，形成双输出
        sinks.push_back(console_sink);

        // 初始化 spdlog 异步线程池（单线程、队列 8192）
        // 参数：队列容量、后台线程数
        spdlog::init_thread_pool(kSpdlogQueueSize, 1);
        // 构造异步 logger：block 策略在队列满时阻塞调用方，避免丢日志
        // 创建具名异步 logger
        auto app_logger = std::make_shared<spdlog::async_logger>(
                // logger 名称
                "robogo",
                // sink 区间起点
                sinks.begin(),
                // sink 区间终点
                sinks.end(),
                // 复用刚初始化的线程池
                spdlog::thread_pool(),
                // 队列满时阻塞而非丢弃
                spdlog::async_overflow_policy::block);
        // 记录全部级别
        app_logger->set_level(spdlog::level::trace);
        // 遇到 info 及以上立即 flush
        app_logger->flush_on(spdlog::level::info);
        // 设置为默认 logger，后续未指定 logger 的日志会使用该 logger
        spdlog::set_default_logger(app_logger);

        // ---------------- 网络抓包：按档位决定是否落盘 ----------------
        // 档位为 Off 时连文件都不创建；文件打不开也只告警、不再抛异常
        //（原实现会 throw → 磁盘满/无写权限时客户端直接起不来，这是能毁掉一场比赛的故障模式）。
        // 记录本次档位，供 log_network_payload 过滤
        g_capture_mode.store(capture_mode, std::memory_order_release);
        // 先假定不抓包，成功打开文件后再置 true
        g_capture_enabled.store(false, std::memory_order_release);
        // 完全关闭抓包
        if (capture_mode == CaptureMode::Off) {
            // 明确告知，避免误以为抓包坏了
            SPDLOG_INFO("网络抓包已关闭（档位=off），本次运行不会生成 network_capture.bin");
        // 需要抓包
        } else {
            // 二进制 + 截断
            g_network_capture_stream.open(g_network_capture_path, std::ios::binary | std::ios::trunc);
            // 打开失败说明目录/权限/磁盘有问题
            if (!g_network_capture_stream.is_open()) {
                // 警告日志：网络抓包文件打开失败时自动关闭抓包。
                SPDLOG_WARN("无法打开网络抓包文件，本次运行已自动关闭抓包 path={}（日志与界面不受影响）",
                            // 只告警：绝不能因为抓包失败让客户端起不来
                            g_network_capture_path.string());
                // 降级为不抓包
                g_capture_mode.store(CaptureMode::Off, std::memory_order_release);
            // 打开成功
            } else {
                // 写入文件头：魔数 + 格式版本 + 标志字
                // 8 字节文件签名
                g_network_capture_stream.write(kCaptureMagic.data(), static_cast<std::streamsize>(kCaptureMagic.size()));
                // 写入抓包文件格式版本号(uint32 小端)
                write_little_endian<std::uint32_t>(g_network_capture_stream, kCaptureVersion);
                // 由开关构造标志字
                const std::uint32_t capture_flags = BuildNetworkCaptureFlags(invert_udp_video);
                // 写入抓包标志字(uint32 小端)
                write_little_endian<std::uint32_t>(g_network_capture_stream, capture_flags);
                // 立即刷盘，保证文件头先落地
                g_network_capture_stream.flush();

                // 复位状态并启动抓包线程
                // 重置抓包线标志
                g_network_stop_requested.store(false, std::memory_order_release);
                // 重置抓包记录数
                g_records_since_flush = 0;
                // 启动抓包线程
                g_network_capture_thread = std::thread(network_capture_loop);
                // 标记本次运行真的在抓包
                g_capture_enabled.store(true, std::memory_order_release);
            }
        }

        /// 标志已初始化
        g_is_initialized = true;

        // 输出关键路径，便于运维定位
        SPDLOG_INFO("日志系统已初始化 application={} session={} log_root={} log_dir={}",
                    // 应用名
                    application_name,
                    // 会话 ID
                    g_session_id,
                    // 根目录
                    g_log_root_directory.string(),
                    // 本次会话目录
                    g_log_directory.string());
        // 提示异步参数
        SPDLOG_INFO("应用日志已切换为异步模式 thread_count=1 queue_size={}", kSpdlogQueueSize);
        // 抓包真正启用时才打这条
        if (g_capture_enabled.load(std::memory_order_acquire)) {
            // 抓包启用信息
            SPDLOG_INFO("原始网络抓包已启用 path={} format=binary-v2 mode={} flags={} invert_udp_video={}",
                        // 抓包文件路径
                        g_network_capture_path.string(),
                        // 档位：全量 / 仅 MQTT
                        capture_mode == CaptureMode::All ? "all" : "mqtt",
                        // 标志字数值
                        BuildNetworkCaptureFlags(invert_udp_video),
                        // 视频翻转开关
                        invert_udp_video);
        }
    // 日志注册 lambda 结束。
    });
}

/**
 * @brief 把字符串解析成抓包档位（大小写不敏感）。
 */
// 供命令行与环境变量解析使用
CaptureMode ParseCaptureMode(std::string_view text) {
    // 复制一份便于转小写
    std::string normalized(text);
    // 逐字符转小写
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   // 只处理 ASCII 字母，避免依赖 <cctype> 与 locale
                   [](unsigned char character) {
                       // 十六进制大写字符判断与转换。
                       return (character >= 'A' && character <= 'Z') ? static_cast<char>(character - 'A' + 'a') : static_cast<char>(character);
                   // 捕获回调 lambda 结束。
                   });
    // 关闭
    if (normalized == "off" || normalized == "none" || normalized == "0") {
        // 完全不抓
        return CaptureMode::Off;
    }
    // 全量（含视频）
    if (normalized == "all" || normalized == "full") {
        // 全量抓包
        return CaptureMode::All;
    }
    // 其余一律按默认档位处理
    return CaptureMode::MqttOnly;
}

/**
 * @brief 查询当前生效的抓包档位。
 */
CaptureMode current_capture_mode() {
    // 原子读，任意线程可调用
    return g_capture_mode.load(std::memory_order_acquire);
}

/**
 * @brief 关闭日志系统。
 * @note 思路：未初始化直接返回；置停止标志并 join 抓包线程（其会落盘关文件），随后关闭 spdlog 并复位标志。
 */
// 进程退出前调用
void shutdown() {
    // 未初始化时无需关闭
    if (!g_is_initialized) {
        // 直接返回
        return;
    }
    // 记录关闭开始
    SPDLOG_INFO("日志系统准备关闭 session={}", g_session_id);
    // release 保证之前的写入对抓包线程可见
    g_network_stop_requested.store(true, std::memory_order_release);
    // joinable 判断线程是否还在运行
    if (g_network_capture_thread.joinable()) {
        // 阻塞等待写线程把剩余记录落盘并退出
        g_network_capture_thread.join();
    }
    // 关闭 spdlog 线程池与所有 logger，释放全局资源
    spdlog::shutdown();
    // 复位标志，允许后续重新初始化
    g_is_initialized = false;
}

/**
 * @brief 返回是否已初始化。
 */
// 供其他模块判断能否写日志
bool is_initialized() {
    // 读取初始化标志
    return g_is_initialized;
}

// 以下为全局路径/标识的访问器
// 返回根目录引用，避免拷贝
const std::filesystem::path &log_root_directory() {
    // 直接返回内部静态变量
    return g_log_root_directory;
}

/**
 * @brief 返回本次运行的日志目录（logs/ 下的会话子目录），供外部写附加文件。
 */
// 返回引用，调用方只读
const std::filesystem::path &log_directory() {
    // 会话目录
    return g_log_directory;
}

/**
 * @brief 返回网络抓包文件路径（network_capture.bin 等），由网络模块在记录报文时使用。
 */
// 返回引用
const std::filesystem::path &network_capture_path() {
    // 抓包文件路径
    return g_network_capture_path;
}

/**
 * @brief 返回本次运行的唯一会话 ID（用于日志目录命名与抓包文件关联）。
 */
// 返回引用
const std::string &session_id() {
    // 会话 ID 字符串
    return g_session_id;
}

/**
 * @brief 把文本截断到 max_length，超出追加 "...(truncated)"。
 * @note 思路：长度不足直接返回副本；否则取前缀并加标记。
 */
// 默认上限 512，见头文件
std::string truncate_text(std::string_view text, std::size_t max_length) {
    // 长度未超限
    if (text.size() <= max_length) {
        // 由 string_view 构造独立副本
        return std::string(text);
    }
    // substr 取前缀，避免整串拷贝
    std::string truncated(text.substr(0, max_length));
    // 追加截断标记，提示阅读者
    truncated += "...(truncated)";
    // 返回截断结果
    return truncated;
}

}  // namespace RoboGo::logging
