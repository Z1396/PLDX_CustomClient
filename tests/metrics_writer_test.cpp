// metrics_writer_test.cpp：JSONL 字段、异步 flush 与轮转测试。
#include "app/metrics_writer.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

int checks = 0;
int failures = 0;

void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

void TestJson() {
    RoboGo::app::perf::Metrics metrics;
    metrics.render_fps_1s = 59.5;
    metrics.frame_ms = 16.25;
    metrics.main_cpu_ms = 6.5;
    metrics.upload_skipped = 7;
    metrics.upload_submits = 5;
    metrics.preconvert_dropped = 9;
    metrics.present_mode = "mailbox";
    metrics.zero_copy_status = "cpu\"fallback";
    const std::string json = RoboGo::app::perf::MetricsWriter::ToJsonLine(metrics, 1234);
    Check(json.front() == '{' && json.back() == '\n', "json line delimiters");
    Check(json.find("\"ts_ms\":1234") != std::string::npos, "timestamp");
    Check(json.find("\"render_fps_1s\":59.500") != std::string::npos, "fps");
    Check(json.find("\"upload_skipped\":7") != std::string::npos, "upload skip");
    Check(json.find("\"upload_submits\":5") != std::string::npos, "upload submits");
    Check(json.find("\"preconvert_dropped\":9") != std::string::npos, "preconvert drop");
    Check(json.find("\"present_mode\":\"mailbox\"") != std::string::npos, "present");
    Check(json.find("cpu\\\"fallback") != std::string::npos, "string escaping");
}

void TestAsyncAndRotate() {
    using RoboGo::app::perf::MetricsWriter;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("robogo_metrics_test_" + std::to_string(stamp));
    std::filesystem::create_directories(directory);
    const auto path = directory / "metrics.jsonl";

    RoboGo::app::perf::MetricsWriterConfig config;
    config.path = path.string();
    config.max_bytes = 900;
    config.backup_count = 2;
    MetricsWriter writer(config);
    Check(writer.Start(), "writer starts");
    for (int i = 0; i < 12; ++i) {
        RoboGo::app::perf::Metrics metrics;
        metrics.frame_ms = static_cast<double>(i) + 1.0;
        metrics.upload_skipped = static_cast<unsigned>(i);
        writer.Submit(metrics);
    }
    writer.Stop();
    Check(writer.write_failures() == 0, "no write failures");
    Check(std::filesystem::exists(path), "active file exists");
    Check(std::filesystem::exists(path.string() + ".1"), "first rotation exists");

    std::size_t total_lines = 0;
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream input(entry.path());
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty()) {
                ++total_lines;
                Check(line.front() == '{' && line.back() == '}', "rotated line is json object");
            }
        }
    }
    // backup_count=2 会主动删除更旧文件，因此不能要求 12 条全部保留；
    // 但停止前已写出的行必须完整，且至少跨一次轮转后仍有多个有效文件。
    Check(total_lines >= 2, "retained snapshots flushed across rotation");
    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

}  // namespace

int main() {
    TestJson();
    TestAsyncAndRotate();
    std::printf("metrics_writer: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
