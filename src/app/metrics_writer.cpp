// metrics_writer.cpp：独立后台线程序列化并写 JSONL，主循环只提交快照。
// 线程模型：Submit 由主线程调用并只做有界入队；Run/WriteOne/RotateIfNeeded 只由后台线程调用。
// 文件流 output_ 与 current_bytes_ 不需要额外加锁，因为只有后台线程访问。
// 上下游：上游是主线程 Submit 的 Metrics 快照，下游是 JSONL 文件及按编号轮转的备份。
// 不变量：停止后不再接收新快照，但后台线程会排空停止前已入队数据；文件 IO 均在唯一写盘线程执行。

#include "app/metrics_writer.hpp"

// SPDLOG_WARN：线程创建或文件首次打开失败时告警。
#include <spdlog/spdlog.h>

// std::chrono::system_clock：生成 JSONL 的 Unix 毫秒时间戳。
#include <chrono>
// std::snprintf：高效率格式化主要数值字段到固定缓冲区。
#include <cstdio>
// std::filesystem：创建日志目录、查询大小、轮转重命名/删除。
#include <filesystem>
// std::error_code：文件系统操作不抛异常。
#include <system_error>

namespace RoboGo::app::perf {

// 匿名命名空间：仅本翻译单元使用的 JSON 转义与时间戳辅助函数。
namespace {

/**
 * @brief 转义 JSON 字符串中的特殊字符。
 * @param value 原始 UTF-8/ASCII 字符串。
 * @return 可安全放进 JSON 双引号内的文本（不含两侧引号）。
 * @note 只处理引号、反斜杠和常见控制字符；其他字节原样保留。
 */
std::string JsonEscape(const std::string_view value) {
    // 输出字符串，预留少量额外空间以容纳转义后的反斜杠。
    std::string result;
    // 预分配少量额外容量，减少反斜杠转义导致的字符串扩容。
    result.reserve(value.size() + 8);
    // 逐字节处理；范围 for 复制 char，不修改输入。
    for (const char character : value) {
        // 按字符选择转义形式。
        switch (character) {
            // 双引号前加反斜杠，避免提前结束 JSON 字符串。
            case '"': result += "\\\""; break;
            // 反斜杠自身需要转义。
            case '\\': result += "\\\\"; break;
            // 换行、回车、制表符转成 JSON 转义序列。
            case '\n': result += "\\n"; break;
            // 回车同样转义，避免原始控制字符破坏 JSONL 的单行结构。
            case '\r': result += "\\r"; break;
            // 制表符转义为两个字符，保持每行一条完整 JSON。
            case '\t': result += "\\t"; break;
            // 普通字符直接追加。
            default: result += character; break;
        }
    }
    // 返回转义结果。
    return result;
}

/**
 * @brief 获取当前 Unix 时间（毫秒）。
 * @return 自 1970-01-01 起的毫秒数。
 * @note 使用 system_clock 而非 steady_clock，因为该值要写入文件供外部工具按真实时间分析。
 */
std::int64_t UnixMilliseconds() {
    // time_since_epoch 转毫秒并取整数计数。
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   // 取系统时钟当前时刻的 Unix 时间。
                   std::chrono::system_clock::now().time_since_epoch())
            // 转为毫秒计数。
            .count();
}

}  // namespace

// 保存配置并移动到成员；此时尚未启动线程或打开文件。
MetricsWriter::MetricsWriter(MetricsWriterConfig config) : config_(std::move(config)) {}

// 析构时停止线程并 flush；Stop 可重复调用。
MetricsWriter::~MetricsWriter() { Stop(); }

/**
 * @brief 启动后台写盘线程。
 * @return true=已启动或本来就在运行；false=线程创建失败。
 * @note 文件并不在这里打开，而是在后台线程写第一条记录时懒打开。
 */
bool MetricsWriter::Start() {
    // 保护 started_/stopping_ 与线程创建过程。
    std::lock_guard lock(mutex_);
    // 已启动：幂等返回成功。
    if (started_) return true;
    // 清除可能由上一次 Stop 留下的停止标志，允许重新启动。
    stopping_ = false;
    // 捕获线程创建异常，避免指标功能影响主程序启动。
    try {
        // 创建后台线程，入口为本对象的 Run；对象必须存活到线程 join。
        thread_ = std::thread([this] { Run(); });
        // 只有线程创建成功后才标记 started_。
        started_ = true;
        // 线程已成功启动，向调用方返回成功。
        return true;
    // 线程构造失败的兜底分支。
    } catch (...) {
        // std::thread 构造失败（资源不足等）：告警并让应用继续运行。
        SPDLOG_WARN("指标落盘线程启动失败 path={}", config_.path);
        // 启动失败返回 false；调用方只记录告警并继续运行。
        return false;
    }
}

/**
 * @brief 停止接收新快照，唤醒并 join 后台线程，关闭文件。
 * @note 后台线程退出前会排空已经入队的快照。
 */
void MetricsWriter::Stop() {
    {
        // 修改停止状态需要与 Submit/Run 互斥。
        std::lock_guard lock(mutex_);
        // 从未启动且没有可 join 的线程：无需任何操作。
        if (!started_ && !thread_.joinable()) return;
        // 置停止标志；Submit 此后会直接丢弃新快照。
        stopping_ = true;
    }
    // 唤醒可能正在等待队列的后台线程。
    cv_.notify_all();
    // 等待后台线程排空队列并退出；不能在持有 mutex_ 时 join，否则线程无法取队列。
    if (thread_.joinable()) thread_.join();
    // 线程已退出，再次加锁清理状态并关闭文件。
    std::lock_guard lock(mutex_);
    // 标记未启动，便于重复 Stop 快速返回。
    started_ = false;
    // 关闭输出流；Run 末尾已 flush，这里再关闭确保资源释放。
    output_.close();
}

/**
 * @brief 主线程非阻塞提交一份指标快照。
 * @param metrics 要写入的快照；会复制到待写队列。
 * @note 队列满时丢弃最旧项而不是阻塞主循环；停止后直接拒绝。
 */
void MetricsWriter::Submit(const Metrics &metrics) {
    // 保护队列和运行状态。
    std::lock_guard lock(mutex_);
    // 正在停止或尚未启动：不接收数据。
    if (stopping_ || !started_) return;
    // 达到容量上限：先弹出最旧的一条，为最新快照腾位置。
    if (pending_.size() >= config_.pending_capacity) {
        // 丢弃最旧的待写快照，为最新数据腾出队列位置。
        pending_.pop_front();
        // 原子累计丢弃数，F12/测试可读取。
        dropped_snapshots_.fetch_add(1, std::memory_order_relaxed);
    }
    // 入队快照和当前 Unix 毫秒时间戳。
    pending_.emplace_back(metrics, UnixMilliseconds());
    // 唤醒一个等待中的后台线程。
    cv_.notify_one();
}

/**
 * @brief 后台线程主循环。
 * @note 正常运行时等待“队列非空或停止”；停止后再排空一次，最后 flush。
 */
void MetricsWriter::Run() {
    // 正常运行阶段反复等待并处理队列，直到停止且队列排空。
    while (true) {
        // 本次要写出的条目（快照 + 时间戳）。
        std::pair<Metrics, std::int64_t> item;
        {
            // unique_lock 支持条件变量 wait 时临时释放互斥量。
            std::unique_lock lock(mutex_);
            // 等到停止或队列非空；谓词同时处理虚假唤醒。
            cv_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            // 队列为空时，只有停止才退出；否则继续等待。
            if (pending_.empty()) {
                // 已停止且队列为空：退出正常消费循环，进入停止后的最终排空阶段。
                if (stopping_) break;
                // 虚假唤醒或队列仍空且未停止：回到条件变量等待。
                continue;
            }
            // 移动队首条目并弹出，缩短持锁时间。
            item = std::move(pending_.front());
            // 从队列移除已取出的队首，锁外再执行磁盘写入。
            pending_.pop_front();
        }
        // 锁外执行可能阻塞的磁盘 IO。
        WriteOne(item.first, item.second);
    }

    // 停止后把已接收的快照全部写完；不再接收新提交。
    while (true) {
        // 待写出的条目。
        std::pair<Metrics, std::int64_t> item;
        {
            // 停止阶段 Submit 已不再入队，但仍需与 Stop/其他状态访问互斥。
            std::lock_guard lock(mutex_);
            // 队列已空：排空完成。
            if (pending_.empty()) break;
            // 取出队首。
            item = std::move(pending_.front());
            // 最终排空阶段移除队首，避免重复写出同一条快照。
            pending_.pop_front();
        }
        // 锁外写盘。
        WriteOne(item.first, item.second);
    }
    // 确保最后一条记录交给操作系统；不调用 fsync。
    output_.flush();
}

/**
 * @brief 把指标快照序列化为单行 JSON。
 * @param m 指标快照。
 * @param unix_ms 记录时间戳（Unix 毫秒）。
 * @return JSON 行，末尾带换行。
 * @note 主要数值用 snprintf 固定保留位数；present/zero_copy 等字符串单独转义拼接。
 */
std::string MetricsWriter::ToJsonLine(const Metrics &m, const std::int64_t unix_ms) {
    // 字段名保持稳定，供赛后 Python/jq 对比；不要在此输出 protobuf 或日志文本。
    char buffer[2048];
    // 一次性格式化数值字段；written 为实际写入字符数（不含 '\0'）。
    const int written = std::snprintf(
            // 格式化输出缓冲区与大小。
            buffer, sizeof(buffer),
            // JSON 格式串续行：时间戳与渲染帧率。
            "{\"ts_ms\":%lld,\"render_fps_1s\":%.3f,\"render_fps_5s\":%.3f,"
            // JSON 格式串续行：显示帧率、帧耗时与主线程 CPU。
            "\"display_fps_1s\":%.3f,\"frame_ms\":%.4f,\"main_cpu_ms\":%.4f,"
            // JSON 格式串续行：present 等待、UI、上传与转换耗时。
            "\"present_wait_ms\":%.4f,\"ui_ms\":%.4f,\"upload_ms\":%.4f,"
            // JSON 格式串续行：编解码耗时与长尾分位。
            "\"convert_ms\":%.4f,\"decode_ms\":%.4f,\"frame_p95\":%.4f,"
            // JSON 格式串续行：主线程 CPU 与上传/转换/解码 P95。
            "\"main_cpu_p95\":%.4f,\"upload_p95\":%.4f,\"convert_p95\":%.4f,"
            // JSON 格式串续行：解码 P95、UDP 队列与 MQTT 队列。
            "\"decode_p95\":%.4f,\"udp_queue\":%d,\"mqtt_queue\":%d,"
            // JSON 格式串续行：MQTT 队列峰值、帧池占用与丢帧数。
            "\"mqtt_queue_max\":%d,\"pool_in_use\":%d,\"dropped_frames\":%llu,"
            // JSON 格式串续行：上传跳过/提交与预转换丢弃数。
            "\"upload_skipped\":%llu,\"upload_submits\":%llu,\"preconvert_dropped\":%llu,"
            // JSON 格式串续行：MQTT 合并、背压与停止拒绝数。
            "\"mqtt_merged\":%llu,\"mqtt_backpressure\":%llu,\"mqtt_stopped\":%llu,"
            // JSON 格式串续行：GPU 上传与渲染耗时。
            "\"gpu_upload_ms\":%.4f,\"gpu_render_ms\":%.4f,"
            // JSON 格式串结束：接收码率、解码帧率与显示帧数。
            "\"rx_mbps_1s\":%.4f,\"decode_fps_1s\":%.3f,\"displayed_frames\":%llu}",
            // 格式参数：Unix 毫秒与渲染帧率。
            static_cast<long long>(unix_ms), m.render_fps_1s, m.render_fps_5s,
            // 格式参数：显示帧率、整帧耗时、主线程 CPU 与 present 等待。
            m.display_fps_1s, m.frame_ms, m.main_cpu_ms, m.present_wait_ms, m.ui_ms,
            // 格式参数：UI、上传、转换与解码耗时。
            m.upload_ms, m.convert_ms, m.decode_ms, m.frame_p95, m.main_cpu_p95,
            // 格式参数：四项耗时 P95 与 UDP/MQTT 队列长度。
            m.upload_p95, m.convert_p95, m.decode_p95, m.udp_queue, m.mqtt_queue,
            // 格式参数：MQTT 队列峰值与帧池占用数。
            m.mqtt_queue_max, m.video_pool_in_use,
            // 格式参数：丢帧计数（按无符号 64 位输出）。
            static_cast<unsigned long long>(m.dropped_frames),
            // 格式参数：上传跳过计数。
            static_cast<unsigned long long>(m.upload_skipped),
            // 格式参数：上传提交计数。
            static_cast<unsigned long long>(m.upload_submits),
            // 格式参数：预转换丢弃计数。
            static_cast<unsigned long long>(m.preconvert_dropped),
            // 格式参数：MQTT 合并计数。
            static_cast<unsigned long long>(m.mqtt_merged),
            // 格式参数：MQTT 背压等待计数。
            static_cast<unsigned long long>(m.mqtt_backpressure),
            // 格式参数：MQTT 停止拒绝计数与 GPU 上传耗时。
            static_cast<unsigned long long>(m.mqtt_stopped), m.gpu_upload_ms,
            // 格式参数：GPU 渲染耗时、接收码率与解码帧率。
            m.gpu_render_ms, m.rx_mbps_1s, m.decode_fps_1s,
            // 格式参数：显示帧计数并结束格式化调用。
            static_cast<unsigned long long>(m.displayed_frames));
    // 用实际写入长度构造 string；失败或截断时按 0 处理，避免读取 buffer 尾部。
    std::string line(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
    // snprintf 的最后一个字段后已有 '}'，先移除它，再追加字符串字段。
    if (!line.empty() && line.back() == '}') line.pop_back();
    // 追加 present_mode、zero_copy（需要 JSON 转义）、交换链图像数，并重新闭合对象和加换行。
    line += ",\"present_mode\":\"" + JsonEscape(m.present_mode) +
            // 追加需要 JSON 转义的零拷贝状态文本。
            "\",\"zero_copy\":\"" + JsonEscape(m.zero_copy_status) +
            // 追加交换链实际图像数，关闭 JSON 对象并补换行。
            "\",\"swapchain_images\":" + std::to_string(m.swapchain_images) + "}\n";
    // 返回完整 JSONL 行。
    return line;
}

/**
 * @brief 在写入新记录前检查文件大小，必要时轮转。
 * @param incoming_bytes 即将写入的 JSON 行字节数。
 * @note backup_count>0 时按 .1/.2/... 逐级重命名；为 0 时直接删除旧文件。
 *       轮转后 current_bytes_ 清零，由后续写入重新累计。
 */
void MetricsWriter::RotateIfNeeded(const std::uint64_t incoming_bytes) {
    // 未配置上限，或写入后仍不超限：无需轮转。
    if (config_.max_bytes == 0 || current_bytes_ + incoming_bytes <= config_.max_bytes) return;
    // 关闭当前文件，之后才能安全重命名/删除。
    output_.close();
    // 文件系统错误统一由 error_code 接收，不影响后续新文件创建。
    std::error_code error;
    // 配置了正数备份数时执行逐级轮转；否则走直接删除分支。
    if (config_.backup_count > 0) {
        // 最老的备份编号最大；先删除它，为整体后移腾出位置。
        const auto oldest = config_.path + "." + std::to_string(config_.backup_count);
        // 先删除编号最大的最老备份，为后续编号后移腾出目标位置。
        std::filesystem::remove(oldest, error);
        // 从较老编号向较新编号倒序移动：.N-1 -> .N，避免覆盖尚未移动的文件。
        for (int index = config_.backup_count - 1; index >= 1; --index) {
            // 当前待移动备份的源文件名。
            const auto source = config_.path + "." + std::to_string(index);
            // 编号加一后的目标文件名。
            const auto target = config_.path + "." + std::to_string(index + 1);
            // 将较新的备份向后移动一位；源文件不存在属于正常情况。
            std::filesystem::rename(source, target, error);
            // 文件不存在等错误可忽略：可能本来就没有该备份；清除后继续。
            error.clear();
        }
        // 当前文件移动为 .1；失败也继续，后面会以 trunc 模式重新创建主文件。
        std::filesystem::rename(config_.path, config_.path + ".1", error);
    // backup_count 为 0：不保留历史备份。
    } else {
        // 不保留备份：直接删除当前指标文件。
        std::filesystem::remove(config_.path, error);
    }
    // 清除轮转中的非关键错误。
    error.clear();
    // 新主文件从 0 字节开始累计。
    current_bytes_ = 0;
}

/**
 * @brief 打开/轮转文件并写入一条 JSONL。
 * @param metrics 指标快照。
 * @param unix_ms 记录时间戳。
 * @note 打开失败只计数和首次告警；不会向主线程抛异常。
 */
void MetricsWriter::WriteOne(const Metrics &metrics, const std::int64_t unix_ms) {
    // 第一条记录或文件被外部关闭后，output_ 未打开，需要懒打开。
    if (!output_.is_open()) {
        // 文件系统错误码。
        std::error_code error;
        // 路径对象用于取父目录和查询大小。
        const std::filesystem::path path(config_.path);
        // 父目录非空时递归创建 logs/ 等目录。
        if (!path.parent_path().empty()) {
            // 递归创建指标文件的父目录；错误由 error_code 接收。
            std::filesystem::create_directories(path.parent_path(), error);
        }
        // 以追加模式打开，保留上次运行或已有文件内容。
        output_.open(path, std::ios::out | std::ios::app);
        // 目录创建后仍无法打开文件：本条记录只能丢弃。
        if (!output_.is_open()) {
            // 原子累计失败；只有第一次失败时打印警告，避免每秒刷日志。
            if (write_failures_.fetch_add(1, std::memory_order_relaxed) == 0) {
                // 仅首次打开失败输出警告，后续失败通过原子计数汇总。
                SPDLOG_WARN("指标 JSONL 打开失败 path={}，后续失败只计数", config_.path);
            }
            // 本条无法写入，直接返回。
            return;
        }
        // 追加打开后查询已有文件大小，保证后续轮转阈值包含历史内容。
        current_bytes_ = static_cast<std::uint64_t>(std::filesystem::file_size(path, error));
        // 查询失败（例如文件刚被删除）时按 0 处理。
        if (error) current_bytes_ = 0;
    }

    // 先序列化，得到准确行长度供轮转判断。
    const std::string line = ToJsonLine(metrics, unix_ms);
    // 若加上本行会超限，先轮转；轮转后 output_ 处于关闭状态。
    RotateIfNeeded(line.size());
    // 轮转或文件被关闭后重新打开；trunc 会创建新主文件。
    if (!output_.is_open()) output_.open(config_.path, std::ios::out | std::ios::trunc);
    // 重新打开仍失败：计数并放弃本条。
    if (!output_.is_open()) {
        // 原子累计本次写盘失败，供性能诊断或测试读取。
        write_failures_.fetch_add(1, std::memory_order_relaxed);
        // 放弃当前快照，避免在输出流不可用时继续写入。
        return;
    }
    // 写入一整行。
    output_ << line;
    // 每秒一条，flush 让异常退出后仍保留最近记录；不调用 fsync，避免磁盘延迟放大。
    output_.flush();
    // 累计实际写入字节数（即使流随后失败，也只影响轮转估算）。
    current_bytes_ += line.size();
    // 流状态变差（磁盘满等）时累计写失败。
    if (!output_) write_failures_.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace RoboGo::app::perf
