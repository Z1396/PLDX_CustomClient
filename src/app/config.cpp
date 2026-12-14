// config.cpp：应用级配置读写实现——目前只持久化 MQTT 服务端地址。
//
// 为什么要有这个文件：
//   客户端默认连的是裁判系统（192.168.12.1:3333），但联调/复盘时会改成 127.0.0.1。
//   原先地址只存在内存里，每次启动都要重新输入，现场输错一位就白折腾半天。这里把
//   "上一次成功登录的地址"写进用户配置目录，下次启动直接预填。
// 本模块头文件
#include "config.hpp"
// TrimAscii：统一裁剪首尾空白
#include "string_utils.hpp"
// 进入应用层命名空间
namespace RoboGo::app {

// 匿名命名空间：内部实现细节
namespace {

// 配置项键名（文件里每行一个 "key=value"）
constexpr std::string_view kMqttServerKey = "mqtt_server";
constexpr std::string_view kRadarWireFormatKey = "radar_wire_format";

/**
 * @brief 解析用户配置目录（不存在则按 XDG 约定推导）。
 */
std::filesystem::path ResolveConfigDirectory() {
    // XDG 规范优先
    if (const char *xdg_config = std::getenv("XDG_CONFIG_HOME"); xdg_config != nullptr && xdg_config[0] != '\0') {
        // 例如 ~/.config/robogo
        return std::filesystem::path(xdg_config) / "robogo";
    }
    // 退回 ~/.config
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        // 常见 Linux 布局
        return std::filesystem::path(home) / ".config" / "robogo";
    }
    // 兜底：当前工作目录（不会因为取不到环境变量而失败）
    return std::filesystem::current_path();
}

}

/**
 * @brief 返回配置文件的绝对路径。
 */
std::filesystem::path ConfigFilePath() {
    // 固定文件名，便于用户手工编辑
    return ResolveConfigDirectory() / "config.ini";
}

/**
 * @brief 读取指定键的值；文件不存在/没有该项/读取失败时返回空串。
 * @note 逐行扫描 key=value；忽略空行与 '#' 开头的注释；只认第一个匹配键。
 */
std::string ReadConfigValue(std::string_view key) {
    // 打开配置文件（不存在时 is_open 为 false）
    std::ifstream stream(ConfigFilePath());
    // 首次运行或文件被删
    if (!stream.is_open()) {
        // 返回空串，由调用方决定默认值
        return {};
    }

    // 逐行缓冲
    std::string line;
    // 读到文件结束
    while (std::getline(stream, line)) {
        // 去掉首尾空白
        const std::string trimmed = TrimAscii(line);
        // 空行与注释行
        if (trimmed.empty() || trimmed.front() == '#') {
            // 跳过
            continue;
        }
        // 找分隔符
        const std::size_t equals = trimmed.find('=');
        // 没有 '='，不是合法配置行
        if (equals == std::string::npos) {
            // 跳过
            continue;
        }
        // 键名不匹配
        if (TrimAscii(std::string_view(trimmed).substr(0, equals)) != key) {
            // 跳过其它配置项
            continue;
        }
        // 返回值部分（可能是空串）
        return TrimAscii(std::string_view(trimmed).substr(equals + 1));
    }
    // 没找到该项
    return {};
}

/**
 * @brief 把 mqtt_server 与 radar_wire_format 两行一起原子写入配置文件（空值项不写）。
 * @note 两行一起写是为了避免保存其中一项时把另一项清掉。
 */
bool WriteConfigValues(std::string_view mqtt_server, std::string_view radar_wire_format) {
    // 去掉用户输入可能带的空白
    const std::string mqtt_value = TrimAscii(mqtt_server);
    const std::string radar_value = TrimAscii(radar_wire_format);
    // 两项都空，没有可写内容
    if (mqtt_value.empty() && radar_value.empty()) {
        // 视为失败
        return false;
    }

    // 目标路径
    const std::filesystem::path path = ConfigFilePath();
    // 目录创建用 error_code 版本，避免抛异常
    std::error_code error_code;
    // 目录不存在则递归创建
    std::filesystem::create_directories(path.parent_path(), error_code);
    // 目录建不出来（权限/只读盘）
    if (error_code) {
        // 记录但不影响主流程
        SPDLOG_WARN("创建配置目录失败 path={} message={}", path.parent_path().string(), error_code.message());
        // 保存失败
        return false;
    }

    // 临时文件：先写它再原子替换
    const std::filesystem::path temporary_path = path.string() + ".tmp";
    {
        // 覆盖写
        std::ofstream stream(temporary_path, std::ios::trunc);
        // 打不开（只读/被占用）
        if (!stream.is_open()) {
            // 记录原因
            SPDLOG_WARN("写入配置文件失败 path={}", temporary_path.string());
            // 保存失败
            return false;
        }
        // 文件头说明
        stream << "# RoboGo 配置（由客户端自动生成，可手工编辑）\n";
        if (!mqtt_value.empty()) {
            stream << kMqttServerKey << "=" << mqtt_value << "\n";
        }
        if (!radar_value.empty()) {
            stream << kRadarWireFormatKey << "=" << radar_value << "\n";
        }
    }  // 作用域结束，文件自动关闭并刷盘

    // 原子替换旧配置
    std::filesystem::rename(temporary_path, path, error_code);
    // 某些平台不允许覆盖已存在文件
    if (error_code) {
        // 先删旧的（失败也无所谓）
        std::filesystem::remove(path, error_code);
        // 清空错误码
        error_code.clear();
        // 再重试一次
        std::filesystem::rename(temporary_path, path, error_code);
    }
    // 两次都失败
    if (error_code) {
        // 记录原因
        SPDLOG_WARN("保存配置文件失败 path={} message={}", path.string(), error_code.message());
        // 保存失败
        return false;
    }
    // 保存成功
    return true;
}

/**
 * @brief 读取配置里的 MQTT 服务端地址。
 */
std::string LoadConfiguredMqttServer() {
    return ReadConfigValue(kMqttServerKey);
}

/**
 * @brief 读取配置里的雷达线上格式（"nested" / "flat"）；没有配置时返回空串。
 */
std::string LoadConfiguredRadarWireFormat() {
    return ReadConfigValue(kRadarWireFormatKey);
}

/**
 * @brief 保存 MQTT 服务端地址（保留已有的雷达格式配置）。
 */
bool SaveConfiguredMqttServer(std::string_view host_port) {
    // 去掉用户输入可能带的空白
    const std::string value = TrimAscii(host_port);
    // 空值不写，避免把配置清成空
    if (value.empty()) {
        // 视为失败
        return false;
    }
    if (!WriteConfigValues(value, LoadConfiguredRadarWireFormat())) {
        return false;
    }
    // 成功日志（现场排查很直观）
    SPDLOG_INFO("MQTT 服务端地址已保存 path={} value={}", ConfigFilePath().string(), value);
    // 保存成功
    return true;
}

/**
 * @brief 保存雷达线上格式（保留已有的 MQTT 服务端地址配置）。
 */
bool SaveConfiguredRadarWireFormat(std::string_view format) {
    const std::string value = TrimAscii(format);
    if (value.empty()) {
        return false;
    }
    if (!WriteConfigValues(LoadConfiguredMqttServer(), value)) {
        return false;
    }
    SPDLOG_INFO("雷达线上格式已保存 path={} value={}", ConfigFilePath().string(), value);
    return true;
}

}  // namespace RoboGo::app
