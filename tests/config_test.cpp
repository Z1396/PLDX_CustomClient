// config_test.cpp：性能参数解析、范围校验与配置往返保留的独立测试。
#include "app/config.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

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

class WorkingDirectoryGuard {
public:
    WorkingDirectoryGuard() {
        std::error_code error;
        original_ = std::filesystem::current_path(error);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        temporary_ = std::filesystem::temp_directory_path() /
                     ("robogo_config_test_" + std::to_string(stamp));
        std::filesystem::remove_all(temporary_, error);
        std::filesystem::create_directories(temporary_, error);
        std::filesystem::current_path(temporary_, error);
    }

    ~WorkingDirectoryGuard() {
        std::error_code error;
        std::filesystem::current_path(original_, error);
        std::filesystem::remove_all(temporary_, error);
    }

    std::filesystem::path config_path() const { return temporary_ / "config.toml"; }

private:
    std::filesystem::path original_;
    std::filesystem::path temporary_;
};

void WriteFile(const std::filesystem::path &path, const std::string &content) {
    std::ofstream output(path, std::ios::trunc);
    output << content;
}

std::string ReadFile(const std::filesystem::path &path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void TestSanitize() {
    using RoboGo::app::PerformanceSettings;
    using RoboGo::app::SanitizePerformanceSettings;

    PerformanceSettings settings;
    settings.video_ring_size = 2;
    settings.video_drop_watermark = 9;
    settings.upload_wait_ms = 4.0;
    settings.present_mode = "vsync";
    settings.swapchain_min_images = 9;
    settings.mqtt_queue_capacity = 0;
    settings.mqtt_messages_per_frame = 0;
    settings.metrics_interval_ms = 10;
    settings.metrics_max_bytes = 1;
    settings.metrics_backup_count = 99;
    settings.video_zero_copy = "maybe";
    std::vector<std::string> warnings;
    const auto valid = SanitizePerformanceSettings(settings, &warnings, "test");
    Check(valid.video_ring_size == 4, "ring size fallback");
    Check(valid.video_drop_watermark == 2, "drop watermark fallback");
    Check(valid.upload_wait_ms == 1.0, "upload wait fallback");
    Check(valid.present_mode == "fifo", "present mode fallback");
    Check(valid.swapchain_min_images == 2, "swapchain images fallback");
    Check(valid.mqtt_queue_capacity == 4096, "mqtt capacity fallback");
    Check(valid.mqtt_messages_per_frame == 2048, "mqtt frame budget fallback");
    Check(valid.metrics_interval_ms == 1000, "metrics interval fallback");
    Check(valid.metrics_max_bytes == 8 * 1024 * 1024, "metrics size fallback");
    Check(valid.metrics_backup_count == 3, "metrics backup fallback");
    Check(valid.video_zero_copy == "auto", "zero copy fallback");
    Check(warnings.size() >= 10, "each invalid value produces warning");

    settings = {};
    settings.video_ring_size = 6;
    settings.video_drop_watermark = 1;
    settings.upload_wait_ms = 0.0;
    settings.present_mode = "mailbox";
    settings.swapchain_min_images = 4;
    settings.mqtt_queue_capacity = 1;
    settings.mqtt_messages_per_frame = 1;
    settings.metrics_interval_ms = 200;
    settings.metrics_max_bytes = 1024;
    settings.metrics_backup_count = 0;
    const auto boundary = SanitizePerformanceSettings(settings);
    Check(boundary.video_ring_size == 6 && boundary.video_drop_watermark == 1,
          "video valid boundaries retained");
    Check(boundary.upload_wait_ms == 0.0 && boundary.present_mode == "mailbox",
          "upload/present valid boundaries retained");
    Check(boundary.mqtt_queue_capacity == 1 && boundary.mqtt_messages_per_frame == 1,
          "mqtt valid boundaries retained");
}

void TestCommandLine() {
    using RoboGo::app::ParsePerformanceCommandLine;
    using RoboGo::app::PerformanceSettings;

    PerformanceSettings settings;
    const std::vector<std::string> args = {
            "--video-ring-size", "6", "--upload-wait-ms", "0.25", "--present-mode", "mailbox",
            "--metrics-jsonl", "--gpu-timestamps", "--video-zero-copy", "off"};
    for (std::size_t i = 0; i < args.size(); ++i) {
        bool consumed = false;
        if (ParsePerformanceCommandLine(args, i, settings, consumed) && consumed) ++i;
    }
    Check(settings.video_ring_size == 6, "cli ring");
    Check(settings.upload_wait_ms > 0.24 && settings.upload_wait_ms < 0.26, "cli wait");
    Check(settings.present_mode == "mailbox", "cli present");
    Check(settings.metrics_jsonl && settings.gpu_timestamps, "cli booleans");
    Check(settings.video_zero_copy == "off", "cli zero copy");

    bool consumed = false;
    Check(ParsePerformanceCommandLine({"--merge-upload-render"}, 0, settings, consumed),
          "merge flag recognized");
    Check(!consumed && settings.merge_upload_render, "merge flag no value consumed");
    Check(!ParsePerformanceCommandLine({"--unknown"}, 0, settings, consumed),
          "unknown arg not claimed");

    settings = {};
    consumed = true;
    Check(ParsePerformanceCommandLine({"--present-mode", "--metrics-jsonl"}, 0,
                                      settings, consumed),
          "missing present value claimed as known option");
    Check(!consumed && settings.present_mode == "fifo",
          "missing present value does not swallow next flag");
    Check(ParsePerformanceCommandLine({"--present-mode", "--metrics-jsonl"}, 1,
                                      settings, consumed) && !consumed &&
              settings.metrics_jsonl,
          "next boolean remains independently parseable");
    Check(ParsePerformanceCommandLine({"--metrics-path"}, 0, settings, consumed) &&
              !consumed,
          "missing metrics path does not consume end of args");
}

void TestFileRoundTrip() {
    WorkingDirectoryGuard directory;
    const std::string original =
            "# 顶部注释\n"
            "[mqtt]\nserver = \"127.0.0.1:3333\" # 行内注释\nunknown_mqtt = \"keep\"\n"
            "[video]\nring_size = 6\ndrop_watermark = 1\nupload_wait_ms = 0.5\n"
            "zero_copy = \"off\"\n"
            "[render]\npresent_mode = \"mailbox\"\nmin_images = 3\ngpu_timestamps = true\n"
            "[metrics]\njsonl = true\npath = \"metrics/test.jsonl\"\ninterval_ms = 500\n"
            "max_bytes = 4096\nbackup_count = 2\n"
            "[custom]\nkeep_me = 42\n";
    WriteFile(directory.config_path(), original);

    const auto loaded = RoboGo::app::LoadPerformanceSettings();
    Check(loaded.values.video_ring_size == 6, "file ring loaded");
    Check(loaded.values.video_drop_watermark == 1, "file watermark loaded");
    Check(loaded.values.upload_wait_ms == 0.5, "file wait loaded");
    Check(loaded.values.video_zero_copy == "off", "file zero copy loaded");
    Check(loaded.values.present_mode == "mailbox", "file present loaded");
    Check(loaded.values.swapchain_min_images == 3 && loaded.values.gpu_timestamps,
          "file render loaded");
    Check(loaded.values.metrics_jsonl && loaded.values.metrics_interval_ms == 500 &&
          loaded.values.metrics_max_bytes == 4096 && loaded.values.metrics_backup_count == 2,
          "file metrics loaded");

    Check(RoboGo::app::SaveConfiguredMqttServer("10.0.0.8:3333"), "save mqtt");
    Check(RoboGo::app::SaveConfiguredRadarWireFormat("flat"), "save radar");
    const auto saved = ReadFile(directory.config_path());
    Check(saved.find("unknown_mqtt = \"keep\"") != std::string::npos,
          "unknown mqtt key preserved");
    Check(saved.find("[custom]\nkeep_me = 42") != std::string::npos,
          "unknown section preserved");
    Check(saved.find("ring_size = 6") != std::string::npos, "video section preserved");
    Check(saved.find("present_mode = \"mailbox\"") != std::string::npos,
          "render section preserved");
    Check(saved.find("max_bytes = 4096") != std::string::npos, "metrics section preserved");
    Check(saved.find("server = \"10.0.0.8:3333\"") != std::string::npos,
          "mqtt value updated");
    Check(saved.find("wire_format = \"flat\"") != std::string::npos,
          "radar section appended");
    Check(saved.find("顶部注释") != std::string::npos, "leading comment preserved");

    WriteFile(directory.config_path(), "[video]\nring_size = 99\n[metrics]\njsonl = maybe\n");
    const auto invalid = RoboGo::app::LoadPerformanceSettings();
    Check(invalid.values.video_ring_size == 4, "invalid file ring falls back");
    Check(!invalid.values.metrics_jsonl, "invalid bool retains default false");
    Check(!invalid.warnings.empty(), "invalid file reports warning");

    // 空行不能触发 front() 越界；目标节位于其他节之前且缺键时，新键必须留在本节内。
    WriteFile(directory.config_path(),
              "[mqtt]\nserver = \"127.0.0.1:3333\"\n\nunknown = 1\n"
              "[video]\nring_size = 4\n[radar]\n\n[render]\npresent_mode = \"fifo\"\n");
    Check(RoboGo::app::SaveConfiguredRadarWireFormat("flat"),
          "save into missing key with blank line");
    Check(RoboGo::app::LoadConfiguredRadarWireFormat() == "flat",
          "inserted radar value reloads from correct section");
    const std::string saved_nested = ReadFile(directory.config_path());
    const auto radar_at = saved_nested.find("[radar]");
    const auto render_at = saved_nested.find("[render]");
    Check(radar_at != std::string::npos && radar_at < render_at,
          "radar section inserted before following render section");
    if (radar_at != std::string::npos && render_at != std::string::npos) {
        const auto radar_body = saved_nested.substr(radar_at, render_at - radar_at);
        Check(radar_body.find("wire_format = \"flat\"") != std::string::npos,
              "missing key inserted inside target section");
    }
    Check(saved_nested.find("unknown = 1") != std::string::npos,
          "unknown key before next section preserved");
}

}  // namespace

int main() {
    TestSanitize();
    TestCommandLine();
    TestFileRoundTrip();
    std::printf("config: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
