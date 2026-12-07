// rm2027_c.cpp：句柄式 C ABI 实现（异常全捕获、线程局部错误、最小 JSON 解析）。
//
// JSON 解析器只服务于 9 条上行消息的扁平字段，支持 int/double/bool/string；
// bytes 字段用十六进制字符串表示。解析失败一律返回 RM2027_ERR_INVALID_JSON。
#include "rm2027_sdk/rm2027_c.h"

#include "message_codec.hpp"
#include "rm2027_sdk/client.hpp"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace {

thread_local std::string g_thread_error;
thread_local std::string g_scratch;

void SetThreadError(std::string text) { g_thread_error = std::move(text); }

// ------------------------------ 最小 JSON 解析 ------------------------------

struct JsonValue {
    enum class Kind { Null, Bool, Number, String };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
};

using JsonObject = std::map<std::string, JsonValue>;

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    bool ParseObject(JsonObject &out, std::string &error) {
        SkipWhitespace();
        if (!Consume('{')) {
            error = "顶层必须是 JSON object";
            return false;
        }
        SkipWhitespace();
        if (Consume('}')) {
            SkipWhitespace();
            return Finish(error);
        }
        while (true) {
            SkipWhitespace();
            std::string key;
            if (!ParseString(key, error)) {
                return false;
            }
            SkipWhitespace();
            if (!Consume(':')) {
                error = "字段后缺少 ':'";
                return false;
            }
            SkipWhitespace();
            JsonValue value;
            if (!ParseValue(value, error)) {
                return false;
            }
            if (!out.emplace(std::move(key), std::move(value)).second) {
                error = "JSON 中存在重复字段";
                return false;
            }
            SkipWhitespace();
            if (Consume(',')) {
                continue;
            }
            if (Consume('}')) {
                break;
            }
            error = "缺少 ',' 或 '}'";
            return false;
        }
        SkipWhitespace();
        return Finish(error);
    }

private:
    bool Finish(std::string &error) {
        if (position_ != input_.size()) {
            error = "JSON 末尾存在多余内容";
            return false;
        }
        return true;
    }

    void SkipWhitespace() {
        while (position_ < input_.size()) {
            const char ch = input_[position_];
            if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
                break;
            }
            ++position_;
        }
    }

    bool Consume(const char expected) {
        if (position_ < input_.size() && input_[position_] == expected) {
            ++position_;
            return true;
        }
        return false;
    }

    bool ParseValue(JsonValue &value, std::string &error) {
        if (position_ >= input_.size()) {
            error = "缺少字段值";
            return false;
        }
        const char ch = input_[position_];
        if (ch == '"') {
            value.kind = JsonValue::Kind::String;
            return ParseString(value.text, error);
        }
        if (ch == 't' || ch == 'f') {
            if (input_.substr(position_, 4) == "true") {
                value.kind = JsonValue::Kind::Bool;
                value.boolean = true;
                position_ += 4;
                return true;
            }
            if (input_.substr(position_, 5) == "false") {
                value.kind = JsonValue::Kind::Bool;
                value.boolean = false;
                position_ += 5;
                return true;
            }
            error = "非法布尔字面量";
            return false;
        }
        if (ch == 'n') {
            if (input_.substr(position_, 4) == "null") {
                value.kind = JsonValue::Kind::Null;
                position_ += 4;
                return true;
            }
            error = "非法 null 字面量";
            return false;
        }
        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            const std::string text(input_.substr(position_));
            char *end = nullptr;
            const double number = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || !std::isfinite(number)) {
                error = "非法数字";
                return false;
            }
            position_ += static_cast<std::size_t>(end - text.c_str());
            value.kind = JsonValue::Kind::Number;
            value.number = number;
            return true;
        }
        error = std::string("不支持的 JSON 值起始字符 '") + ch + "'";
        return false;
    }

    bool ParseString(std::string &out, std::string &error) {
        if (!Consume('"')) {
            error = "字段名必须是字符串";
            return false;
        }
        out.clear();
        while (position_ < input_.size()) {
            const char ch = input_[position_++];
            if (ch == '"') {
                return true;
            }
            if (static_cast<unsigned char>(ch) < 0x20) {
                error = "字符串包含未转义控制字符";
                return false;
            }
            if (ch != '\\') {
                out += ch;
                continue;
            }
            if (position_ >= input_.size()) {
                error = "转义序列被截断";
                return false;
            }
            const char escaped = input_[position_++];
            switch (escaped) {
                case '"':
                    out += '"';
                    break;
                case '\\':
                    out += '\\';
                    break;
                case '/':
                    out += '/';
                    break;
                case 'b':
                    out += '\b';
                    break;
                case 'f':
                    out += '\f';
                    break;
                case 'n':
                    out += '\n';
                    break;
                case 'r':
                    out += '\r';
                    break;
                case 't':
                    out += '\t';
                    break;
                case 'u':
                    if (!ParseUnicodeEscape(out, error)) {
                        return false;
                    }
                    break;
                default:
                    error = "不支持的转义字符";
                    return false;
            }
        }
        error = "字符串未闭合";
        return false;
    }

    bool ParseUnicodeEscape(std::string &out, std::string &error) {
        if (position_ + 4 > input_.size()) {
            error = "\\u 转义被截断";
            return false;
        }
        unsigned codepoint = 0;
        for (int i = 0; i < 4; ++i) {
            const char ch = input_[position_++];
            codepoint <<= 4;
            if (ch >= '0' && ch <= '9') {
                codepoint |= static_cast<unsigned>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                codepoint |= static_cast<unsigned>(ch - 'a' + 10);
            } else if (ch >= 'A' && ch <= 'F') {
                codepoint |= static_cast<unsigned>(ch - 'A' + 10);
            } else {
                error = "\\u 转义包含非十六进制字符";
                return false;
            }
        }
        if (codepoint <= 0x7F) {
            out += static_cast<char>(codepoint);
        } else if (codepoint <= 0x7FF) {
            out += static_cast<char>(0xC0 | (codepoint >> 6));
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        } else {
            out += static_cast<char>(0xE0 | (codepoint >> 12));
            out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        }
        return true;
    }

    std::string_view input_;
    std::size_t position_ = 0;
};

// ------------------------------ 字段读取与消息构造 ------------------------------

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

}  // namespace

// 不透明句柄定义：cls 放在最后声明，确保析构时先停止网络线程。
struct rm2027_client {
    rm2027_client(const char *host, const char *port, const char *client_id, const bool qos1)
        : client(rm2027::Client::Options{host, port == nullptr ? "3333" : port,
                                         client_id == nullptr ? "rm2027_sdk" : client_id, qos1,
                                         5}) {
        client.on_any([this](const std::string_view topic, const std::string_view payload) {
            OnMessage(topic, payload);
        });
    }

    void SetLastError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
        last_error_text = std::move(text);
    }

    void OnMessage(const std::string_view topic, const std::string_view payload) {
        const std::string topic_text(topic);
        std::string fields_json = "{}";
        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        if (rm2027::internal::TypeFromTopic(topic, type)) {
            std::string error;
            auto message = rm2027::internal::DecodeMessage(type, payload, error);
            if (message) {
                fields_json = rm2027::internal::FieldsToJson(*message);
            }
        }

        count.fetch_add(1, std::memory_order_relaxed);
        rm2027_message_cb callback = nullptr;
        void *callback_user = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            last_topic = topic_text;
            last_fields_json = fields_json;
            last_error_text.clear();
            callback = cb;
            callback_user = user;
        }
        if (callback != nullptr) {
            callback(topic_text.c_str(), fields_json.c_str(), callback_user);
        }
    }

    rm2027_message_cb cb = nullptr;
    void *user = nullptr;
    mutable std::mutex mutex;
    std::string last_topic;
    std::string last_fields_json = "{}";
    std::string last_error_text;
    std::atomic<unsigned long long> count{0};

    rm2027::Client client;
};

extern "C" {

RM2027_API rm2027_client *rm_client_new(const char *host, const char *port,
                                        const char *client_id, const int subscribe_qos1) {
    try {
        g_thread_error.clear();
        if (host == nullptr || host[0] == '\0') {
            SetThreadError("host 不能为空");
            return nullptr;
        }
        return new rm2027_client(host, port, client_id, subscribe_qos1 != 0);
    } catch (const std::bad_alloc &) {
        SetThreadError("内存不足");
        return nullptr;
    } catch (...) {
        SetThreadError("创建客户端失败");
        return nullptr;
    }
}

RM2027_API void rm_client_destroy(rm2027_client *client) {
    try {
        delete client;
    } catch (...) {
        // 析构中的异常同样不得穿越 C 边界。
    }
}

RM2027_API int rm_client_start(rm2027_client *client) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        client->client.start();
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("start 异常");
        return RM2027_ERR_INTERNAL;
    }
}

RM2027_API int rm_client_stop(rm2027_client *client) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        client->client.stop();
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("stop 异常");
        return RM2027_ERR_INTERNAL;
    }
}

RM2027_API int rm_client_send_json(rm2027_client *client, const char *topic, const char *json) {
    try {
        g_thread_error.clear();
        if (client == nullptr || topic == nullptr || json == nullptr) {
            SetThreadError("client/topic/json 不能为空");
            return RM2027_ERR_INVALID_ARG;
        }

        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        if (!rm2027::internal::TypeFromTopic(topic, type)) {
            SetThreadError(std::string("未知 topic: ") + topic);
            return RM2027_ERR_UNKNOWN_TOPIC;
        }
        if (!rm2027::internal::IsUpstream(type)) {
            SetThreadError("该 topic 不是上行消息，不能发送");
            return RM2027_ERR_UNSUPPORTED;
        }

        JsonObject object;
        std::string error;
        JsonParser parser(json);
        if (!parser.ParseObject(object, error)) {
            SetThreadError("非法 JSON: " + error);
            client->SetLastError(g_thread_error);
            return RM2027_ERR_INVALID_JSON;
        }

        std::unique_ptr<rm2027::Message> message;
        if (!BuildUpstream(type, object, message, error)) {
            SetThreadError("字段错误: " + error);
            client->SetLastError(g_thread_error);
            return RM2027_ERR_INVALID_JSON;
        }

        if (!client->client.send(std::move(message))) {
            std::string reason = client->client.last_error();
            if (reason.empty()) {
                reason = "发送失败";
            }
            SetThreadError(reason);
            client->SetLastError(reason);
            return RM2027_ERR_NOT_CONNECTED;
        }
        client->SetLastError(std::string{});
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("send_json 异常");
        return RM2027_ERR_INTERNAL;
    }
}

RM2027_API void rm_client_set_message_cb(rm2027_client *client, rm2027_message_cb cb, void *user) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return;
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        client->cb = cb;
        client->user = user;
    } catch (...) {
        SetThreadError("set_message_cb 异常");
    }
}

RM2027_API const char *rm_client_last_error(rm2027_client *client) {
    try {
        if (!g_thread_error.empty()) {
            return g_thread_error.c_str();
        }
        if (client == nullptr) {
            return "";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_error_text;
        if (g_scratch.empty()) {
            // C ABI 层没有错误时，回退到 SDK 后台线程记录的最近一次连接/解析错误。
            g_scratch = client->client.last_error();
        }
        return g_scratch.c_str();
    } catch (...) {
        return "last_error 异常";
    }
}

RM2027_API unsigned long long rm_client_message_count(rm2027_client *client) {
    try {
        return client == nullptr ? 0ULL : client->count.load(std::memory_order_relaxed);
    } catch (...) {
        return 0ULL;
    }
}

RM2027_API const char *rm_client_message_name(rm2027_client *client) {
    try {
        if (client == nullptr) {
            return "";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_topic;
        return g_scratch.c_str();
    } catch (...) {
        return "";
    }
}

RM2027_API const char *rm_client_message_fields_json(rm2027_client *client) {
    try {
        if (client == nullptr) {
            return "{}";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_fields_json;
        return g_scratch.c_str();
    } catch (...) {
        return "{}";
    }
}

}  // extern "C"
