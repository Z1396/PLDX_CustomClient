// config.hpp：应用配置读写接口（MQTT、雷达格式与性能/诊断参数）。
// 配置文件是 TOML 子集，查找顺序为当前运行目录优先、可执行文件同目录其次。
#pragma once

// 预编译头（集中包含常用标准库）
#include <pch.hpp>
#include "app/performance_settings.hpp"

namespace RoboGo::app {

// 配置加载结果：性能参数已按安全范围修正，warnings 供启动日志逐条输出。
struct LoadedPerformanceSettings {
    PerformanceSettings values;
    std::vector<std::string> warnings;
};

// 返回配置文件路径：运行目录的 ./config.toml 优先，其次可执行文件同目录。
[[nodiscard]] std::filesystem::path ConfigFilePath();

// 读取上次保存的 MQTT 服务端地址；不存在或失败时返回空串。
[[nodiscard]] std::string LoadConfiguredMqttServer();
[[nodiscard]] std::string LoadConfiguredRadarWireFormat();

// 读取并校验性能参数；非法值回退默认并产生可定位警告。
[[nodiscard]] LoadedPerformanceSettings LoadPerformanceSettings();

// 对命令行/配置来源的原始性能值做统一校验；来源名称用于警告。
[[nodiscard]] PerformanceSettings SanitizePerformanceSettings(
        PerformanceSettings settings,
        std::vector<std::string> *warnings = nullptr,
        std::string_view source = "config.toml");

// 解析命令行性能覆盖项；命中时返回 true，并通过 consumed_value 表示是否消费下一个参数。
[[nodiscard]] bool ParsePerformanceCommandLine(const std::vector<std::string> &args,
                                               std::size_t index,
                                               PerformanceSettings &settings,
                                               bool &consumed_value);

// 保存 MQTT/雷达配置；采用逐行更新，保留性能节、未知键和注释。
bool SaveConfiguredMqttServer(std::string_view host_port);
bool SaveConfiguredRadarWireFormat(std::string_view format);

}  // namespace RoboGo::app
