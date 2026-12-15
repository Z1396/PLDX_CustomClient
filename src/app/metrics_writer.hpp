// metrics_writer.hpp：后台异步性能指标 JSONL 落盘与按大小轮转。
#pragma once

#include "app/perf_stats.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

namespace RoboGo::app::perf {

// 配置在启动时固定；所有路径大小均由上层完成校验。
struct MetricsWriterConfig {
    std::string path = "logs/metrics.jsonl";
    std::uint64_t max_bytes = 8 * 1024 * 1024;
    int backup_count = 3;
    std::size_t pending_capacity = 8;
};

class MetricsWriter {
public:
    MetricsWriter() = default;
    explicit MetricsWriter(MetricsWriterConfig config);
    ~MetricsWriter();

    MetricsWriter(const MetricsWriter &) = delete;
    MetricsWriter &operator=(const MetricsWriter &) = delete;
    MetricsWriter(MetricsWriter &&) = delete;
    MetricsWriter &operator=(MetricsWriter &&) = delete;

    // 启动后台线程；失败时返回 false，不影响应用运行。
    bool Start();
    // 停止接收新快照并等待后台 flush；可重复调用。
    void Stop();
    // 非阻塞提交：只复制 Metrics；待写队列满时丢最旧快照并增加 dropped。
    void Submit(const Metrics &metrics);

    [[nodiscard]] std::uint64_t dropped_snapshots() const {
        return dropped_snapshots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t write_failures() const {
        return write_failures_.load(std::memory_order_relaxed);
    }

    // 把快照转成单行 JSON（公开以便单元测试直接校验字段）。
    [[nodiscard]] static std::string ToJsonLine(const Metrics &metrics,
                                                std::int64_t unix_ms);

private:
    void Run();
    void WriteOne(const Metrics &metrics, std::int64_t unix_ms);
    void RotateIfNeeded(std::uint64_t incoming_bytes);

    MetricsWriterConfig config_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::pair<Metrics, std::int64_t>> pending_;
    std::thread thread_;
    std::ofstream output_;
    std::uint64_t current_bytes_ = 0;
    bool started_ = false;
    bool stopping_ = false;
    std::atomic<std::uint64_t> dropped_snapshots_{0};
    std::atomic<std::uint64_t> write_failures_{0};
};

}  // namespace RoboGo::app::perf
