// rm2027_c_fields.cpp：C ABI 层的上行消息字段读取与 protobuf 组装。
//
// 从 rm2027_c_json.cpp 拆出：所有 ReadXxx 先做类型/范围校验再写入消息字段，
// 未知字段一律拒绝，避免"打错字段名却静默成功"。
//
// 统一语义：字段缺失或值为 null 时返回 true 且不修改 out（保留结构体默认值）；
// 只有类型不符或超出范围才返回 false 并写入 error。
#include "rm2027_c_json.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace rm2027_c_detail {

// ------------------------------ 字段读取与消息构造 ------------------------------

/**
 * @brief 白名单校验：object 中出现不在 allowed 里的键即失败。
 * @param object 已解析的 JSON object。
 * @param allowed 该消息允许的字段名集合（与 proto 字段一一对应）。
 * @param error 失败时写入第一个未知字段名。
 * @return 全部键都合法时返回 true。
 * @note 只做键名检查，不做类型检查；顺序与大小写都要求完全一致。
 */
bool RejectUnknown(const JsonObject &object, std::initializer_list<std::string_view> allowed,
                   // 参数续行：错误文本输出。
                   std::string &error) {
    // 遍历 JSON object 的每个键值对；value 在本函数中不参与判断。
    for (const auto &[key, value] : object) {
        // 先假设当前键非法，只有在 allowed 白名单中匹配成功才置 true。
        bool ok = false;
        // 线性扫描该消息允许的字段名；初始化列表通常很短。
        for (const auto candidate : allowed) {
            // 比较当前 JSON 键与白名单候选，键名区分大小写。
            if (key == candidate) {
                // 找到合法键，标记当前字段通过白名单检查。
                ok = true;
                // 已找到匹配项，无需继续扫描剩余白名单。
                break;
            }
        }
        // 扫描完白名单仍未匹配，说明存在未知字段。
        if (!ok) {
            // 把第一个未知字段名写入 error，便于调用方定位拼写错误。
            error = "未知字段: " + key;
            // 校验失败，立即返回；不继续处理后续字段。
            return false;
        }
    }
    // 所有键均在白名单内，允许进入字段值读取阶段。
    return true;
}

/**
 * @brief 读取 uint32 字段。
 * @param object 源 object（扁平标量集合）。
 * @param key 字段名，同时用于拼错误文案。
 * @param out 输出值；字段缺失时保持原值。
 * @param error 类型不符或超出 uint32 范围时写入原因。
 * @return 成功（含字段缺失）返回 true。
 * @note JSON 只有 double 数字，这里用 floor 判整并卡 0~4294967295，小数与负数都会被拒。
 */
bool ReadUInt(const JsonObject &object, const char *key, std::uint32_t &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 Number；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::Number) {
        // 类型不符时给出“必须是整数”的错误；小数/范围问题由下一项单独检查。
        error = std::string(key) + " 必须是整数";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 取出解析阶段保存的 double，随后检查整数性和取值范围。
    const double value = it->second.number;
    // 同时拒绝负数、超过 uint32 上限的数以及非整数；4294967295.0 是该上限的 double 表示。
    if (value < 0.0 || value > 4294967295.0 || std::floor(value) != value) {
        // 类型不符时给出“必须是整数”的错误；小数/范围问题由下一项单独检查。
        error = std::string(key) + " 超出 uint32 范围";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 范围与整数性均已验证，安全窄化为 uint32 并写入目标字段。
    out = static_cast<std::uint32_t>(value);
    // 缺失/null 不是错误，跳过该字段并报告读取成功。
    return true;
}

/**
 * @brief 读取 int32 字段（鼠标位移等有符号量）。
 * @param object 源 object。
 * @param key 字段名。
 * @param out 输出值；字段缺失时保持原值。
 * @param error 类型不符或超出 int32 范围时写入原因。
 * @return 成功（含字段缺失）返回 true。
 */
bool ReadInt(const JsonObject &object, const char *key, std::int32_t &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 Number；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::Number) {
        // 类型不符时给出“必须是整数”的错误；小数/范围问题由下一项单独检查。
        error = std::string(key) + " 必须是整数";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 取出解析阶段保存的 double，随后检查整数性和取值范围。
    const double value = it->second.number;
    // 同时检查 int32 下界、上界以及是否为整数值，避免静默截断小数。
    if (value < -2147483648.0 || value > 2147483647.0 || std::floor(value) != value) {
        // 类型不符时给出“必须是整数”的错误；小数/范围问题由下一项单独检查。
        error = std::string(key) + " 超出 int32 范围";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 范围与整数性均已验证，转换为 int32 并写入有符号字段。
    out = static_cast<std::int32_t>(value);
    // 缺失/null 不是错误，跳过该字段并报告读取成功。
    return true;
}

/**
 * @brief 读取 bool 字段。
 * @param object 源 object。
 * @param key 字段名。
 * @param out 输出值；字段缺失时保持原值。
 * @param error 值不是 JSON bool 时写入原因（0/1 数字不被接受）。
 * @return 成功（含字段缺失）返回 true。
 */
bool ReadBool(const JsonObject &object, const char *key, bool &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 Bool；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::Bool) {
        // 数字 0/1 不替代 JSON true/false，写入明确的类型错误。
        error = std::string(key) + " 必须是 bool";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 复制 JSON 布尔值到目标字段。
    out = it->second.boolean;
    // 缺失/null 不是错误，跳过该字段并报告读取成功。
    return true;
}

/**
 * @brief 读取 float 字段（地图坐标等）。
 * @param object 源 object。
 * @param key 字段名。
 * @param out 输出值；字段缺失时保持原值。
 * @param error 值不是数字或不是有限数时写入原因。
 * @return 成功（含字段缺失）返回 true。
 * @note 注意：只拦 inf/nan，double→float 的转换不做范围检查，极大值会得到 ±inf。
 */
bool ReadFloat(const JsonObject &object, const char *key, float &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 Number；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::Number) {
        // 坐标等字段只接受 JSON number，不接受数字字符串。
        error = std::string(key) + " 必须是数字";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 拒绝 strtod 可能接受的 inf/nan，避免污染坐标等浮点字段。
    if (!std::isfinite(it->second.number)) {
        // 坐标等字段只接受 JSON number，不接受数字字符串。
        error = std::string(key) + " 必须是有限数字";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 将已确认有限的 double 转为 float；此处不检查 float 范围，极大值可能变为 ±inf（需作者确认是否符合预期）。
    out = static_cast<float>(it->second.number);
    // 缺失/null 不是错误，跳过该字段并报告读取成功。
    return true;
}

/**
 * @brief 读取字符串字段。
 * @param object 源 object。
 * @param key 字段名。
 * @param out 输出值；字段缺失时保持原值。
 * @param error 值不是字符串时写入原因。
 * @return 成功（含字段缺失）返回 true。
 */
bool ReadString(const JsonObject &object, const char *key, std::string &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 String；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::String) {
        // 字符串字段必须使用 JSON 字符串，不接受数字或布尔。
        error = std::string(key) + " 必须是字符串";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 复制字符串内容；JSON 转义已在解析器中还原。
    out = it->second.text;
    // 缺失/null 不是错误，跳过该字段并报告读取成功。
    return true;
}

// 单个十六进制字符转数值；非法字符返回 -1（调用方据此报错）。
int HexDigit(const char ch) {
    // ASCII 数字字符：转换为 0~9。
    if (ch >= '0' && ch <= '9') {
        // 返回数字字符对应的半字节值。
        return ch - '0';
    }
    // 小写 a~f：转换为 10~15。
    if (ch >= 'a' && ch <= 'f') {
        // 返回小写十六进制字符的数值。
        return ch - 'a' + 10;
    }
    // 大写 A~F 与小写等价，单独接受。
    if (ch >= 'A' && ch <= 'F') {
        // 返回大写十六进制字符的数值。
        return ch - 'A' + 10;
    }
    // 不是合法十六进制字符，用 -1 通知调用方报错。
    return -1;
}

/**
 * @brief 把十六进制文本解码成原始字节串（bytes 字段的 JSON 表示形式）。
 * @param text 十六进制文本，允许 "0x"/"0X" 前缀。
 * @param out 解码结果（每个字符对 1 字节），先清空。
 * @param error 长度为奇数或含非法字符时写入原因。
 * @return 解码成功返回 true。
 * @note 长度必须是偶数；不做"自动补零"，避免把写错的半字节静默补齐。
 */
bool DecodeHex(const std::string &text, std::string &out, std::string &error) {
    // 建立不拥有文本的视图，便于移除可选 0x 前缀而不复制整串。
    std::string_view view(text);
    // 仅当至少有两个字符且开头为 0x/0X 时识别前缀，避免把单独的 "0" 误判为前缀。
    if (view.size() >= 2 && view[0] == '0' && (view[1] == 'x' || view[1] == 'X')) {
        // 跳过两个前缀字符，后续只处理真正的十六进制数字。
        view.remove_prefix(2);
    }
    // 每两个 hex 字符组成一字节，奇数长度无法完整解码。
    if (view.size() % 2 != 0) {
        // 写入长度错误；不自动补前导零或末尾零。
        error = "十六进制字符串长度必须为偶数";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 清空输出字节串，确保失败前的旧内容不会被误认为本次结果。
    out.clear();
    // 按“两字符一字节”预分配，减少解码中的重复扩容。
    out.reserve(view.size() / 2);
    // 每次处理一对字符；步长为 2，循环前已保证长度为偶数。
    for (std::size_t i = 0; i < view.size(); i += 2) {
        // 读取高四位对应的 hex 数值。
        const int high = HexDigit(view[i]);
        // 读取低四位对应的 hex 数值。
        const int low = HexDigit(view[i + 1]);
        // 任一字符非法则整串拒绝，不跳过或替换坏字节。
        if (high < 0 || low < 0) {
            // 写入非法字符错误；具体位置未记录。
            error = "十六进制字符串包含非法字符";
            // 校验失败，立即返回；不继续处理后续字段。
            return false;
        }
        // 高低半字节拼成一个 0~255 的字节，并追加到原始 bytes 字符串。
        out += static_cast<char>((high << 4) | low);
    }
    // 全部字符对解码成功。
    return true;
}

/**
 * @brief 读取 bytes 字段（以十六进制字符串表达）。
 * @param object 源 object。
 * @param key 字段名。
 * @param out 输出字节串；字段缺失时保持原值。
 * @param error 不是字符串或十六进制非法时写入原因。
 * @return 成功（含字段缺失）返回 true。
 */
bool ReadBytes(const JsonObject &object, const char *key, std::string &out, std::string &error) {
    // 按字段名查找；map 中不存在该键表示调用方省略了此字段。
    const auto it = object.find(key);
    // 字段缺失或显式传 null：按统一约定保留消息对象中的默认值/已设置值。
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        // 缺失/null 不是错误，跳过该字段并报告读取成功。
        return true;
    }
    // 实际 JSON 类型必须为 String；不满足时拒绝，不做隐式布尔/数字转换。
    if (it->second.kind != JsonValue::Kind::String) {
        // bytes 的 JSON 表示必须是十六进制字符串。
        error = std::string(key) + " 必须是十六进制字符串";
        // 校验失败，立即返回；不继续处理后续字段。
        return false;
    }
    // 字符串类型已确认，交给 DecodeHex 校验并还原 bytes。
    return DecodeHex(it->second.text, out, error);
}

/**
 * @brief 按消息类型把 JSON 字段组装成待发送的原生消息对象。
 * @param type 上行消息类型（调用方已保证属于 9 条上行）。
 * @param object 已解析的 JSON object（每个分支先用 RejectUnknown 做键白名单校验）。
 * @param out 输出消息；仅在返回 true 时被赋值。
 * @param error 首个失败字段的原因（未知字段/类型/范围）。
 * @return 全部字段通过校验并构造成功返回 true；否则返回 false 且 out 保持不变。
 * @note 字段缺失按 0/false/空串处理（proto3 默认值），因此调用方只需给出关心的字段。
 * @note default 分支覆盖下行与未登记类型，错误文本统一为"不支持的 topic"。
 */
bool BuildUpstream(const rm2027::MessageType type, const JsonObject &object,
                   // 参数续行：输出消息与错误文本。
                   std::unique_ptr<rm2027::Message> &out, std::string &error) {
    // 引入消息类型枚举，缩短下方各 case 的书写。
    using rm2027::MessageType;
    // 按目标消息类型选择允许字段集合及具体构造逻辑。
    switch (type) {
        // KeyboardMouseControl：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::KeyboardMouseControl: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object,
                               // 允许字段续行：鼠标三个轴与按键。
                               {"mouse_x", "mouse_y", "mouse_z", "left_button_down",
                                // 允许字段续行：自身按键与键盘位掩码。
                                "right_button_down", "mid_button_down", "keyboard_value"},
                               // 允许字段集合结束。
                               error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::KeyboardMouseControl>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadInt(object, "mouse_x", message->mouse_x, error) ||
                // 字段读取续行：mouse_y。
                !ReadInt(object, "mouse_y", message->mouse_y, error) ||
                // 字段读取续行：mouse_z。
                !ReadInt(object, "mouse_z", message->mouse_z, error) ||
                // 字段读取续行：left_button_down。
                !ReadBool(object, "left_button_down", message->left_button_down, error) ||
                // 字段读取续行：right_button_down。
                !ReadBool(object, "right_button_down", message->right_button_down, error) ||
                // 字段读取续行：mid_button_down。
                !ReadBool(object, "mid_button_down", message->mid_button_down, error) ||
                // 字段读取续行：keyboard_value。
                !ReadUInt(object, "keyboard_value", message->keyboard_value, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // CustomControl：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::CustomControl: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"data"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::CustomControl>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadBytes(object, "data", message->data, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // MapClickCmd：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::MapClickCmd: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object,
                               // 允许字段续行：发送模式与前缀。
                               {"is_send_all", "robot_id", "mode", "enemy_id", "ascii", "type",
                                // 允许字段续行：地图坐标。
                                "map_x", "map_y"},
                               // 允许字段集合结束。
                               error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::MapClickCmd>();
            // is_send_all 在结构体里是 uint32（协议取值 0/1/2），所以按无符号整数读而不是 bool；
            // robot_id 是 7 字节原始数据（bytes），JSON 侧用十六进制字符串表达。
            if (!ReadUInt(object, "is_send_all", message->is_send_all, error) ||
                // 字段读取续行：robot_id（bytes）。
                !ReadBytes(object, "robot_id", message->robot_id, error) ||
                // 字段读取续行：mode。
                !ReadUInt(object, "mode", message->mode, error) ||
                // 字段读取续行：enemy_id。
                !ReadUInt(object, "enemy_id", message->enemy_id, error) ||
                // 字段读取续行：ascii。
                !ReadUInt(object, "ascii", message->ascii, error) ||
                // 字段读取续行：type。
                !ReadUInt(object, "type", message->type, error) ||
                // 字段读取续行：map_x。
                !ReadFloat(object, "map_x", message->map_x, error) ||
                // 字段读取续行：map_y。
                !ReadFloat(object, "map_y", message->map_y, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // AssemblyCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::AssemblyCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"operation", "difficulty"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::AssemblyCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "operation", message->operation, error) ||
                // 字段读取续行：difficulty。
                !ReadUInt(object, "difficulty", message->difficulty, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // RobotPerformanceSelectionCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::RobotPerformanceSelectionCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"shooter", "chassis", "sentry_control"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::RobotPerformanceSelectionCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "shooter", message->shooter, error) ||
                // 字段读取续行：chassis。
                !ReadUInt(object, "chassis", message->chassis, error) ||
                // 字段读取续行：sentry_control。
                !ReadUInt(object, "sentry_control", message->sentry_control, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // CommonCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::CommonCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"cmd_type", "param"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::CommonCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "cmd_type", message->cmd_type, error) ||
                // 字段读取续行：param。
                !ReadUInt(object, "param", message->param, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // RuneActivateCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::RuneActivateCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"activate"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::RuneActivateCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "activate", message->activate, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // DartCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::DartCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"target_id", "open", "launch_confirm"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::DartCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "target_id", message->target_id, error) ||
                // 字段读取续行：open。
                !ReadBool(object, "open", message->open, error) ||
                // 字段读取续行：launch_confirm。
                !ReadBool(object, "launch_confirm", message->launch_confirm, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // SentryCtrlCommand：构造对应上行消息，并拒绝不属于该协议结构的键。
        case MessageType::SentryCtrlCommand: {
            // 先做键白名单校验；允许字段与公开消息及 proto 字段同名。
            if (!RejectUnknown(object, {"command_id"}, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 先创建带默认值的具体消息；只有全部字段读取成功才发布给调用方。
            auto message = std::make_unique<rm2027::SentryCtrlCommand>();
            // 按顺序读取并校验字段；|| 短路使首个错误立即返回，后续字段不再读取。
            if (!ReadUInt(object, "command_id", message->command_id, error)) {
                // 校验失败，立即返回；不继续处理后续字段。
                return false;
            }
            // 全部字段合法后，将新消息独占所有权转移到输出参数。
            out = std::move(message);
            // 当前消息构造成功。
            return true;
        }
        // 下行或未知类型不能通过上行 JSON 接口构造。
        default:
            // 写入统一的不支持错误；外层通常会先按上下行类型返回 UNSUPPORTED。
            error = "不支持的 topic";
            // 校验失败，立即返回；不继续处理后续字段。
            return false;
    }
}

}  // namespace rm2027_c_detail
