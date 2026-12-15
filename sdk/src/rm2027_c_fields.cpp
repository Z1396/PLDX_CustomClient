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
                   std::string &error) {
    for (const auto &[key, value] : object) {
        bool ok = false;
        for (const auto candidate : allowed) {
            if (key == candidate) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            error = "未知字段: " + key;
            return false;
        }
    }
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::Number) {
        error = std::string(key) + " 必须是整数";
        return false;
    }
    const double value = it->second.number;
    if (value < 0.0 || value > 4294967295.0 || std::floor(value) != value) {
        error = std::string(key) + " 超出 uint32 范围";
        return false;
    }
    out = static_cast<std::uint32_t>(value);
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::Number) {
        error = std::string(key) + " 必须是整数";
        return false;
    }
    const double value = it->second.number;
    if (value < -2147483648.0 || value > 2147483647.0 || std::floor(value) != value) {
        error = std::string(key) + " 超出 int32 范围";
        return false;
    }
    out = static_cast<std::int32_t>(value);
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::Bool) {
        error = std::string(key) + " 必须是 bool";
        return false;
    }
    out = it->second.boolean;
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::Number) {
        error = std::string(key) + " 必须是数字";
        return false;
    }
    if (!std::isfinite(it->second.number)) {
        error = std::string(key) + " 必须是有限数字";
        return false;
    }
    out = static_cast<float>(it->second.number);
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::String) {
        error = std::string(key) + " 必须是字符串";
        return false;
    }
    out = it->second.text;
    return true;
}

// 单个十六进制字符转数值；非法字符返回 -1（调用方据此报错）。
int HexDigit(const char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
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
    std::string_view view(text);
    if (view.size() >= 2 && view[0] == '0' && (view[1] == 'x' || view[1] == 'X')) {
        view.remove_prefix(2);
    }
    if (view.size() % 2 != 0) {
        error = "十六进制字符串长度必须为偶数";
        return false;
    }
    out.clear();
    out.reserve(view.size() / 2);
    for (std::size_t i = 0; i < view.size(); i += 2) {
        const int high = HexDigit(view[i]);
        const int low = HexDigit(view[i + 1]);
        if (high < 0 || low < 0) {
            error = "十六进制字符串包含非法字符";
            return false;
        }
        out += static_cast<char>((high << 4) | low);
    }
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
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind == JsonValue::Kind::Null) {
        return true;
    }
    if (it->second.kind != JsonValue::Kind::String) {
        error = std::string(key) + " 必须是十六进制字符串";
        return false;
    }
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
                   std::unique_ptr<rm2027::Message> &out, std::string &error) {
    using rm2027::MessageType;
    switch (type) {
        case MessageType::KeyboardMouseControl: {
            if (!RejectUnknown(object,
                               {"mouse_x", "mouse_y", "mouse_z", "left_button_down",
                                "right_button_down", "mid_button_down", "keyboard_value"},
                               error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::KeyboardMouseControl>();
            if (!ReadInt(object, "mouse_x", message->mouse_x, error) ||
                !ReadInt(object, "mouse_y", message->mouse_y, error) ||
                !ReadInt(object, "mouse_z", message->mouse_z, error) ||
                !ReadBool(object, "left_button_down", message->left_button_down, error) ||
                !ReadBool(object, "right_button_down", message->right_button_down, error) ||
                !ReadBool(object, "mid_button_down", message->mid_button_down, error) ||
                !ReadUInt(object, "keyboard_value", message->keyboard_value, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::CustomControl: {
            if (!RejectUnknown(object, {"data"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::CustomControl>();
            if (!ReadBytes(object, "data", message->data, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::MapClickCmd: {
            if (!RejectUnknown(object,
                               {"is_send_all", "robot_id", "mode", "enemy_id", "ascii", "type",
                                "map_x", "map_y"},
                               error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::MapClickCmd>();
            // is_send_all 在结构体里是 uint32（协议取值 0/1/2），所以按无符号整数读而不是 bool；
            // robot_id 是 7 字节原始数据（bytes），JSON 侧用十六进制字符串表达。
            if (!ReadUInt(object, "is_send_all", message->is_send_all, error) ||
                !ReadBytes(object, "robot_id", message->robot_id, error) ||
                !ReadUInt(object, "mode", message->mode, error) ||
                !ReadUInt(object, "enemy_id", message->enemy_id, error) ||
                !ReadUInt(object, "ascii", message->ascii, error) ||
                !ReadUInt(object, "type", message->type, error) ||
                !ReadFloat(object, "map_x", message->map_x, error) ||
                !ReadFloat(object, "map_y", message->map_y, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::AssemblyCommand: {
            if (!RejectUnknown(object, {"operation", "difficulty"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::AssemblyCommand>();
            if (!ReadUInt(object, "operation", message->operation, error) ||
                !ReadUInt(object, "difficulty", message->difficulty, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::RobotPerformanceSelectionCommand: {
            if (!RejectUnknown(object, {"shooter", "chassis", "sentry_control"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::RobotPerformanceSelectionCommand>();
            if (!ReadUInt(object, "shooter", message->shooter, error) ||
                !ReadUInt(object, "chassis", message->chassis, error) ||
                !ReadUInt(object, "sentry_control", message->sentry_control, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::CommonCommand: {
            if (!RejectUnknown(object, {"cmd_type", "param"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::CommonCommand>();
            if (!ReadUInt(object, "cmd_type", message->cmd_type, error) ||
                !ReadUInt(object, "param", message->param, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::RuneActivateCommand: {
            if (!RejectUnknown(object, {"activate"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::RuneActivateCommand>();
            if (!ReadUInt(object, "activate", message->activate, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::DartCommand: {
            if (!RejectUnknown(object, {"target_id", "open", "launch_confirm"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::DartCommand>();
            if (!ReadUInt(object, "target_id", message->target_id, error) ||
                !ReadBool(object, "open", message->open, error) ||
                !ReadBool(object, "launch_confirm", message->launch_confirm, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        case MessageType::SentryCtrlCommand: {
            if (!RejectUnknown(object, {"command_id"}, error)) {
                return false;
            }
            auto message = std::make_unique<rm2027::SentryCtrlCommand>();
            if (!ReadUInt(object, "command_id", message->command_id, error)) {
                return false;
            }
            out = std::move(message);
            return true;
        }
        default:
            error = "不支持的 topic";
            return false;
    }
}

}  // namespace rm2027_c_detail
