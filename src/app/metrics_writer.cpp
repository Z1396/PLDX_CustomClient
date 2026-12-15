// metrics_writer.cpp：独立后台线程序列化并写 JSONL，主循环只提交快照。
#include "app/metrics_writer.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace RoboGo::app::perf {

namespace {

std::string JsonEscape(const std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const char character : value) {
        switch (character) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default: result += character; break;
        }
    }
    return result;
}

std::int64_t UnixMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
}

}  // namespace

MetricsWriter::MetricsWriter(MetricsWriterConfig config) : config_(std::move(config)) {}

MetricsWriter::~MetricsWriter() { Stop(); }

bool MetricsWriter::Start() {
    std::lock_guard lock(mutex_);
    if (started_) return true;
    stopping_ = false;
    try {
        thread_ = std::thread([this] { Run(); });
        started_ = true;
        return true;
    } catch (...) {
        SPDLOG_WARN("指标落盘线程启动失败 path={}", config_.path);
        return false;
    }
}

void MetricsWriter::Stop() {
    {
        std::lock_guard lock(mutex_);
        if (!started_ && !thread_.joinable()) return;
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard lock(mutex_);
    started_ = false;
    output_.close();
}

void MetricsWriter::Submit(const Metrics &metrics) {
    std::lock_guard lock(mutex_);
    if (stopping_ || !started_) return;
    if (pending_.size() >= config_.pending_capacity) {
        pending_.pop_front();
        dropped_snapshots_.fetch_add(1, std::memory_order_relaxed);
    }
    pending_.emplace_back(metrics, UnixMilliseconds());
    cv_.notify_one();
}

void MetricsWriter::Run() {
    while (true) {
        std::pair<Metrics, std::int64_t> item;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (pending_.empty()) {
                if (stopping_) break;
                continue;
            }
            item = std::move(pending_.front());
            pending_.pop_front();
        }
        WriteOne(item.first, item.second);
    }

    // 停止后把已接收的快照全部写完；不再接收新提交。
    while (true) {
        std::pair<Metrics, std::int64_t> item;
        {
            std::lock_guard lock(mutex_);
            if (pending_.empty()) break;
            item = std::move(pending_.front());
            pending_.pop_front();
        }
        WriteOne(item.first, item.second);
    }
    output_.flush();
}

std::string MetricsWriter::ToJsonLine(const Metrics &m, const std::int64_t unix_ms) {
    // 字段名保持稳定，供赛后 Python/jq 对比；不要在此输出 protobuf 或日志文本。
    char buffer[2048];
    const int written = std::snprintf(
            buffer, sizeof(buffer),
            "{\"ts_ms\":%lld,\"render_fps_1s\":%.3f,\"render_fps_5s\":%.3f,"
            "\"display_fps_1s\":%.3f,\"frame_ms\":%.4f,\"main_cpu_ms\":%.4f,"
            "\"present_wait_ms\":%.4f,\"ui_ms\":%.4f,\"upload_ms\":%.4f,"
            "\"convert_ms\":%.4f,\"decode_ms\":%.4f,\"frame_p95\":%.4f,"
            "\"main_cpu_p95\":%.4f,\"upload_p95\":%.4f,\"convert_p95\":%.4f,"
            "\"decode_p95\":%.4f,\"udp_queue\":%d,\"mqtt_queue\":%d,"
            "\"mqtt_queue_max\":%d,\"pool_in_use\":%d,\"dropped_frames\":%llu,"
            "\"upload_skipped\":%llu,\"upload_submits\":%llu,\"preconvert_dropped\":%llu,"
            "\"mqtt_merged\":%llu,\"mqtt_backpressure\":%llu,\"mqtt_stopped\":%llu,"
            "\"gpu_upload_ms\":%.4f,\"gpu_render_ms\":%.4f,"
            "\"rx_mbps_1s\":%.4f,\"decode_fps_1s\":%.3f,\"displayed_frames\":%llu}",
            static_cast<long long>(unix_ms), m.render_fps_1s, m.render_fps_5s,
            m.display_fps_1s, m.frame_ms, m.main_cpu_ms, m.present_wait_ms, m.ui_ms,
            m.upload_ms, m.convert_ms, m.decode_ms, m.frame_p95, m.main_cpu_p95,
            m.upload_p95, m.convert_p95, m.decode_p95, m.udp_queue, m.mqtt_queue,
            m.mqtt_queue_max, m.video_pool_in_use,
            static_cast<unsigned long long>(m.dropped_frames),
            static_cast<unsigned long long>(m.upload_skipped),
            static_cast<unsigned long long>(m.upload_submits),
            static_cast<unsigned long long>(m.preconvert_dropped),
            static_cast<unsigned long long>(m.mqtt_merged),
            static_cast<unsigned long long>(m.mqtt_backpressure),
            static_cast<unsigned long long>(m.mqtt_stopped), m.gpu_upload_ms,
            m.gpu_render_ms, m.rx_mbps_1s, m.decode_fps_1s,
            static_cast<unsigned long long>(m.displayed_frames));
    std::string line(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
    if (!line.empty() && line.back() == '}') line.pop_back();
    line += ",\"present_mode\":\"" + JsonEscape(m.present_mode) +
            "\",\"zero_copy\":\"" + JsonEscape(m.zero_copy_status) +
            "\",\"swapchain_images\":" + std::to_string(m.swapchain_images) + "}\n";
    return line;
}

void MetricsWriter::RotateIfNeeded(const std::uint64_t incoming_bytes) {
    if (config_.max_bytes == 0 || current_bytes_ + incoming_bytes <= config_.max_bytes) return;
    output_.close();
    std::error_code error;
    if (config_.backup_count > 0) {
        const auto oldest = config_.path + "." + std::to_string(config_.backup_count);
        std::filesystem::remove(oldest, error);
        for (int index = config_.backup_count - 1; index >= 1; --index) {
            const auto source = config_.path + "." + std::to_string(index);
            const auto target = config_.path + "." + std::to_string(index + 1);
            std::filesystem::rename(source, target, error);
            error.clear();
        }
        std::filesystem::rename(config_.path, config_.path + ".1", error);
    } else {
        std::filesystem::remove(config_.path, error);
    }
    error.clear();
    current_bytes_ = 0;
}

void MetricsWriter::WriteOne(const Metrics &metrics, const std::int64_t unix_ms) {
    if (!output_.is_open()) {
        std::error_code error;
        const std::filesystem::path path(config_.path);
        if (!path.parent_path().empty()) {
            std::filesystem::create_directories(path.parent_path(), error);
        }
        output_.open(path, std::ios::out | std::ios::app);
        if (!output_.is_open()) {
            if (write_failures_.fetch_add(1, std::memory_order_relaxed) == 0) {
                SPDLOG_WARN("指标 JSONL 打开失败 path={}，后续失败只计数", config_.path);
            }
            return;
        }
        current_bytes_ = static_cast<std::uint64_t>(std::filesystem::file_size(path, error));
        if (error) current_bytes_ = 0;
    }

    const std::string line = ToJsonLine(metrics, unix_ms);
    RotateIfNeeded(line.size());
    if (!output_.is_open()) output_.open(config_.path, std::ios::out | std::ios::trunc);
    if (!output_.is_open()) {
        write_failures_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    output_ << line;
    // 每秒一条，flush 让异常退出后仍保留最近记录；不调用 fsync，避免磁盘延迟放大。
    output_.flush();
    current_bytes_ += line.size();
    if (!output_) write_failures_.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace RoboGo::app::perf
