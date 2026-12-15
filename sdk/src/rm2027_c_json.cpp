// rm2027_c_json.cpp：C ABI 层的最小 JSON 解析。
//
// 从 rm2027_c.cpp 拆出：JsonParser 只接受扁平 object（值必须是标量），拒绝重复键与末尾垃圾；
// 上行字段的类型/范围校验与 protobuf 组装在 rm2027_c_fields.cpp。
#include "rm2027_c_json.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace rm2027_c_detail {
// ------------------------------ 最小 JSON 解析 ------------------------------


/**
 * @brief 单遍扫描的手写 JSON 解析器，只覆盖"顶层 object + 标量值"这一子集。
 *
 * 生命周期：在栈上构造，不可拷贝；input_ 是调用方字符串的视图，必须比解析器活得久。
 * 线程安全：无共享状态，每个线程各自持有实例即可。
 * 设计意图：C ABI 只需解析 9 条上行消息的扁平字段，因此不引入第三方 JSON 库，
 * 避免给共享库增加额外依赖与 ABI 面。
 */
class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    /**
     * @brief 解析整个输入为 "键 -> 标量" 的 object，并校验没有尾部多余内容。
     * @param out 解析结果；重复键会直接失败，不做覆盖。
     * @param error 失败原因（中文短语）。
     * @return 成功返回 true；语法错误返回 false 且 out 可能已被部分填充。
     */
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
            // 重复键直接报错：静默覆盖会让"写错两个同名字段"看起来发送成功。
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
    // 收尾校验：要求输入被完整消费，拒绝 "{}x" 这类"半截合法"文本。
    bool Finish(std::string &error) {
        if (position_ != input_.size()) {
            error = "JSON 末尾存在多余内容";
            return false;
        }
        return true;
    }

    // 跳过 JSON 空白（空格/TAB/CR/LF），其它字符一律视为内容。
    void SkipWhitespace() {
        while (position_ < input_.size()) {
            const char ch = input_[position_];
            if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
                break;
            }
            ++position_;
        }
    }

    // 期望并吃掉一个定界符；成功返回 true，失败时位置不变。
    bool Consume(const char expected) {
        if (position_ < input_.size() && input_[position_] == expected) {
            ++position_;
            return true;
        }
        return false;
    }

    /**
     * @brief 解析一个标量值（string/bool/null/number）；嵌套的 object/array 不支持。
     * @param value 输出值，kind 与数据同步写入。
     * @param error 失败原因。
     * @return 成功返回 true，position_ 前移到值之后。
     * @note 注意：数字交给 strtod，语法比 JSON 宽松（如 0x10 会被当成 16），这里只用 isfinite 拦掉 inf/nan。
     */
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

    /**
     * @brief 解析一个双引号字符串（含转义），同时用于字段名与字符串值。
     * @param out 输出文本（UTF-8 字节序列）。
     * @param error 失败原因。
     * @return 成功返回 true；未闭合、控制字符未转义或非法转义返回 false。
     * @note 只认 JSON 规定的转义字符，\x / \' 之类一律报错，避免 C 风格 JSON 被误接受。
     */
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
                // JSON 规范禁止字符串内出现未转义的控制字符（如裸换行），这里直接拒绝。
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

    /**
     * @brief 解析 \uXXXX 转义并按 UTF-8 编码写入 out。
     * @param out 输出文本。
     * @param error 失败原因（截断或非十六进制字符）。
     * @return 成功返回 true。
     * @note 注意：不做代理对（surrogate pair）合并，增补平面字符（如 emoji）会被编码成两段
     *       3 字节序列，得到非法 UTF-8；当前的 9 条上行消息用不到这类字符。
     */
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

    // 只读输入视图与当前扫描位置（字节偏移）。
    std::string_view input_;
    std::size_t position_ = 0;
};

// 对外只暴露"解析顶层 object"这一入口，JsonParser 类保持文件内可见。
bool ParseJsonObject(std::string_view input, JsonObject &out, std::string &error) {
    JsonParser parser(input);
    return parser.ParseObject(out, error);
}

}  // namespace rm2027_c_detail
