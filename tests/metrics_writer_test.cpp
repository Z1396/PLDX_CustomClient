// metrics_writer_test.cpp：JSONL 字段、异步 flush 与轮转测试。
//
// 测试策略：先对固定 Metrics 做同步序列化，检查关键字段和字符串转义；再向独立临时目录
// 提交超过单文件上限的记录，正常 Stop 等待异步线程排空，验证写失败计数、活动/备份文件、
// 每行 JSON 完整性以及 backup_count 下的最少保留数据。临时目录在结束时递归删除。
#include "app/metrics_writer.hpp"  // 被测 JSONL 写入器、配置和指标快照类型。

#include <chrono>    // 稳定时钟时间戳，用于生成唯一临时目录。
#include <cstdio>    // 输出失败信息与最终统计。
#include <filesystem>  // 创建目录、遍历轮转文件和递归清理。
#include <fstream>   // 逐行读取所有已写出的 JSONL 文件。
#include <string>    // JSON 文本、路径和行内容。
#include <thread>    // 预留线程支持；本用例通过 Stop 内部同步，不显式创建线程。

namespace {

int checks = 0;    // 断言总数。
int failures = 0;  // 失败数。

// 布尔断言：失败只记录不中止，保证轮转目录的检查尽量完整。
void Check(bool condition, const char *what) {
    ++checks;  // 累计断言。
    // 条件失败时累计失败并输出原因。
    if (!condition) {
        ++failures;                     // 条件失败时增加失败计数。
        std::printf("FAIL %s\n", what);  // 输出可检索的失败原因。
    }
}

// 验证一行 JSONL 的起止符、时间戳、关键计数、模式字段和引号转义。
void TestJson() {
    RoboGo::app::perf::Metrics metrics;  // 默认快照，随后只设置本用例关心的字段。
    metrics.render_fps_1s = 59.5;       // 验证一位小数与格式化输出。
    metrics.frame_ms = 16.25;           // 浮点帧耗时。
    metrics.main_cpu_ms = 6.5;          // 主线程 CPU 耗时。
    metrics.upload_skipped = 7;         // 上传跳过计数。
    metrics.upload_submits = 5;         // 上传提交计数。
    metrics.preconvert_dropped = 9;     // 转换前丢帧计数。
    metrics.present_mode = "mailbox";   // 普通字符串字段。
    metrics.zero_copy_status = "cpu\"fallback";  // 内含双引号，必须转义后才能形成合法 JSON。
    const std::string json = RoboGo::app::perf::MetricsWriter::ToJsonLine(metrics, 1234);  // 生成带换行的一行。
    Check(json.front() == '{' && json.back() == '\n', "json line delimiters");  // 必须是 { ... } 加行尾换行。
    Check(json.find("\"ts_ms\":1234") != std::string::npos, "timestamp");  // 注入的毫秒时间戳原样写入。
    Check(json.find("\"render_fps_1s\":59.500") != std::string::npos, "fps");  // 速率字段按三位小数格式化。
    Check(json.find("\"upload_skipped\":7") != std::string::npos, "upload skip");  // 验证跳过计数字段。
    Check(json.find("\"upload_submits\":5") != std::string::npos, "upload submits");  // 验证提交计数字段。
    Check(json.find("\"preconvert_dropped\":9") != std::string::npos, "preconvert drop");  // 验证丢帧字段。
    Check(json.find("\"present_mode\":\"mailbox\"") != std::string::npos, "present");  // 验证呈现模式字符串。
    Check(json.find("cpu\\\"fallback") != std::string::npos, "string escaping");  // 内部引号前必须有反斜杠。
}

// 验证异步写入、正常停止时 flush、按大小轮转以及备份文件中的行保持完整。
void TestAsyncAndRotate() {
    // 简化写入器类型引用。
    using RoboGo::app::perf::MetricsWriter;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();  // 唯一目录后缀，避免并发测试互踩。
    // 拼接本次测试专属临时目录路径。
    const auto directory = std::filesystem::temp_directory_path() /
                           ("robogo_metrics_test_" + std::to_string(stamp));  // 本次测试专属目录。
    std::filesystem::create_directories(directory);  // 创建临时目录；成功后由末尾清理。
    const auto path = directory / "metrics.jsonl";   // 当前活动 JSONL 文件路径。

    RoboGo::app::perf::MetricsWriterConfig config;  // 写入器配置。
    config.path = path.string();                   // 指定活动文件。
    config.max_bytes = 900;                        // 设小上限，使 12 条记录必然触发轮转。
    config.backup_count = 2;                       // 最多保留两个历史备份，更旧文件应被删除。
    MetricsWriter writer(config);                  // 构造时尚未启动后台写入线程。
    Check(writer.Start(), "writer starts");        // 启动应成功，失败则后续写入无意义。
    // 连续提交 12 条快照，超过 900 字节上限触发轮转。
    for (int i = 0; i < 12; ++i) {
        RoboGo::app::perf::Metrics metrics;              // 每条使用独立快照，模拟周期采样。
        metrics.frame_ms = static_cast<double>(i) + 1.0;  // 让记录内容随序号变化。
        metrics.upload_skipped = static_cast<unsigned>(i);  // 同时写入递增计数。
        writer.Submit(metrics);                          // 异步入队，不阻塞测试等待落盘。
    }
    writer.Stop();  // 停止接收并等待队列排空，确保随后读到全部已保留记录。
    Check(writer.write_failures() == 0, "no write failures");  // 正常临时目录中不应出现 IO 错误。
    Check(std::filesystem::exists(path), "active file exists");  // 当前活动文件必须存在。
    Check(std::filesystem::exists(path.string() + ".1"), "first rotation exists");  // 至少发生过一次轮转并保留 .1。

    std::size_t total_lines = 0;  // 统计活动文件和保留备份中的全部非空 JSON 行。
    // 遍历目录内所有文件，统计完整 JSON 行数。
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_regular_file()) continue;  // 只检查普通文件，忽略目录等其他条目。
        std::ifstream input(entry.path());      // 打开活动文件或某个轮转备份。
        std::string line;                       // 保存当前行。
        // 逐行读取文件内容。
        while (std::getline(input, line)) {
            // 跳过空行，仅统计有效记录。
            if (!line.empty()) {
                ++total_lines;  // 每个非空行代表一条已写出的快照。
                Check(line.front() == '{' && line.back() == '}', "rotated line is json object");  // 停止/轮转不能截断半行。
            }
        }
    }
    // backup_count=2 会主动删除更旧文件，因此不能要求 12 条全部保留；
    // 但停止前已写出的行必须完整，且至少跨一次轮转后仍有多个有效文件。
    Check(total_lines >= 2, "retained snapshots flushed across rotation");  // 至少保留两条完整记录，证明异步 flush 与轮转协同工作。
    std::error_code error;                            // 使用 error_code，清理失败不抛异常。
    std::filesystem::remove_all(directory, error);    // 递归删除活动文件、备份和临时目录。
}

}  // namespace

// 依次执行序列化与异步轮转测试。
int main() {
    TestJson();            // 先验证纯字符串序列化。
    TestAsyncAndRotate();  // 再验证真实文件、后台线程和清理流程。
    std::printf("metrics_writer: %d checks, %d failed\n", checks, failures);  // 输出统计。
    return failures == 0 ? 0 : 1;  // 失败时向 CTest 返回非 0。
}
