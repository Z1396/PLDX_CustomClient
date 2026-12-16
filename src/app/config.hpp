// config.hpp：应用配置读写接口（MQTT、雷达格式与性能/诊断参数）。
// 配置文件是 TOML 子集，查找顺序为当前运行目录优先、可执行文件同目录其次。
// 线程模型：启动阶段在主线程读取；Save* 可能来自登录面板/主线程，内部不做跨线程串行化，
//           当前调用方均在主线程。写回采用整份读改与临时文件替换。
// 上游：启动参数解析、登录面板与主循环；下游：TOML/旧版 ini 文件及性能校验逻辑。
// 不变量：加载失败返回默认值而非拒绝启动；保存只更新目标键，并保留其余文本。
#pragma once

// 预编译头：标准库字符串、向量、文件系统与 string_view。
#include <pch.hpp>
// PerformanceSettings：性能与诊断字段定义。
#include "app/performance_settings.hpp"

namespace RoboGo::app {

// 配置加载结果：性能参数已按安全范围修正，warnings 供启动日志逐条输出。
struct LoadedPerformanceSettings {
    // 校验后的最终值。
    PerformanceSettings values;
    // 每个非法/越界条目的可读警告；为空表示全部合法或未配置。
    std::vector<std::string> warnings;
};

/**
 * @brief 返回当前生效的配置文件路径。
 * @return 工作目录存在 config.toml 时返回它；否则返回可执行文件同目录的 config.toml。
 * @note 两个位置都不要求文件真实存在；写回时使用返回路径并创建父目录。
 */
[[nodiscard]] std::filesystem::path ConfigFilePath();

/// @brief 读取上次保存的 MQTT 服务端地址；不存在或失败时返回空串。
[[nodiscard]] std::string LoadConfiguredMqttServer();
/// @brief 读取配置中的雷达线上格式；缺失时由启动参数层使用默认 nested。
[[nodiscard]] std::string LoadConfiguredRadarWireFormat();

/**
 * @brief 读取并校验 [mqtt]/[video]/[render]/[metrics] 性能参数。
 * @return 已回退非法值的配置和逐条警告。
 * @note 配置文件不存在时返回默认值；类型错误不会阻止程序启动。
 */
[[nodiscard]] LoadedPerformanceSettings LoadPerformanceSettings();

/**
 * @brief 对原始性能值做统一范围/枚举校验。
 * @param settings 待校验值（通常来自配置文件）。
 * @param warnings 可选出参；非空时追加越界/非法条目说明。
 * @param source 警告中的来源名称，例如 "config.toml"。
 * @return 越界项替换为默认值后的副本；合法项原样保留。
 */
[[nodiscard]] PerformanceSettings SanitizePerformanceSettings(
        // 参数续行：性能配置输出。
        PerformanceSettings settings,
        // 参数续行：警告列表。
        std::vector<std::string> *warnings = nullptr,
        // 参数续行：配置来源名。
        std::string_view source = "config.toml");

/**
 * @brief 保存 MQTT 服务端地址到 [mqtt] server。
 * @param host_port 非空的 host:port；函数内部先去首尾空白。
 * @return true=写入/替换成功；false=空输入、文件不可写或替换失败。
 * @note 只更新目标键，保留注释、未知键和其他 section。
 */
bool SaveConfiguredMqttServer(std::string_view host_port);

/**
 * @brief 保存雷达线上格式到 [radar] wire_format。
 * @param format 非空格式名（nested/flat）。
 * @return true=写入成功；false=空输入或文件操作失败。
 */
bool SaveConfiguredRadarWireFormat(std::string_view format);

}  // namespace RoboGo::app
