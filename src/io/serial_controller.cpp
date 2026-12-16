// serial_controller.cpp：RS232 串口控制器的实现——打开端口、异步读取、按帧解析、掉线重连。
//
// 2027 规则背景：官方取消了「自定义控制器」这一独立设备类别，操作间只提供 RJ45，
// 协议也删除了 0x0302/0x0306/0x0309。手柄只能作为自定义终端自己的输入外设，
// 所以这里读的不是「官方控制器链路」，而是一条完全私有的串口连线。
// 上游：USB 转串口/RS232 设备；下游：referee::FrameParser 与注册的帧回调。
// 线程模型：Asio 操作和 parser_ 只在 io_context 的 IO 线程执行；Start/Stop、
//           原子统计和 last_error_ 查询可由主线程调用，错误文本由互斥锁保护。
// 不变量：running_ 表示用户是否启用（含重连等待），open_ 只表示句柄是否打开；
//         Stop 后不再安排读取或重连，所有退出路径都关闭端口并释放异步操作。
//
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <boost/asio.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
// [/pch-split]
#include "io/serial_controller.hpp"
// SPDLOG_INFO/WARN/ERROR 日志宏
#include "logging/logging.hpp"
// 进入网络 IO 命名空间
namespace RoboGo::io {

// 匿名命名空间：仅本翻译单元使用的错误说明与十六进制格式化工具。
namespace {

/**
 * @brief 把串口打开失败的常见原因翻译成现场可执行的提示。
 * @param message 系统错误文本。
 * @return 带排查建议的说明。
 */
std::string DescribeOpenFailure(const std::string &message) {
    // 保留系统原始错误，并追加设备号、驱动和端口占用三项现场排查建议。
    return message + "（检查：① 设备管理器中确认 COM 号；② USB 转串口驱动是否装好；"
                     // 错误提示文本续行：排查串口占用问题。
                     "③ 该 COM 口是否已被官方客户端或串口助手占用）";
}

/**
 * @brief 把一段字节转成十六进制文本（最多 max_bytes 个，超出用 "..." 表示）。
 * @param data 字节首地址；bytes 总字节数；max_bytes 本次最多打印多少。
 * @return 形如 "A5 1E 00 07 ..." 的文本。
 */
std::string BytesToHex(const std::uint8_t *data, const std::size_t bytes, const std::size_t max_bytes) {
    // 十六进制字符表：高四位和低四位都直接用作下标。
    static constexpr char kHexDigits[] = "0123456789ABCDEF";
    // 实际打印数量
    const std::size_t count = bytes < max_bytes ? bytes : max_bytes;
    // 累积格式化文本。
    std::string text;
    // 每字节预计两个 hex 字符加一个空格，预分配减少日志热路径扩容。
    text.reserve(count * 3);
    // 只遍历允许打印的前缀，不读取 max_bytes 之外的数据。
    for (std::size_t i = 0; i < count; ++i) {
        // 首字节前不加空格，后续字节之间插入一个分隔空格。
        if (!text.empty()) {
            // 已有前一个字节的文本，先插入分隔空格。
            text.push_back(' ');
        }
        // 高四位
        text.push_back(kHexDigits[data[i] >> 4]);
        // 低四位
        text.push_back(kHexDigits[data[i] & 0x0Fu]);
    }
    // 原始长度超过打印上限时追加省略标记，明确日志并非完整数据报。
    if (bytes > max_bytes) {
        // 追加截断标记，提示日志只展示了前缀。
        text += " ...";
    }
    // 返回可供 SPDLOG 同步格式化的字符串。
    return text;
}

}  // namespace

/**
 * @brief 构造：只保存参数，不打开端口。
 * @note 为什么不在构造函数里打开：构造发生在主线程、io_context 还没开始跑，
 *       把打开动作放到 Start() 里，失败也能走统一的重连逻辑。
 */
SerialController::SerialController(boost::asio::io_context &io_context,
                                   // 参数续行：串口设备名。
                                   std::string port_name,
                                   // 参数续行：波特率。
                                   const int baud_rate,
                                   // 参数续行：帧回调。
                                   FrameHandler on_frame)
    // 共用主程序的执行上下文
    : io_context_(io_context),
      // 端口名
      port_name_(std::move(port_name)),
      // 波特率
      baud_rate_(baud_rate),
      // 帧回调
      on_frame_(std::move(on_frame)),
      // 串口绑定同一个 io_context
      port_(io_context_),
      // 重连定时器同样绑定
      reopen_timer_(io_context_) {}

/**
 * @brief 析构：确保端口关闭、定时器取消。
 */
SerialController::~SerialController() {
    // 幂等；即使外部忘了停，这里也会兜住
    Stop();
}

/**
 * @brief 启动串口读取。
 */
void SerialController::Start() {
    // 原子地把启用标志置 true，并取得之前的值。
    // 已启动则不重复打开
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        // 之前已经是 true：本次 Start 是重复调用，不再次打开端口。
        return;
    }
    // 首次启用时记录目标设备与波特率，随后进入统一打开/重连流程。
    SPDLOG_INFO("串口控制器已启用 port={} baud={}", port_name_, baud_rate_);
    // 立即尝试打开
    OpenAndRead();
}

/**
 * @brief 停止串口读取并关闭端口。
 */
void SerialController::Stop() {
    // 原子清除启用标志并读取旧值，使 IO 回调和重连定时器能够停止后续动作。
    // 未启动或已停止
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        // 已经停止：保持幂等，不重复取消、关闭或打印停止统计。
        return;
    }
    // 取消可能挂起的重连定时器。
    // 注意：本项目在 pch.hpp 里定义了 BOOST_ASIO_NO_DEPRECATED，带 error_code 的 cancel 重载已被移除，
    // 只能用无参版本；定时器取消不会失败，无需错误处理。
    reopen_timer_.cancel();
    // 关闭端口：挂起的 async_read_some 会以 operation_aborted 返回
    ClosePort();
    // 停止时输出累计统计；各原子值使用 relaxed 读取，仅用于日志观测。
    SPDLOG_INFO("串口控制器已停止 port={} frames={} crc_errors={} dropped_bytes={} read_errors={}",
                // 日志参数：串口设备名。
                port_name_,
                // 日志参数：累计帧数。
                frame_count_.load(std::memory_order_relaxed),
                // 日志参数：累计 CRC 错误数。
                crc_errors_.load(std::memory_order_relaxed),
                // 日志参数：累计丢弃字节数。
                dropped_bytes_.load(std::memory_order_relaxed),
                // 日志参数：累计读取错误数。
                read_errors_.load(std::memory_order_relaxed));
}

/**
 * @brief 查询是否处于已启用状态（重连等待期间仍为 true）。
 */
bool SerialController::IsRunning() const {
    // acquire 读取启用状态；true 也包含等待重连的时间段。
    return running_.load(std::memory_order_acquire);
}

/**
 * @brief 查询端口当前是否真的打开。
 */
bool SerialController::IsOpen() const {
    // acquire 读取实际句柄状态；与 running_ 分开表示“已启用但暂时断开”。
    return open_.load(std::memory_order_acquire);
}

/**
 * @brief 返回端口名（日志/界面展示用）。
 */
std::string SerialController::PortName() const {
    // 构造后不再修改，按值返回无竞争
    return port_name_;
}

/**
 * @brief 返回最近一次错误文本。
 */
std::string SerialController::LastError() const {
    // 与 IO 线程写入互斥
    std::lock_guard<std::mutex> lock(error_mutex_);
    // 加锁复制错误文本，返回后调用方不再访问共享字符串。
    return last_error_;
}

/**
 * @brief 取统计快照。
 */
SerialController::Stats SerialController::Snapshot() const {
    // 默认构造全零快照，再逐字段填入原子计数器。
    Stats stats;
    // 已完整解析并分发的帧数。
    stats.frames = frame_count_.load(std::memory_order_relaxed);
    // parser 累计的 CRC/长度校验失败次数。
    stats.crc_errors = crc_errors_.load(std::memory_order_relaxed);
    // 重同步/截断丢弃的字节数。
    stats.dropped_bytes = dropped_bytes_.load(std::memory_order_relaxed);
    // 非主动中止的读取错误次数。
    stats.read_errors = read_errors_.load(std::memory_order_relaxed);
    // 已安排或执行的重连尝试计数。
    stats.reopen_count = reopen_count_.load(std::memory_order_relaxed);
    // 返回独立值对象，UI 可在锁外继续使用。
    return stats;
}

/**
 * @brief 开关原始字节日志。
 */
void SerialController::EnableRawByteLog(const bool enabled) {
    // relaxed 原子开关只影响后续读完成回调，不参与对象生命周期同步。
    raw_byte_log_.store(enabled, std::memory_order_relaxed);
    // 重新计数，便于换设备后重新观察
    raw_bytes_logged_.store(0, std::memory_order_relaxed);
}

/**
 * @brief 打开端口并开始异步读取；失败则安排重连。
 * @note 思路：先关掉可能残留的句柄，再 open；五项串口参数逐个设置（8N1、无流控），
 *       成功后清空解析器（丢弃上一轮可能残留的半帧），最后投递第一次读。
 */
void SerialController::OpenAndRead() {
    // 已被 Stop
    if (!running_.load(std::memory_order_acquire)) {
        // 停止后的定时器或残留调用不得重新打开端口。
        return;
    }

    // Asio 错误码接收打开和参数设置结果，避免这些重载抛异常。
    boost::system::error_code ec;
    // 关掉上次可能没关干净的句柄
    ClosePort();
    // 打开串口（Linux 下使用 /dev/tty* 设备路径）
    port_.open(port_name_, ec);
    // 打开失败：设备未插、COM 号错、被占用
    if (ec) {
        // 在系统错误后追加现场排查建议，并保存给 UI 查询。
        const std::string reason = DescribeOpenFailure(ec.message());
        // 保存完整排查提示，供界面或后续诊断读取。
        SetLastError(reason);
        // 日志节流：前 3 次用 WARN，之后降为 DEBUG（Release 下整条编译掉）。
        // 否则 COM 号写错时，每 2 秒一条会在一小时的备赛里把日志刷满。
        if (reopen_count_.load(std::memory_order_relaxed) < 3) {
            // 前几次失败用 WARN 提醒接线、驱动和占用问题。
            SPDLOG_WARN("串口打开失败 port={} error={}（{} 秒后重试）",
                        // 日志参数：设备名、错误原因与重开延迟（秒）。
                        port_name_, reason, kReopenDelay.count() / 1000);
        // 第四次及以后打开失败进入日志降级分支。
        } else {
            // 持续失败后降级为 DEBUG，避免周期性重试淹没其他日志。
            SPDLOG_DEBUG("串口仍无法打开 port={} error={}", port_name_, reason);
        }
        // 安排下一次重试
        ScheduleReopen();
        // 本次没有可用句柄，不再设置参数或投递读取。
        return;
    }

    // 串口参数：115200 / 8 数据位 / 1 停止位 / 无校验 / 无流控 —— 与旧控制器固件一致。
    port_.set_option(boost::asio::serial_port_base::baud_rate(baud_rate_), ec);
    // 波特率设置失败需要显式记录，但当前实现仍继续尝试其余参数和读取。
    if (ec) {
        // 保存设置错误文本，并输出包含目标波特率的警告。
        SetLastError(ec.message());
        // 单独警告波特率设置失败，便于识别设备不支持请求波特率或驱动异常。
        SPDLOG_WARN("串口设置波特率失败 port={} baud={} error={}", port_name_, baud_rate_, ec.message());
    }
    // 数据位固定为 8；后续停止位、校验位和流控共用 ec 接收结果。
    port_.set_option(boost::asio::serial_port_base::character_size(8), ec);
    // 停止位固定为 1。
    port_.set_option(boost::asio::serial_port_base::stop_bits(
                             // 串口参数续行：1 位停止位。
                             boost::asio::serial_port_base::stop_bits::one), ec);
    // 校验方式固定为 none，即 8N1 中的 N。
    port_.set_option(boost::asio::serial_port_base::parity(
                             // 串口参数续行：无校验。
                             boost::asio::serial_port_base::parity::none), ec);
    // 不使用硬件/软件流控，避免私有三线连接因流控等待而停读。
    port_.set_option(boost::asio::serial_port_base::flow_control(
                             // 串口参数续行：无流控。
                             boost::asio::serial_port_base::flow_control::none), ec);

    // 新连接从干净状态开始，避免把旧半帧接上去
    parser_.Clear();
    // release 发布“句柄已打开”的状态，供其他线程通过 acquire 读取。
    open_.store(true, std::memory_order_release);
    // 清除上一次打开/读取错误，表示当前打开流程已完成。
    SetLastError("");
    // 记录实际使用的串口参数，便于核对固件配置。
    SPDLOG_INFO("串口已打开 port={} baud={}（8N1，无流控）", port_name_, baud_rate_);
    // 投递第一次异步读
    DoRead();
}

/**
 * @brief 投递一次异步读。
 */
void SerialController::DoRead() {
    // 已停止或端口已关
    if (!running_.load(std::memory_order_acquire) || !port_.is_open()) {
        // 不向关闭的句柄投递读取，避免无效异步操作。
        return;
    }
    // 以整个 read_buffer_ 作为可写区间发起一次异步读；实际字节数由回调参数给出。
    port_.async_read_some(boost::asio::buffer(read_buffer_),
                          // 读取回调 lambda 参数续行：错误码与读取字节数。
                          [this](const boost::system::error_code &ec, const std::size_t bytes) {
                              // 统一在 HandleRead 里处理错误与解析
                              HandleRead(ec, bytes);
                          // 读取回调 lambda 结束。
                          });
}

/**
 * @brief 读完成回调：解析帧、分发回调，然后继续下一次读。
 * @param ec 错误码；bytes 本次读到的字节数。
 */
void SerialController::HandleRead(const boost::system::error_code &ec, const std::size_t bytes) {
    // Stop() 主动关闭导致的中断
    if (!running_.load(std::memory_order_acquire)) {
        // 用户已停止，回调不得再关闭、重连或投递下一次读取。
        return;
    }
    // 非空错误码表示读取失败或句柄被取消。
    if (ec) {
        // 主动关闭，不算故障
        if (ec == boost::asio::error::operation_aborted) {
            // 操作被取消且仍处于启用状态时也不重连，避免取消与重连竞争；
            // 当前实现中 Stop 会先清除 running_，通常已在上方提前返回。
            return;
        }
        // 原子累计真实读错误，供 UI 健康度展示。
        read_errors_.fetch_add(1, std::memory_order_relaxed);
        // 保存系统错误文本，便于主线程查询。
        SetLastError(ec.message());
        // 输出读错误与即将重连的间隔，随后关闭损坏句柄。
        SPDLOG_WARN("串口读取失败 port={} error={}（{} 秒后重连）",
                    // 日志参数：设备名、错误文本与重开延迟（秒）。
                    port_name_, ec.message(), kReopenDelay.count() / 1000);
        // 关掉坏掉的句柄
        ClosePort();
        // 安排重连
        ScheduleReopen();
        // 错误路径不再继续 DoRead，等待定时器重新打开端口。
        return;
    }

    // 成功读取且确有数据时才进行日志、解析和分发。
    if (bytes > 0) {
        // 原始字节日志：只在 --serial-raw 时打开，累计打印前 256 字节。
        // 它比帧级日志更底层——即使固件完全不用 0xA5 帧，也能看到「到底有没有数据」。
        if (raw_byte_log_.load(std::memory_order_relaxed)
            // 条件续行：原始字节日志未满 256 条。
            && raw_bytes_logged_.load(std::memory_order_relaxed) < 256) {
            // 最多格式化前 64 字节，但日志中的 len 是本次实际读取长度。
            SPDLOG_INFO("串口原始字节 len={} data=[{}]",
                        // 日志参数：读取字节数与十六进制摘要（最多 64 字节）。
                        bytes, BytesToHex(read_buffer_.data(), bytes, 64));
            // 按实际读取字节累计；超过 256 后关闭后续原始日志，避免长期刷屏。
            raw_bytes_logged_.fetch_add(bytes, std::memory_order_relaxed);
        }

        // 喂给增量解析器
        parser_.Push(std::span<const std::uint8_t>(read_buffer_.data(), bytes));
        // 把解析器内部计数同步到原子量，UI 线程才能安全读取
        crc_errors_.store(parser_.CrcErrors(), std::memory_order_relaxed);
        // 同步重同步/截断丢弃字节数。
        dropped_bytes_.store(parser_.DroppedBytes(), std::memory_order_relaxed);

        // 复用同一个 Frame 接收 Pop 结果；每次 Pop 会移动覆盖其内容。
        referee::Frame frame;
        // 一次读可能包含多帧
        while (parser_.Pop(frame)) {
            // 每成功取出一帧，原子累计完整帧数量。
            frame_count_.fetch_add(1, std::memory_order_relaxed);
            // 回调已注册才分发
            if (on_frame_) {
                // 在 IO 线程同步回调；上层不得阻塞或长时间占用该执行上下文。
                on_frame_(frame);
            }
        }
    }
    // 继续读下一批
    DoRead();
}

/**
 * @brief 安排一次延迟重连。
 */
void SerialController::ScheduleReopen() {
    // 已停止就不再排
    if (!running_.load(std::memory_order_acquire)) {
        // 已停止：不再创建新的重连定时器。
        return;
    }
    // 每次安排重连都累加尝试次数，用于日志节流和统计。
    reopen_count_.fetch_add(1, std::memory_order_relaxed);
    // 2 秒后重试，避免忙等
    reopen_timer_.expires_after(kReopenDelay);
    // 异步等待到期；定时器对象与回调均绑定当前 io_context。
    reopen_timer_.async_wait([this](const boost::system::error_code &ec) {
        // 被取消或已停止
        if (ec || !running_.load(std::memory_order_acquire)) {
            // 定时器取消、发生错误或用户停止时不再重开端口。
            return;
        }
        // 只在前几次提示，避免刷屏
        if (reopen_count_.load(std::memory_order_relaxed) <= 3) {
            // 前三次重连使用 INFO，便于现场确认自动恢复正在进行。
            SPDLOG_INFO("串口尝试重连 port={}", port_name_);
        // 重连次数超过前三次后进入 DEBUG 日志分支。
        } else {
            // 第四次及以后的周期重连降为 DEBUG。
            // 持续失败后的周期重连降为 DEBUG。
            SPDLOG_DEBUG("串口仍在重连 port={}", port_name_);
        }
        // 重新打开
        OpenAndRead();
    // 关闭回调 lambda 结束。
    });
}

/**
 * @brief 关闭端口（可在主线程调用）。
 * @note Asio 允许从其它线程 close 正在读的句柄，挂起的读会立刻以 operation_aborted 返回。
 */
void SerialController::ClosePort() {
    // 先发布“未打开”状态，再执行实际 close，避免 UI 在关闭期间误判可用。
    open_.store(false, std::memory_order_release);
    // 接收 close 的错误码，不让关闭异常穿出停止/错误处理路径。
    boost::system::error_code ec;
    // 仅对已打开句柄调用 close，未打开时保持幂等。
    if (port_.is_open()) {
        // 忽略关闭错误：句柄可能已被系统回收
        port_.close(ec);
    }
}

/**
 * @brief 记录最近一次错误文本。
 */
void SerialController::SetLastError(std::string message) {
    // 与 LastError 的复制操作互斥，保护主线程和 IO 线程共享的字符串。
    std::lock_guard<std::mutex> lock(error_mutex_);
    // 移动保存错误文本；空字符串表示清除错误。
    last_error_ = std::move(message);
}

}  // namespace RoboGo::io
