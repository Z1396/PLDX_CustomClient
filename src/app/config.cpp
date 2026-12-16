// config.cpp：便携式 TOML 子集配置读取、旧版 ini 迁移、范围校验与保留注释的原子写回。
// 上游：启动参数解析与登录面板；下游：PerformanceSettings、MQTT 默认地址和雷达线上格式。
// 线程模型：启动加载及当前主线程 Save* 调用；内部没有跨线程锁，并发写回需调用方串行化。
// 不变量：读取失败/类型非法时回退默认值并收集警告；保存只改目标 section.key，其他行原样保留，
//   临时文件写成功后再 rename，失败时尽量不破坏旧配置。
// 限制：仅支持单行 section/key=value；不实现完整 TOML 转义，也不识别引号内的 #。
// config.cpp：便携式 TOML 子集配置读写。
// 支持 [mqtt]/[radar]/[video]/[render]/[metrics] 的简单键值；保存已知项时逐行更新，
// 从而保留注释、未知键和其他性能节。性能参数统一在 SanitizePerformanceSettings 校验。
// 线程模型：启动时由主线程读取；Save* 目前也由主线程（登录面板/启动流程）调用。
// 写回不是跨线程事务：多线程同时 Save 可能互相覆盖，调用方需串行化。
#include "config.hpp"

// ParseInteger：严格的十进制整数解析，非法值返回错误而不是抛异常。
#include "app/number_parser.hpp"
// TrimAscii：去掉键、值和 section 名首尾的 ASCII 空白。
#include "string_utils.hpp"

// errno：strtod 的溢出/非法输入诊断。
#include <cerrno>
// std::isfinite：拒绝 NaN/Inf 等非有限浮点配置。
#include <cmath>
// std::getenv：读取 XDG_CONFIG_HOME/HOME 以定位旧版 config.ini。
#include <cstdlib>
// std::ifstream/ofstream：读取配置和写临时文件。
#include <fstream>
// std::unordered_map：完整 section.key 到原始值的索引。
#include <unordered_map>

namespace RoboGo::app {

// 匿名命名空间：只在本翻译单元内使用的解析与写回辅助函数。
namespace {

// MQTT section 名；保存 server 时使用。
constexpr std::string_view kMqttSection = "mqtt";
// 雷达 section 名；保存 wire_format 时使用。
constexpr std::string_view kRadarSection = "radar";

// 一次配置扫描得到的结果。
struct ConfigValues {
    // [mqtt] server 的原始字符串值；未配置时为空。
    std::string mqtt_server;
    // [radar] wire_format 的原始字符串值；未配置时为空。
    std::string radar_wire_format;
    // 完整键名（section.key）到原始字符串；未知键也进入这里，但保存时仍保留原行。
    std::unordered_map<std::string, std::string> entries;
};

/**
 * @brief 获取当前可执行文件所在目录。
 * @return 成功读取 /proc/self/exe 时返回其父目录；否则回退到当前工作目录。
 * @note /proc 是 Linux 特有接口；本项目平台后端目前也只支持 Linux。
 */
std::filesystem::path ExecutableDirectory() {
    // error_code 版本避免文件系统错误抛异常。
    std::error_code error;
    // /proc/self/exe 是指向当前进程可执行文件的符号链接。
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    // 读取成功且路径非空：取可执行文件目录。
    if (!error && !executable.empty()) return executable.parent_path();
    // /proc 不可用时退化为当前工作目录，尽量给出可用路径。
    const auto current = std::filesystem::current_path(error);
    // current_path 也失败时返回空路径，由上层路径拼接自然退化。
    return error ? std::filesystem::path{} : current;
}

/**
 * @brief 构造当前工作目录下的 config.toml 路径。
 * @return 路径；current_path 失败时为空。
 */
std::filesystem::path WorkingDirectoryConfigPath() {
    // 接收错误码，避免异常穿出配置加载流程。
    std::error_code error;
    // 读取进程当前工作目录。
    const auto current = std::filesystem::current_path(error);
    // 成功则拼接 config.toml，失败返回空路径。
    return error ? std::filesystem::path{} : current / "config.toml";
}

/**
 * @brief 判断路径是否真实存在且查询无错误。
 * @param path 待检查路径，可以为空。
 * @return true=非空且 exists 成功；否则 false。
 */
bool PathExists(const std::filesystem::path &path) {
    // 接收 exists 的错误码，避免文件系统异常穿出。
    std::error_code error;
    // 空路径直接排除；exists 的 error_code 版本不抛异常。
    return !path.empty() && std::filesystem::exists(path, error) && !error;
}

/**
 * @brief 定位旧版 config.ini，仅在 config.toml 不存在时用于迁移两个键。
 * @return $XDG_CONFIG_HOME/robogo/config.ini，或 $HOME/.config/robogo/config.ini；
 *         两个环境变量都不可用时返回空路径。
 */
std::filesystem::path LegacyConfigPath() {
    // 优先遵循 XDG_CONFIG_HOME。
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
        // 拼接 XDG 配置目录下的旧版 robogo/config.ini。
        return std::filesystem::path(xdg) / "robogo/config.ini";
    }
    // 未设置 XDG 时使用传统 ~/.config。
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        // XDG 未设置时拼接用户主目录下的传统配置路径。
        return std::filesystem::path(home) / ".config/robogo/config.ini";
    }
    // 无法定位 HOME：不读取旧配置。
    return {};
}

/**
 * @brief 解析 TOML 单行值：去空白、去引号或去除行内注释。
 * @param text 等号后面的原始文本。
 * @return 解析后的字符串；引号未闭合时返回空串。
 * @note 这是 TOML 子集，不实现完整转义：遇到反斜杠会跳过下一字符，
 *       但不会把 \n、\uXXXX 等解码成对应字符。
 */
std::string ParseTomlValue(std::string_view text) {
    // 先去掉值前后的 ASCII 空白。
    std::string value = TrimAscii(text);
    // 空值直接返回空串。
    if (value.empty()) return {};
    // 以双引号开头：按字符串处理，直到找到未被反斜杠转义的结束引号。
    if (value.front() == '"') {
        // 从起始引号之后扫描。
        for (std::size_t i = 1; i < value.size(); ++i) {
            // 反斜杠与其后字符视为一对，跳过被转义的引号。
            if (value[i] == '\\' && i + 1 < value.size()) {
                // 跳过被转义的当前字符及其后一个字符，继续寻找真正的结束引号。
                ++i;
                // 本次循环已处理转义字符，直接进入下一轮扫描。
                continue;
            }
            // 找到结束引号：返回引号之间的原始内容（不解码转义）。
            if (value[i] == '"') return value.substr(1, i - 1);
        }
        // 只有起始引号、没有结束引号：按空值处理。
        return {};
    }
    // 非引号值：'#' 之后视为行内注释，截掉并再次去空白。
    const auto comment = value.find('#');
    // 去掉未加引号值中 # 之后的行内注释，并再次清理空白。
    if (comment != std::string::npos) value = TrimAscii(std::string_view(value).substr(0, comment));
    // 返回布尔/数字/未加引号字符串的原始文本，交给后续类型解析。
    return value;
}

/**
 * @brief 拼出 section.key 形式的完整键名。
 * @param section section 名。
 * @param key 键名。
 * @return 可作为 entries 哈希键的字符串。
 */
std::string FullKey(std::string_view section, std::string_view key) {
    // string_view 不能直接相加，先构造 section 字符串再拼接 '.' 和 key。
    return std::string(section) + "." + std::string(key);
}

/**
 * @brief 保存一条已解析的配置项，并单独记录 MQTT/雷达两个常用值。
 * @param values 输出集合。
 * @param section 当前 section。
 * @param key 当前键。
 * @param value 已去引号/注释的原始值。
 */
void RememberEntry(ConfigValues &values, const std::string &section,
                   // 函数参数续行：键与写入值。
                   const std::string &key, std::string value) {
    // [mqtt] server：供 LaunchOptions 预填登录地址。
    if (section == kMqttSection && key == "server") {
        // 保存 [mqtt] server 的专用快捷字段。
        values.mqtt_server = value;
    // [radar] wire_format：供雷达解析器选择 nested/flat。
    } else if (section == kRadarSection && key == "wire_format") {
        // 保存 [radar] wire_format 的专用快捷字段。
        values.radar_wire_format = value;
    }
    // 所有键（包括未知键）都进入索引；未知键仅保留，不参与 PerformanceSettings。
    values.entries[FullKey(section, key)] = std::move(value);
}

/**
 * @brief 读取当前配置文件；config.toml 打不开时尝试旧版 config.ini。
 * @return 解析结果；文件不存在或无法打开时字段为空/默认。
 * @note 只识别单行 [section] 与 key=value；空行、# 注释行、无 section 的键会被忽略。
 */
ConfigValues ReadConfigFile() {
    // 返回值对象。
    ConfigValues values;
    // 按“工作目录优先、可执行目录其次”的路径打开 TOML。
    std::ifstream stream(ConfigFilePath());
    // 文件不存在/无权限打开时进入旧配置兼容路径。
    if (!stream.is_open()) {
        // 定位旧版 config.ini。
        const auto legacy_path = LegacyConfigPath();
        // 路径为空时跳过。
        if (!legacy_path.empty()) {
            // 尝试打开旧 ini；打不开就保持空值。
            std::ifstream legacy(legacy_path);
            // 逐行读取。
            std::string line;
            // 逐行读取旧版 ini，直到文件结束或读取失败。
            while (std::getline(legacy, line)) {
                // 去首尾空白后判断空行/注释。
                const std::string trimmed = TrimAscii(line);
                // 空行与 # 注释行不包含待迁移配置，直接跳过。
                if (trimmed.empty() || trimmed.front() == '#') continue;
                // 找等号；没有等号的行不是配置项。
                const auto equals = trimmed.find('=');
                // 没有等号的行无法拆成键值，忽略。
                if (equals == std::string::npos) continue;
                // 旧 ini 的键和值分别在等号两侧。
                const auto key = TrimAscii(std::string_view(trimmed).substr(0, equals));
                // 对等号右侧值去空白，得到旧配置原始字符串。
                const auto value = TrimAscii(std::string_view(trimmed).substr(equals + 1));
                // 只迁移 MQTT 地址和雷达格式两个键。
                if (key == "mqtt_server") values.mqtt_server = value;
                // 旧键 radar_wire_format 非空时也只记录原文，后续由雷达解析器校验。
                if (key == "radar_wire_format") values.radar_wire_format = value;
            }
        }
        // 旧配置读取结束，直接返回（不解析 TOML）。
        return values;
    }

    // 当前所在 section；空串表示尚未遇到任何 [section]。
    std::string section;
    // 逐行缓冲。
    std::string line;
    // 逐行扫描当前 TOML 文件。
    while (std::getline(stream, line)) {
        // 先 trim，便于识别行首 [ 和 #。
        const std::string trimmed = TrimAscii(line);
        // 空行与整行注释跳过。
        if (trimmed.empty() || trimmed.front() == '#') continue;
        // 以 '[' 开头视为 section 行。
        if (trimmed.front() == '[') {
            // 寻找右方括号。
            const auto close = trimmed.find(']');
            // 只有找到右方括号才把该行识别为有效 section。
            if (close != std::string::npos) {
                // 取两个括号之间的文本作为新 section。
                section = TrimAscii(std::string_view(trimmed).substr(1, close - 1));
            }
            // section 行本身不是键值，继续下一行。
            continue;
        }
        // 普通行必须有等号且已经处于某个 section 中。
        const auto equals = trimmed.find('=');
        // 缺少等号或尚未进入 section 的行都不属于可识别配置项。
        if (equals == std::string::npos || section.empty()) continue;
        // 等号左侧为键。
        const auto key = TrimAscii(std::string_view(trimmed).substr(0, equals));
        // 等号右侧交给 TOML 值解析（去引号/行内注释）。
        auto value = ParseTomlValue(std::string_view(trimmed).substr(equals + 1));
        // 空键忽略；其余键记入索引。
        if (!key.empty()) RememberEntry(values, section, key, std::move(value));
    }
    // 返回完整解析结果。
    return values;
}

/**
 * @brief 向警告列表追加一条配置问题。
 * @param warnings 可空；为空时只忽略，不产生输出。
 * @param source 来源名称（config.toml / command-line 等）。
 * @param key 出问题的完整键名。
 * @param reason 人类可读原因与回退说明。
 */
void Warn(std::vector<std::string> *warnings, std::string_view source,
          // 函数参数续行：键与原因文本。
          std::string_view key, std::string_view reason) {
    // 调用方不想要警告时直接返回。
    if (warnings != nullptr) {
        // 拼成一行，启动日志会逐条输出。
        warnings->push_back(std::string(source) + " " + std::string(key) + " " + std::string(reason));
    }
}

/**
 * @brief 整数范围校验；越界时回退并告警。
 * @param value 待校验值，失败时被改写为 fallback。
 * @param minimum/maximum 闭区间边界。
 * @param fallback 越界后的默认值。
 */
void CheckRange(int &value, int minimum, int maximum, int fallback,
                // 函数参数续行：警告列表、来源与键名。
                std::vector<std::string> *warnings, std::string_view source,
                // 参数续行：键名。
                std::string_view key) {
    // 闭区间内合法，直接保留。
    if (value >= minimum && value <= maximum) return;
    // 越界：记录具体键和回退值。
    Warn(warnings, source, key, "超出允许范围，回退 " + std::to_string(fallback));
    // 改写为安全默认值。
    value = fallback;
}

/**
 * @brief 浮点范围校验；NaN/Inf 也视为非法。
 * @note 不能只比较大小：NaN 与任何边界比较都为 false，必须先 isfinite。
 */
void CheckRange(double &value, double minimum, double maximum, double fallback,
                // 函数参数续行：警告列表、来源与键名。
                std::vector<std::string> *warnings, std::string_view source,
                // 参数续行：键名。
                std::string_view key) {
    // 必须是有限数且落在闭区间内。
    if (std::isfinite(value) && value >= minimum && value <= maximum) return;
    // 非法：告警并回退。
    Warn(warnings, source, key, "超出允许范围，回退 " + std::to_string(fallback));
    // 将非法浮点值替换为调用方给定的安全默认值。
    value = fallback;
}

/**
 * @brief 解析 true/false/1/0 布尔值。
 * @param text 配置原文。
 * @param fallback 非法时返回的备用值。
 * @param valid 出参：输入是否合法；非法时调用方保留原默认值。
 * @return 合法时返回解析结果；非法时返回 fallback。
 */
bool ParseBoolRaw(const std::string &text, bool fallback, bool &valid) {
    // true/1 为真。
    if (text == "true" || text == "1") { valid = true; return true; }
    // false/0 为假。
    if (text == "false" || text == "0") { valid = true; return false; }
    // 其他文本（包括大写 TRUE、yes）均不支持。
    valid = false;
    // 非法布尔文本：返回 fallback，同时保持 valid=false。
    return fallback;
}

/**
 * @brief 从 entries 中读取一个整数项并写入 target。
 * @tparam T 目标整数类型。
 * @param key section.key 完整键名。
 * @param warnings 解析失败时追加警告。
 * @note 键不存在时保留 target 现有默认值；解析失败时也不写入部分结果。
 */
template <typename T>
// 模板函数参数续行：配置值与目标类型。
void ApplyIntegerEntry(const ConfigValues &values, const std::string &key, T &target,
                       // 参数续行：警告列表。
                       std::vector<std::string> &warnings) {
    // 查找完整键名。
    const auto it = values.entries.find(key);
    // 未配置：使用 PerformanceSettings 的默认值。
    if (it == values.entries.end()) return;
    // 严格解析整个字符串。
    const auto parsed = ParseInteger<T>(it->second);
    // 成功才覆盖 target。
    if (parsed) {
        // 整数解析成功后才覆盖目标字段，避免部分写入。
        target = *parsed;
    // 解析失败分支：不修改 target，保留构造时的默认值。
    } else {
        // 类型非法：保留默认并告警；后续范围校验仍会处理已成功解析的越界值。
        Warn(&warnings, "config.toml", key, "不是合法整数，使用默认值");
    }
}

/**
 * @brief 读取一个浮点项；要求 strtod 消费完整字符串且无 errno。
 * @note 空字符串视为未配置；非法后缀（如 "1.0ms"）会被拒绝。
 */
void ApplyDoubleEntry(const ConfigValues &values, const std::string &key, double &target,
                      // 函数参数续行：警告列表。
                      std::vector<std::string> &warnings) {
    // 查找键。
    const auto it = values.entries.find(key);
    // 不存在或显式空值都保留默认。
    if (it == values.entries.end() || it->second.empty()) return;
    // end 指向第一个未消费字符。
    char *end = nullptr;
    // 清 errno 后调用 strtod，以区分成功的 0 与溢出错误。
    errno = 0;
    // 调用 strtod 转换浮点文本；end 用于检查是否完整消费。
    const double parsed = std::strtod(it->second.c_str(), &end);
    // 无错误且 end 到达字符串末尾，才算完整合法浮点。
    if (errno == 0 && end == it->second.c_str() + it->second.size()) {
        // 格式与范围检查通过，采用解析出的有限数值或普通数值。
        target = parsed;
    // 非法格式、后缀或溢出进入保留默认值的分支。
    } else {
        // 非法格式或溢出：保留默认并告警。
        Warn(&warnings, "config.toml", key, "不是合法浮点数，使用默认值");
    }
}

/**
 * @brief 读取非空字符串项；空值保留 target 默认。
 */
void ApplyStringEntry(const ConfigValues &values, const std::string &key, std::string &target) {
    // 查找且只接受非空值，避免把 present_mode/path 等覆盖成空串后再依赖回退。
    const auto it = values.entries.find(key);
    // 仅当键存在且值非空时覆盖字符串目标，防止把路径或枚举清空。
    if (it != values.entries.end() && !it->second.empty()) target = it->second;
}

/**
 * @brief 原子更新一个 section.key；文件里的其他行原样保留。
 * @param section 目标 section。
 * @param key 目标键。
 * @param serialized_value 已序列化的值（字符串需自带双引号）。
 * @return true=更新成功；false=路径/写入/替换失败。
 * @note 实现是整份读入、定位目标行、写 .tmp 再 rename；不是只写文件的某一段。
 *       section 已存在但缺键时，插入位置必须在下一个 section 之前。
 */
bool UpdateConfigValue(const std::string &section, const std::string &key,
                       // 函数参数续行：序列化后的新值文本。
                       const std::string &serialized_value) {
    // 与读取使用同一路径规则。
    const auto path = ConfigFilePath();
    // 保存原文件所有行（不含行尾换行），便于保留注释和未知键。
    std::vector<std::string> lines;
    {
        // 打开现有文件；不存在时 lines 为空，后面走追加 section。
        std::ifstream input(path);
        // 逐行读取。
        std::string line;
        // 把原文件逐行读入内存，保留每行原有文本（换行符另行统一）。
        while (std::getline(input, line)) lines.push_back(line);
    }

    // 当前扫描行是否位于目标 section。
    bool in_target_section = false;
    // 是否已经找到并替换目标键。
    bool found = false;
    // 目标 section 起始行；lines.size() 表示尚未找到。
    std::size_t target_section_begin = lines.size();
    // 目标 section 结束位置（下一个 section 行号）；lines.size() 表示到文件末尾。
    std::size_t target_section_end = lines.size();
    // 逐行扫描并就地修改目标键。
    for (std::string &line : lines) {
        // trim 后用于识别 section/注释/等号。
        const std::string trimmed = TrimAscii(line);
        // 空行不影响 section 状态，直接跳过。
        if (trimmed.empty()) continue;
        // 遇到 section 行：更新当前 section 状态。
        if (trimmed.front() == '[') {
            // 找右方括号。
            const auto close = trimmed.find(']');
            // 保存切换前是否在目标 section，用于记录结束边界。
            const bool was_in_target = in_target_section;
            // 解析并比较新 section 名。
            in_target_section = close != std::string::npos &&
                                // 条件续行：目标节名称匹配判断。
                                TrimAscii(std::string_view(trimmed).substr(1, close - 1)) == section;
            // 进入目标 section：记录起始行下标（用指针差计算，兼容 vector 连续存储）。
            if (in_target_section) {
                // 记录目标 section 首行下标，供缺键时确定插入范围。
                target_section_begin = static_cast<std::size_t>(&line - lines.data());
            // 离开目标 section：第一次离开时记录结束行，后续不再覆盖。
            } else if (was_in_target && target_section_end == lines.size()) {
                // 第一次离开目标 section 时记录结束边界，后续 section 不再覆盖。
                target_section_end = static_cast<std::size_t>(&line - lines.data());
            }
            // section 行不可能是目标键，继续扫描。
            continue;
        }
        // 只处理目标 section 内、非注释、含等号的普通行。
        if (!in_target_section || trimmed.empty() || trimmed.front() == '#' ||
            // 条件续行：跳过节标题或缺少等号的行。
            trimmed.front() == '[' || trimmed.find('=') == std::string::npos) {
            // 不满足目标节/非注释/含等号条件的行直接跳过。
            continue;
        }
        // 定位等号并比较左侧键名。
        const auto equals = trimmed.find('=');
        // 键名不是目标键：保留原行并继续扫描。
        if (TrimAscii(std::string_view(trimmed).substr(0, equals)) != key) continue;

        // 保留行首缩进和行尾注释，只替换等号后的值部分。
        const std::size_t line_begin = line.find_first_not_of(" \t");
        // 全空白行理论上已被跳过；找不到非空白时缩进按 0 处理。
        const std::size_t indent_end = line_begin == std::string::npos ? 0 : line_begin;
        // 在原始行（而非 trim 后的行）中重新定位等号。
        const std::size_t value_begin = line.find('=', equals);
        // 从等号后寻找注释起点；不处理引号内的 '#'（本 TOML 子集的已知限制）。
        const std::size_t comment = line.find('#', value_begin + 1);
        // 行尾注释文本；没有注释则为空。
        std::string trailing;
        // 若原值后存在 # 注释，保留其文本并在新值前补两个空格。
        if (comment != std::string::npos) trailing = "  " + line.substr(comment);
        // 重建该行：保留缩进，统一 key = value 格式，并追加原注释。
        line = line.substr(0, indent_end) + key + " = " + serialized_value + trailing;
        // 标记已找到，避免后面再追加缺键。
        found = true;
    }

    // 没有找到现有键：需要新增。
    if (!found) {
        // 未找到目标 section：需要在文件末尾新建整个 section。
        if (target_section_begin == lines.size()) {
            // section 不存在：文件末尾追加新节。
            // 若最后一行非空，先补一个空行，保持排版。
            // 文件末行非空时先补空行，避免新 section 紧贴现有配置。
            if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
            // 追加 [section]。
            // 写入新的 section 标题行。
            lines.push_back("[" + section + "]");
            // 追加 key = value。
            // 在新 section 后追加目标键值行。
            lines.push_back(key + " = " + serialized_value);
        // section 存在但缺少目标键：把新键插入本节范围内。
        } else {
            // section 已存在但缺键：必须插在下一个 [section] 之前，否则键会落入别的节。
            // 默认插入到已记录的 section 结束位置。
            std::size_t insert_at = target_section_end;
            // 回退跳过本节末尾的空行，使新键紧跟最后一个配置项，而不是落在空行之后。
            while (insert_at > target_section_begin + 1 &&
                   // 条件续行：插入点前一行是否为空行。
                   TrimAscii(lines[insert_at - 1]).empty()) {
                // 回退一个空行，使插入位置紧贴目标 section 的最后一条配置。
                --insert_at;
            }
            // 在计算出的位置插入新键；vector 迭代器 difference_type 为 ptrdiff_t。
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at),
                         // 参数续行：键值对文本行。
                         key + " = " + serialized_value);
        }
    }

    // 文件系统错误码，避免抛异常。
    std::error_code error;
    // 目标目录不存在时递归创建（例如配置路径位于新目录）。
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
    // 创建目录失败则不继续写。
    if (error) return false;
    // 临时文件与目标同目录，保证 rename 通常是同一文件系统内的原子替换。
    const auto temporary = path.string() + ".tmp";
    {
        // 截断写临时文件。
        std::ofstream output(temporary, std::ios::trunc);
        // 打不开临时文件（权限/磁盘等）直接失败，原文件保持不变。
        if (!output.is_open()) return false;
        // 逐行写回并补换行；原文件最后一行没有换行时也会统一补上。
        for (const auto &line : lines) output << line << '\n';
    }
    // 尝试用临时文件替换目标配置。
    std::filesystem::rename(temporary, path, error);
    // 某些平台/情况下 rename 不能覆盖已存在文件：删除目标后重试一次。
    if (error) {
        // 删除旧目标；删除失败也继续尝试 rename，最终由 error 反映结果。
        std::filesystem::remove(path, error);
        // 清除删除产生的错误，避免影响下一次 rename 的判断。
        error.clear();
        // 再次替换。
        std::filesystem::rename(temporary, path, error);
    }
    // 无错误即成功；失败时调用方只告警，不影响本次运行。
    return !error;
}

}  // namespace

/**
 * @brief 返回当前配置路径：工作目录的 config.toml 优先，其次可执行文件目录。
 * @note 若工作目录文件存在，即使可执行目录也有配置，也使用工作目录版本。
 */
std::filesystem::path ConfigFilePath() {
    // 构造工作目录路径。
    const auto working = WorkingDirectoryConfigPath();
    // 只有文件真实存在才优先使用；不存在时允许 exe 同目录配置生效。
    if (PathExists(working)) return working;
    // 回退到可执行文件同目录（文件可能尚不存在，保存时会创建）。
    return ExecutableDirectory() / "config.toml";
}

// 读取 MQTT server；每次调用都重新扫描文件，因此能读到最近一次保存结果。
std::string LoadConfiguredMqttServer() { return ReadConfigFile().mqtt_server; }
// 读取雷达 wire_format；同样每次重新扫描。
std::string LoadConfiguredRadarWireFormat() { return ReadConfigFile().radar_wire_format; }

/**
 * @brief 校验并修正全部性能/诊断字段。
 * @param settings 原始值。
 * @param warnings 可选警告输出。
 * @param source 警告来源名称。
 * @return 修正后的副本。
 * @note 允许范围与 config.toml 注释、PerformanceSettings 默认值必须保持一致。
 */
PerformanceSettings SanitizePerformanceSettings(PerformanceSettings settings,
                                                // 函数参数续行：警告列表与配置来源。
                                                std::vector<std::string> *warnings,
                                                // 参数续行：配置来源名。
                                                const std::string_view source) {
    // 纹理环只允许 3~6 槽，默认 4。
    CheckRange(settings.video_ring_size, 3, 6, 4, warnings, source, "video_ring_size");
    // 转换前丢帧水位只允许 1~3，默认 2。
    CheckRange(settings.video_drop_watermark, 1, 3, 2, warnings, source, "video_drop_watermark");
    // 上传等待预算限定 0~1ms，避免主线程被长时间阻塞。
    CheckRange(settings.upload_wait_ms, 0.0, 1.0, 1.0, warnings, source, "upload_wait_ms");
    // present mode 只接受后端支持解析的四种字符串；不支持时由后端继续按能力回退。
    if (settings.present_mode != "fifo" && settings.present_mode != "fifo_relaxed" &&
        // 条件续行：呈现模式不在合法集合中。
        settings.present_mode != "mailbox" && settings.present_mode != "immediate") {
        // 记录不支持的 present_mode 原值类别与回退目标。
        Warn(warnings, source, "present_mode", "不支持的模式，回退 fifo");
        // 呈现模式回退到所有后端通常支持的 fifo。
        settings.present_mode = "fifo";
    }
    // 交换链最小图像数 2~4，默认 2；实际 ImageCount 由驱动决定。
    CheckRange(settings.swapchain_min_images, 2, 4, 2, warnings, source, "swapchain_min_images");
    // MQTT 队列容量 1~65536，默认 4096。
    CheckRange(settings.mqtt_queue_capacity, 1, 65536, 4096, warnings, source, "mqtt_queue_capacity");
    // 每帧消息处理预算 1~65536，默认 2048。
    CheckRange(settings.mqtt_messages_per_frame, 1, 65536, 2048, warnings, source,
               // 参数续行：校验项名称。
               "mqtt_messages_per_frame");
    // 指标写入间隔 200ms~60s，默认 1s。
    CheckRange(settings.metrics_interval_ms, 200, 60000, 1000, warnings, source,
               // 参数续行：校验项名称。
               "metrics_interval_ms");
    // 单文件指标上限 1KB~1GB，默认 8MB。
    CheckRange(settings.metrics_max_bytes, 1024, 1024 * 1024 * 1024, 8 * 1024 * 1024,
               // 参数续行：警告列表、来源与校验项名称。
               warnings, source, "metrics_max_bytes");
    // 备份文件数 0~10，默认 3。
    CheckRange(settings.metrics_backup_count, 0, 10, 3, warnings, source, "metrics_backup_count");
    // 空路径会导致文件流打开失败，因此回退默认相对路径。
    if (settings.metrics_path.empty()) {
        // 空指标路径无法打开文件，记录警告。
        Warn(warnings, source, "metrics_path", "为空，回退 logs/metrics.jsonl");
        // 恢复默认 JSONL 相对路径。
        settings.metrics_path = "logs/metrics.jsonl";
    }
    // 零拷贝策略只接受 auto/off/on；具体是否支持由视频/平台层探测。
    if (settings.video_zero_copy != "auto" && settings.video_zero_copy != "off" &&
        // 条件续行：零拷贝策略不在合法集合中。
        settings.video_zero_copy != "on") {
        // 报告非法零拷贝策略并说明允许值。
        Warn(warnings, source, "video_zero_copy", "只允许 auto/off/on，回退 auto");
        // 非法策略回退 auto，具体是否支持仍由视频/平台层判断。
        settings.video_zero_copy = "auto";
    }
    // 返回校验后的完整配置。
    return settings;
}

/**
 * @brief 从 config.toml 加载全部性能参数并校验。
 * @return 最终值与所有解析/范围警告。
 * @note 先以默认值构造，再逐项覆盖；缺失键自然保留默认。
 */
LoadedPerformanceSettings LoadPerformanceSettings() {
    // 一次扫描得到所有 section.key 原始值。
    const auto values = ReadConfigFile();
    // 收集类型/范围警告。
    std::vector<std::string> warnings;
    // 默认配置。
    PerformanceSettings settings;
    // 视频：环大小、丢帧水位、上传等待。
    ApplyIntegerEntry(values, "video.ring_size", settings.video_ring_size, warnings);
    // 读取转换前丢帧高水位，缺失或非法时保留默认值。
    ApplyIntegerEntry(values, "video.drop_watermark", settings.video_drop_watermark, warnings);
    // 读取上传等待毫秒预算。
    ApplyDoubleEntry(values, "video.upload_wait_ms", settings.upload_wait_ms, warnings);
    // 渲染：呈现模式、最小图像数。
    ApplyStringEntry(values, "render.present_mode", settings.present_mode);
    // 读取交换链最小图像数。
    ApplyIntegerEntry(values, "render.min_images", settings.swapchain_min_images, warnings);
    // MQTT：队列容量与每帧处理预算。
    ApplyIntegerEntry(values, "mqtt.queue_capacity", settings.mqtt_queue_capacity, warnings);
    // 读取每帧 MQTT 消息消费预算。
    ApplyIntegerEntry(values, "mqtt.messages_per_frame", settings.mqtt_messages_per_frame, warnings);
    // 指标：间隔、单文件上限、备份数、路径。
    ApplyIntegerEntry(values, "metrics.interval_ms", settings.metrics_interval_ms, warnings);
    // 读取单个指标文件的字节上限。
    ApplyIntegerEntry(values, "metrics.max_bytes", settings.metrics_max_bytes, warnings);
    // 读取指标轮转备份数量。
    ApplyIntegerEntry(values, "metrics.backup_count", settings.metrics_backup_count, warnings);
    // 读取 JSONL 文件路径；空值会在统一校验时回退。
    ApplyStringEntry(values, "metrics.path", settings.metrics_path);
    // 零拷贝策略。
    ApplyStringEntry(values, "video.zero_copy", settings.video_zero_copy);

    // 三个布尔项统一用表驱动读取，避免重复写查找/解析代码。
    const std::array<std::pair<std::string, bool *>, 3> bool_entries{{
            // metrics.jsonl 布尔项。
            {"metrics.jsonl", &settings.metrics_jsonl},
            // render.gpu_timestamps 布尔项。
            {"render.gpu_timestamps", &settings.gpu_timestamps},
            // render.merge_upload 布尔项。
            {"render.merge_upload", &settings.merge_upload_render}}};
    // 逐项处理。
    for (const auto &[key, target] : bool_entries) {
        // 查找配置键。
        const auto it = values.entries.find(key);
        // 未配置：保留默认 false。
        if (it == values.entries.end()) continue;
        // valid 由 ParseBoolRaw 写出；parsed 仅在 valid 时使用。
        bool valid = true;
        // 解析当前布尔配置项，同时得到是否合法。
        const bool parsed = ParseBoolRaw(it->second, *target, valid);
        // 仅对合法布尔值覆盖目标开关。
        if (valid) {
            // 合法：覆盖目标开关。
            *target = parsed;
        // 非法布尔文本进入警告分支。
        } else {
            // 非法：*target 未被修改，仍为默认值；记录警告。
            Warn(&warnings, "config.toml", key, "不是布尔值，使用默认值");
        }
    }
    // 最后统一做范围/枚举校验，并把警告随结果返回。
    return {SanitizePerformanceSettings(settings, &warnings, "config.toml"), warnings};
}

/**
 * @brief 保存 MQTT server。
 * @param host_port 主机:端口；先去首尾空白，空值拒绝。
 * @return true=保存成功。
 */
bool SaveConfiguredMqttServer(std::string_view host_port) {
    // 去掉用户输入首尾空白。
    const auto value = TrimAscii(host_port);
    // 空地址不写文件，避免下次启动读到无效配置。
    if (value.empty()) return false;
    // 序列化为 TOML 双引号字符串，只更新 [mqtt] server。
    return UpdateConfigValue(std::string(kMqttSection), "server", "\"" + value + "\"");
}

/**
 * @brief 保存雷达线上格式。
 * @param format nested/flat；空值拒绝。
 * @return true=保存成功。
 */
bool SaveConfiguredRadarWireFormat(std::string_view format) {
    // 清理首尾空白。
    const auto value = TrimAscii(format);
    // 空格式不写回。
    if (value.empty()) return false;
    // 只更新 [radar] wire_format，其他行保持不变。
    return UpdateConfigValue(std::string(kRadarSection), "wire_format", "\"" + value + "\"");
}

}  // namespace RoboGo::app
