// metrics_writer.hpp：后台异步性能指标 JSONL 落盘与按大小轮转。
// 上游：主线程定期生成的 perf::Metrics 快照；下游：logs/metrics.jsonl 及 .1/.2 等备份文件。
// 线程模型：Submit 由主线程调用并只做有界入队；唯一后台线程负责序列化、写文件和轮转。
// 关键不变量：pending_/started_/stopping_ 由 mutex_ 保护；文件流只在后台线程访问。
// 队列满时丢最旧快照而不阻塞主循环；Stop 停止接收新数据，但会排空已入队记录。
// metrics_writer.hpp：后台异步性能指标 JSONL 落盘与按大小轮转。
// 线程模型：主线程调用 Submit 非阻塞入队；唯一后台线程负责序列化、写文件和轮转。
// 关键不变量：pending_/started_/stopping_ 由 mutex_ 保护；文件流只在后台线程访问。
#pragma once

// Metrics 快照结构与性能统计接口。
#include "app/perf_stats.hpp"

// 原子计数：丢弃数、写失败数。
#include <atomic>
// 条件变量：后台线程等待新快照或停止信号。
#include <condition_variable>
// std::size_t：待写队列容量。
#include <cstddef>
// 固定宽度整数：文件大小、时间戳和计数。
#include <cstdint>
// std::deque：先进先出的待写快照队列。
#include <deque>
// std::ofstream：只由后台线程使用的输出文件流。
#include <fstream>
// std::mutex：保护队列与运行状态。
#include <mutex>
// std::string：路径。
#include <string>
// std::thread：后台写盘线程。
#include <thread>

namespace RoboGo::app::perf {

// 配置在启动时固定；所有路径大小均由上层完成校验。
struct MetricsWriterConfig {
    // JSONL 文件路径；相对路径相对于进程工作目录。
    std::string path = "logs/metrics.jsonl";
    // 单个文件达到该字节数后轮转。
    std::uint64_t max_bytes = 8 * 1024 * 1024;
    // 最多保留的历史备份文件数。
    int backup_count = 3;
    // 内存中待写快照队列上限；满时丢最旧，避免磁盘慢拖垮主线程。
    std::size_t pending_capacity = 8;
};

/**
  * @brief 后台指标写入器：接收快照队列并由单线程写 JSONL。
  * @note 对象不可拷贝或移动，因为内部持有线程、互斥量和文件流。
  *       Start 后由后台线程消费；Stop 可重复调用，析构会自动停止。
  */
class MetricsWriter {
// 公共接口。
public:
    // 默认构造不启动线程；通常使用带配置的构造函数。
    MetricsWriter() = default;
    // 保存配置；此时尚未创建目录、打开文件或启动线程。
    explicit MetricsWriter(MetricsWriterConfig config);
    // 析构调用 Stop，确保后台线程退出并尽量 flush。
    ~MetricsWriter();

    // 持有线程和文件流，禁止拷贝/移动，避免重复析构。
    MetricsWriter(const MetricsWriter &) = delete;
    // 禁止拷贝赋值：两个对象共享同一线程/文件语义会导致重复停止或析构。
    MetricsWriter &operator=(const MetricsWriter &) = delete;
    // 禁止移动构造：线程入口和条件变量依赖稳定的对象地址。
    MetricsWriter(MetricsWriter &&) = delete;
    // 禁止移动赋值：理由同移动构造。
    MetricsWriter &operator=(MetricsWriter &&) = delete;

    /**
     * @brief 启动后台写盘线程并打开文件。
     * @return true=启动成功；false=目录创建或文件打开失败，不影响应用运行。
     * @note 重复启动的行为由实现保证；调用方通常只调用一次。
     */
    bool Start();
    // 停止接收新快照并等待后台 flush；可重复调用。
    void Stop();
    /**
     * @brief 非阻塞提交一份指标快照。
     * @param metrics 主线程生成的快照，会复制进队列。
     * @note 待写队列满时丢弃最旧快照并增加 dropped，绝不等待磁盘。
     */
    void Submit(const Metrics &metrics);

    // 因队列满而丢弃的快照数；relaxed 原子读，仅用于诊断。
    [[nodiscard]] std::uint64_t dropped_snapshots() const {
        // relaxed 读取丢弃计数；该值只用于诊断，不参与队列同步。
        return dropped_snapshots_.load(std::memory_order_relaxed);
    }
    // 写盘失败次数；relaxed 原子读。
    [[nodiscard]] std::uint64_t write_failures() const {
        // relaxed 读取写失败计数；该值不用于同步文件状态。
        return write_failures_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 把快照转成单行 JSON。
     * @param metrics 待序列化快照。
     * @param unix_ms 写入记录的 Unix 时间戳（毫秒）。
     * @return 不含换行符的 JSON 文本。
     * @note 公开静态接口以便单元测试直接校验字段，不触碰文件系统。
     */
    [[nodiscard]] static std::string ToJsonLine(const Metrics &metrics,
                                                // 参数续行：Unix 毫秒时间戳。
                                                std::int64_t unix_ms);

// 私有实现区：后台线程、文件流和队列状态不暴露给调用方。
private:
    // 后台线程主循环：等待队列、取出快照、写盘并响应停止。
    void Run();
    // 序列化并写入一条快照，必要时先轮转。
    void WriteOne(const Metrics &metrics, std::int64_t unix_ms);
    // 若写入 incoming_bytes 会超过上限，则关闭当前文件并按备份数轮转。
    void RotateIfNeeded(std::uint64_t incoming_bytes);

    // 启动时固定的配置，后台线程只读。
    MetricsWriterConfig config_;
    // 保护 pending_、started_、stopping_ 和文件相关状态的互斥量。
    std::mutex mutex_;
    // 后台线程在队列为空时等待，Submit/Stop 负责通知。
    std::condition_variable cv_;
    // 待写队列：每项为指标快照和提交时刻的 Unix 毫秒时间戳。
    std::deque<std::pair<Metrics, std::int64_t>> pending_;
    // 唯一后台写盘线程。
    std::thread thread_;
    // 当前 JSONL 输出流；只在 Run/WriteOne 所在后台线程访问。
    std::ofstream output_;
    // 当前文件已写入字节数，用于轮转判断。
    std::uint64_t current_bytes_ = 0;
    // 是否已成功启动；受 mutex_ 保护。
    bool started_ = false;
    // 是否正在停止；置位后不再接受新快照，后台排空已有队列后退出。
    bool stopping_ = false;
    // 队列满导致的丢弃总数。
    std::atomic<std::uint64_t> dropped_snapshots_{0};
    // 文件写入/打开失败总数。
    std::atomic<std::uint64_t> write_failures_{0};
};

}  // namespace RoboGo::app::perf
