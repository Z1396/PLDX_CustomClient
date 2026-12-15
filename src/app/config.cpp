// config.cpp：便携式 TOML 子集配置读写。
// 支持 [mqtt]/[radar]/[video]/[render]/[metrics] 的简单键值；保存已知项时逐行更新，
// 从而保留注释、未知键和其他性能节。性能参数统一在 SanitizePerformanceSettings 校验。
#include "config.hpp"

#include "app/number_parser.hpp"
#include "string_utils.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <unordered_map>

namespace RoboGo::app {

namespace {

constexpr std::string_view kMqttSection = "mqtt";
constexpr std::string_view kRadarSection = "radar";

struct ConfigValues {
    std::string mqtt_server;
    std::string radar_wire_format;
    // 完整键名（section.key）到原始字符串；未知键不进入这里，但保存时仍保留原行。
    std::unordered_map<std::string, std::string> entries;
};

std::filesystem::path ExecutableDirectory() {
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error && !executable.empty()) return executable.parent_path();
    const auto current = std::filesystem::current_path(error);
    return error ? std::filesystem::path{} : current;
}

std::filesystem::path WorkingDirectoryConfigPath() {
    std::error_code error;
    const auto current = std::filesystem::current_path(error);
    return error ? std::filesystem::path{} : current / "config.toml";
}

bool PathExists(const std::filesystem::path &path) {
    std::error_code error;
    return !path.empty() && std::filesystem::exists(path, error) && !error;
}

std::filesystem::path LegacyConfigPath() {
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
        return std::filesystem::path(xdg) / "robogo/config.ini";
    }
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".config/robogo/config.ini";
    }
    return {};
}

// 去掉字符串引号或未加引号值后的行内注释；不实现 TOML 转义。
std::string ParseTomlValue(std::string_view text) {
    std::string value = TrimAscii(text);
    if (value.empty()) return {};
    if (value.front() == '"') {
        for (std::size_t i = 1; i < value.size(); ++i) {
            if (value[i] == '\\' && i + 1 < value.size()) {
                ++i;
                continue;
            }
            if (value[i] == '"') return value.substr(1, i - 1);
        }
        return {};
    }
    const auto comment = value.find('#');
    if (comment != std::string::npos) value = TrimAscii(std::string_view(value).substr(0, comment));
    return value;
}

std::string FullKey(std::string_view section, std::string_view key) {
    return std::string(section) + "." + std::string(key);
}

void RememberEntry(ConfigValues &values, const std::string &section,
                   const std::string &key, std::string value) {
    if (section == kMqttSection && key == "server") {
        values.mqtt_server = value;
    } else if (section == kRadarSection && key == "wire_format") {
        values.radar_wire_format = value;
    }
    values.entries[FullKey(section, key)] = std::move(value);
}

ConfigValues ReadConfigFile() {
    ConfigValues values;
    std::ifstream stream(ConfigFilePath());
    if (!stream.is_open()) {
        const auto legacy_path = LegacyConfigPath();
        if (!legacy_path.empty()) {
            std::ifstream legacy(legacy_path);
            std::string line;
            while (std::getline(legacy, line)) {
                const std::string trimmed = TrimAscii(line);
                if (trimmed.empty() || trimmed.front() == '#') continue;
                const auto equals = trimmed.find('=');
                if (equals == std::string::npos) continue;
                const auto key = TrimAscii(std::string_view(trimmed).substr(0, equals));
                const auto value = TrimAscii(std::string_view(trimmed).substr(equals + 1));
                if (key == "mqtt_server") values.mqtt_server = value;
                if (key == "radar_wire_format") values.radar_wire_format = value;
            }
        }
        return values;
    }

    std::string section;
    std::string line;
    while (std::getline(stream, line)) {
        const std::string trimmed = TrimAscii(line);
        if (trimmed.empty() || trimmed.front() == '#') continue;
        if (trimmed.front() == '[') {
            const auto close = trimmed.find(']');
            if (close != std::string::npos) {
                section = TrimAscii(std::string_view(trimmed).substr(1, close - 1));
            }
            continue;
        }
        const auto equals = trimmed.find('=');
        if (equals == std::string::npos || section.empty()) continue;
        const auto key = TrimAscii(std::string_view(trimmed).substr(0, equals));
        auto value = ParseTomlValue(std::string_view(trimmed).substr(equals + 1));
        if (!key.empty()) RememberEntry(values, section, key, std::move(value));
    }
    return values;
}

void Warn(std::vector<std::string> *warnings, std::string_view source,
          std::string_view key, std::string_view reason) {
    if (warnings != nullptr) {
        warnings->push_back(std::string(source) + " " + std::string(key) + " " + std::string(reason));
    }
}

void CheckRange(int &value, int minimum, int maximum, int fallback,
                std::vector<std::string> *warnings, std::string_view source,
                std::string_view key) {
    if (value >= minimum && value <= maximum) return;
    Warn(warnings, source, key, "超出允许范围，回退 " + std::to_string(fallback));
    value = fallback;
}

void CheckRange(double &value, double minimum, double maximum, double fallback,
                std::vector<std::string> *warnings, std::string_view source,
                std::string_view key) {
    if (std::isfinite(value) && value >= minimum && value <= maximum) return;
    Warn(warnings, source, key, "超出允许范围，回退 " + std::to_string(fallback));
    value = fallback;
}

bool ParseBoolRaw(const std::string &text, bool fallback, bool &valid) {
    if (text == "true" || text == "1") { valid = true; return true; }
    if (text == "false" || text == "0") { valid = true; return false; }
    valid = false;
    return fallback;
}

template <typename T>
void ApplyIntegerEntry(const ConfigValues &values, const std::string &key, T &target,
                       std::vector<std::string> &warnings) {
    const auto it = values.entries.find(key);
    if (it == values.entries.end()) return;
    const auto parsed = ParseInteger<T>(it->second);
    if (parsed) {
        target = *parsed;
    } else {
        Warn(&warnings, "config.toml", key, "不是合法整数，使用默认值");
    }
}

void ApplyDoubleEntry(const ConfigValues &values, const std::string &key, double &target,
                      std::vector<std::string> &warnings) {
    const auto it = values.entries.find(key);
    if (it == values.entries.end() || it->second.empty()) return;
    char *end = nullptr;
    errno = 0;
    const double parsed = std::strtod(it->second.c_str(), &end);
    if (errno == 0 && end == it->second.c_str() + it->second.size()) {
        target = parsed;
    } else {
        Warn(&warnings, "config.toml", key, "不是合法浮点数，使用默认值");
    }
}

void ApplyStringEntry(const ConfigValues &values, const std::string &key, std::string &target) {
    const auto it = values.entries.find(key);
    if (it != values.entries.end() && !it->second.empty()) target = it->second;
}

// 原子更新一个 section.key；文件里的其他行原样保留。
bool UpdateConfigValue(const std::string &section, const std::string &key,
                       const std::string &serialized_value) {
    const auto path = ConfigFilePath();
    std::vector<std::string> lines;
    {
        std::ifstream input(path);
        std::string line;
        while (std::getline(input, line)) lines.push_back(line);
    }

    bool in_target_section = false;
    bool found = false;
    std::size_t target_section_begin = lines.size();
    std::size_t target_section_end = lines.size();
    for (std::string &line : lines) {
        const std::string trimmed = TrimAscii(line);
        if (trimmed.empty()) continue;
        if (trimmed.front() == '[') {
            const auto close = trimmed.find(']');
            const bool was_in_target = in_target_section;
            in_target_section = close != std::string::npos &&
                                TrimAscii(std::string_view(trimmed).substr(1, close - 1)) == section;
            if (in_target_section) {
                target_section_begin = static_cast<std::size_t>(&line - lines.data());
            } else if (was_in_target && target_section_end == lines.size()) {
                target_section_end = static_cast<std::size_t>(&line - lines.data());
            }
            continue;
        }
        if (!in_target_section || trimmed.empty() || trimmed.front() == '#' ||
            trimmed.front() == '[' || trimmed.find('=') == std::string::npos) {
            continue;
        }
        const auto equals = trimmed.find('=');
        if (TrimAscii(std::string_view(trimmed).substr(0, equals)) != key) continue;

        // 保留行首缩进和行尾注释，只替换等号后的值部分。
        const std::size_t line_begin = line.find_first_not_of(" \t");
        const std::size_t indent_end = line_begin == std::string::npos ? 0 : line_begin;
        const std::size_t value_begin = line.find('=', equals);
        const std::size_t comment = line.find('#', value_begin + 1);
        std::string trailing;
        if (comment != std::string::npos) trailing = "  " + line.substr(comment);
        line = line.substr(0, indent_end) + key + " = " + serialized_value + trailing;
        found = true;
    }

    if (!found) {
        if (target_section_begin == lines.size()) {
            // section 不存在：文件末尾追加新节。
            if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
            lines.push_back("[" + section + "]");
            lines.push_back(key + " = " + serialized_value);
        } else {
            // section 已存在但缺键：必须插在下一个 [section] 之前，否则键会落入别的节。
            std::size_t insert_at = target_section_end;
            while (insert_at > target_section_begin + 1 &&
                   TrimAscii(lines[insert_at - 1]).empty()) {
                --insert_at;
            }
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at),
                         key + " = " + serialized_value);
        }
    }

    std::error_code error;
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;
    const auto temporary = path.string() + ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        if (!output.is_open()) return false;
        for (const auto &line : lines) output << line << '\n';
    }
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(path, error);
        error.clear();
        std::filesystem::rename(temporary, path, error);
    }
    return !error;
}

}  // namespace

std::filesystem::path ConfigFilePath() {
    const auto working = WorkingDirectoryConfigPath();
    if (PathExists(working)) return working;
    return ExecutableDirectory() / "config.toml";
}

std::string LoadConfiguredMqttServer() { return ReadConfigFile().mqtt_server; }
std::string LoadConfiguredRadarWireFormat() { return ReadConfigFile().radar_wire_format; }

PerformanceSettings SanitizePerformanceSettings(PerformanceSettings settings,
                                                std::vector<std::string> *warnings,
                                                const std::string_view source) {
    CheckRange(settings.video_ring_size, 3, 6, 4, warnings, source, "video_ring_size");
    CheckRange(settings.video_drop_watermark, 1, 3, 2, warnings, source, "video_drop_watermark");
    CheckRange(settings.upload_wait_ms, 0.0, 1.0, 1.0, warnings, source, "upload_wait_ms");
    if (settings.present_mode != "fifo" && settings.present_mode != "fifo_relaxed" &&
        settings.present_mode != "mailbox" && settings.present_mode != "immediate") {
        Warn(warnings, source, "present_mode", "不支持的模式，回退 fifo");
        settings.present_mode = "fifo";
    }
    CheckRange(settings.swapchain_min_images, 2, 4, 2, warnings, source, "swapchain_min_images");
    CheckRange(settings.mqtt_queue_capacity, 1, 65536, 4096, warnings, source, "mqtt_queue_capacity");
    CheckRange(settings.mqtt_messages_per_frame, 1, 65536, 2048, warnings, source,
               "mqtt_messages_per_frame");
    CheckRange(settings.metrics_interval_ms, 200, 60000, 1000, warnings, source,
               "metrics_interval_ms");
    CheckRange(settings.metrics_max_bytes, 1024, 1024 * 1024 * 1024, 8 * 1024 * 1024,
               warnings, source, "metrics_max_bytes");
    CheckRange(settings.metrics_backup_count, 0, 10, 3, warnings, source, "metrics_backup_count");
    if (settings.metrics_path.empty()) {
        Warn(warnings, source, "metrics_path", "为空，回退 logs/metrics.jsonl");
        settings.metrics_path = "logs/metrics.jsonl";
    }
    if (settings.video_zero_copy != "auto" && settings.video_zero_copy != "off" &&
        settings.video_zero_copy != "on") {
        Warn(warnings, source, "video_zero_copy", "只允许 auto/off/on，回退 auto");
        settings.video_zero_copy = "auto";
    }
    return settings;
}

LoadedPerformanceSettings LoadPerformanceSettings() {
    const auto values = ReadConfigFile();
    std::vector<std::string> warnings;
    PerformanceSettings settings;
    ApplyIntegerEntry(values, "video.ring_size", settings.video_ring_size, warnings);
    ApplyIntegerEntry(values, "video.drop_watermark", settings.video_drop_watermark, warnings);
    ApplyDoubleEntry(values, "video.upload_wait_ms", settings.upload_wait_ms, warnings);
    ApplyStringEntry(values, "render.present_mode", settings.present_mode);
    ApplyIntegerEntry(values, "render.min_images", settings.swapchain_min_images, warnings);
    ApplyIntegerEntry(values, "mqtt.queue_capacity", settings.mqtt_queue_capacity, warnings);
    ApplyIntegerEntry(values, "mqtt.messages_per_frame", settings.mqtt_messages_per_frame, warnings);
    ApplyIntegerEntry(values, "metrics.interval_ms", settings.metrics_interval_ms, warnings);
    ApplyIntegerEntry(values, "metrics.max_bytes", settings.metrics_max_bytes, warnings);
    ApplyIntegerEntry(values, "metrics.backup_count", settings.metrics_backup_count, warnings);
    ApplyStringEntry(values, "metrics.path", settings.metrics_path);
    ApplyStringEntry(values, "video.zero_copy", settings.video_zero_copy);

    const std::array<std::pair<std::string, bool *>, 3> bool_entries{{
            {"metrics.jsonl", &settings.metrics_jsonl},
            {"render.gpu_timestamps", &settings.gpu_timestamps},
            {"render.merge_upload", &settings.merge_upload_render}}};
    for (const auto &[key, target] : bool_entries) {
        const auto it = values.entries.find(key);
        if (it == values.entries.end()) continue;
        bool valid = true;
        const bool parsed = ParseBoolRaw(it->second, *target, valid);
        if (valid) {
            *target = parsed;
        } else {
            Warn(&warnings, "config.toml", key, "不是布尔值，使用默认值");
        }
    }
    return {SanitizePerformanceSettings(settings, &warnings, "config.toml"), warnings};
}

bool ParsePerformanceCommandLine(const std::vector<std::string> &args, const std::size_t index,
                                 PerformanceSettings &settings, bool &consumed_value) {
    consumed_value = false;
    const std::string &arg = args[index];
    const bool takes_value = arg == "--video-ring-size" ||
                             arg == "--video-drop-watermark" || arg == "--upload-wait-ms" ||
                             arg == "--present-mode" || arg == "--swapchain-min-images" ||
                             arg == "--mqtt-queue-capacity" ||
                             arg == "--mqtt-messages-per-frame" ||
                             arg == "--metrics-interval-ms" || arg == "--metrics-max-bytes" ||
                             arg == "--metrics-backup-count" || arg == "--metrics-path" ||
                             arg == "--video-zero-copy";
    // 缺值时不能把后面的 --metrics-jsonl 等开关吞掉；保留原值并让后续参数正常解析。
    if (takes_value && (index + 1 >= args.size() || args[index + 1].starts_with("--"))) {
        return true;
    }
    const auto value_at = [&](std::size_t offset = 1) -> std::string {
        return index + offset < args.size() ? args[index + offset] : std::string{};
    };
    const auto parse_int = [&](int &target) {
        consumed_value = true;
        const auto parsed = ParseInteger<int>(value_at());
        target = parsed.value_or(std::numeric_limits<int>::min());
    };
    if (arg == "--video-ring-size") { parse_int(settings.video_ring_size); return true; }
    if (arg == "--video-drop-watermark") { parse_int(settings.video_drop_watermark); return true; }
    if (arg == "--upload-wait-ms") {
        consumed_value = true;
        try {
            settings.upload_wait_ms = std::stod(value_at());
        } catch (...) {
            settings.upload_wait_ms = -1.0;
        }
        return true;
    }
    if (arg == "--present-mode") {
        consumed_value = true;
        settings.present_mode = value_at();
        return true;
    }
    if (arg == "--swapchain-min-images") { parse_int(settings.swapchain_min_images); return true; }
    if (arg == "--mqtt-queue-capacity") { parse_int(settings.mqtt_queue_capacity); return true; }
    if (arg == "--mqtt-messages-per-frame") { parse_int(settings.mqtt_messages_per_frame); return true; }
    if (arg == "--metrics-interval-ms") { parse_int(settings.metrics_interval_ms); return true; }
    if (arg == "--metrics-max-bytes") { parse_int(settings.metrics_max_bytes); return true; }
    if (arg == "--metrics-backup-count") { parse_int(settings.metrics_backup_count); return true; }
    if (arg == "--metrics-path") {
        consumed_value = true;
        settings.metrics_path = value_at();
        return true;
    }
    if (arg == "--video-zero-copy") {
        consumed_value = true;
        settings.video_zero_copy = value_at();
        return true;
    }
    if (arg == "--metrics-jsonl") { settings.metrics_jsonl = true; return true; }
    if (arg == "--no-metrics-jsonl") { settings.metrics_jsonl = false; return true; }
    if (arg == "--gpu-timestamps") { settings.gpu_timestamps = true; return true; }
    if (arg == "--merge-upload-render") { settings.merge_upload_render = true; return true; }
    return false;
}

bool SaveConfiguredMqttServer(std::string_view host_port) {
    const auto value = TrimAscii(host_port);
    if (value.empty()) return false;
    return UpdateConfigValue(std::string(kMqttSection), "server", "\"" + value + "\"");
}

bool SaveConfiguredRadarWireFormat(std::string_view format) {
    const auto value = TrimAscii(format);
    if (value.empty()) return false;
    return UpdateConfigValue(std::string(kRadarSection), "wire_format", "\"" + value + "\"");
}

}  // namespace RoboGo::app
