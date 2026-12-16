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
// 公共接口：JSON 文本构建与转义工具。
public:
    // 构造解析器并绑定输入视图；不复制 JSON 文本，input 必须存活到 ParseObject 结束。
    explicit JsonParser(std::string_view input) : input_(input) {}

    /**
     * @brief 解析整个输入为 "键 -> 标量" 的 object，并校验没有尾部多余内容。
     * @param out 解析结果；重复键会直接失败，不做覆盖。
     * @param error 失败原因（中文短语）。
     * @return 成功返回 true；语法错误返回 false 且 out 可能已被部分填充。
     */
    bool ParseObject(JsonObject &out, std::string &error) {
        // 跳过起始或当前位置的 JSON 空白。
        SkipWhitespace();
        // 顶层只接受 object；第一个非空白字符必须是 {。
        if (!Consume('{')) {
            // 写入顶层类型错误，不继续解析数组或标量。
            error = "顶层必须是 JSON object";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 跳过起始或当前位置的 JSON 空白。
        SkipWhitespace();
        // 空 object 的右括号可直接结束，避免进入“先解析字段名”的循环。
        if (Consume('}')) {
            // 跳过起始或当前位置的 JSON 空白。
            SkipWhitespace();
            // 空对象解析完成，继续校验右括号后是否还有尾随内容。
            return Finish(error);
        }
        // 逐字段解析直到遇到 object 的结束右括号；逗号决定是否继续下一轮。
        while (true) {
            // 跳过起始或当前位置的 JSON 空白。
            SkipWhitespace();
            // 保存当前字段名；解析成功后会移动到 JsonObject。
            std::string key;
            // 字段名必须是双引号 JSON 字符串，并处理其中的转义。
            if (!ParseString(key, error)) {
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 跳过起始或当前位置的 JSON 空白。
            SkipWhitespace();
            // 字段名与值之间必须有冒号。
            if (!Consume(':')) {
                // 记录缺少冒号的语法错误。
                error = "字段后缺少 ':'";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 跳过起始或当前位置的 JSON 空白。
            SkipWhitespace();
            // 创建默认 null 的标量值，由 ParseValue 同步写入 kind 与对应内容。
            JsonValue value;
            // 解析一个标量；嵌套 object/array 会在此被拒绝。
            if (!ParseValue(value, error)) {
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 重复键直接报错：静默覆盖会让"写错两个同名字段"看起来发送成功。
            if (!out.emplace(std::move(key), std::move(value)).second) {
                // 重复字段可能掩盖调用方配置错误，因此按非法输入处理。
                error = "JSON 中存在重复字段";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 跳过起始或当前位置的 JSON 空白。
            SkipWhitespace();
            // 逗号表示后面还有字段；继续循环解析下一个键。
            if (Consume(',')) {
                // 回到循环开头，跳过本轮流结束逻辑。
                continue;
            }
            // 空 object 的右括号可直接结束，避免进入“先解析字段名”的循环。
            if (Consume('}')) {
                // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                break;
            }
            // 既不是逗号也不是右括号，说明字段之间缺少分隔符或对象未闭合。
            error = "缺少 ',' 或 '}'";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 跳过起始或当前位置的 JSON 空白。
        SkipWhitespace();
        // 空对象解析完成，继续校验右括号后是否还有尾随内容。
        return Finish(error);
    }

// 内部实现：字符转义与 JSON 字符串拼接。
private:
    // 收尾校验：要求输入被完整消费，拒绝 "{}x" 这类"半截合法"文本。
    bool Finish(std::string &error) {
        // Finish 中要求扫描位置恰好到达输入末尾，防止接受 "{}garbage"。
        if (position_ != input_.size()) {
            // 记录尾随非空白内容错误。
            error = "JSON 末尾存在多余内容";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 输入已完整消费，JSON 语法层面通过。
        return true;
    }

    // 跳过 JSON 空白（空格/TAB/CR/LF），其它字符一律视为内容。
    void SkipWhitespace() {
        // 只要未到末尾就查看当前字节。
        while (position_ < input_.size()) {
            // 读取当前待判定字符，不移动扫描位置。
            const char ch = input_[position_];
            // 空格、制表、换行和回车属于 JSON 空白；遇到其他字符立即停止跳过。
            if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
                // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                break;
            }
            // 消费一个空白字符，仅推进字节偏移。
            ++position_;
        }
    }

    // 期望并吃掉一个定界符；成功返回 true，失败时位置不变。
    bool Consume(const char expected) {
        // 只有未越界且当前字符等于期望定界符时才消费。
        if (position_ < input_.size() && input_[position_] == expected) {
            // 消费一个空白字符，仅推进字节偏移。
            ++position_;
            // 定界符匹配成功。
            return true;
        }
        // 解析失败，立即返回；out 可能保留已解析的部分内容。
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
        // 读取值前先检查是否缺少内容。
        if (position_ >= input_.size()) {
            // 输入在冒号后结束，没有可解析的值。
            error = "缺少字段值";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 读取当前待判定字符，不移动扫描位置。
        const char ch = input_[position_];
        // 双引号开头：按 JSON 字符串解析。
        if (ch == '"') {
            // 先标记字符串类别，文本由 ParseString 写入。
            value.kind = JsonValue::Kind::String;
            // 直接返回字符串解析结果；成功时位置已移到结束引号之后。
            return ParseString(value.text, error);
        }
        // t/f 只可能对应 true/false 字面量。
        if (ch == 't' || ch == 'f') {
            // 检查当前位置开始的四个字节是否恰为 true；substr 越界时只会返回较短文本，因此不会误匹配。
            if (input_.substr(position_, 4) == "true") {
                // 标记布尔类型。
                value.kind = JsonValue::Kind::Bool;
                // 保存 true 值。
                value.boolean = true;
                // 消费 true 的四个字符。
                position_ += 4;
                // 字面量解析成功。
                return true;
            }
            // 检查当前位置是否为完整的 false 字面量。
            if (input_.substr(position_, 5) == "false") {
                // 标记布尔类型。
                value.kind = JsonValue::Kind::Bool;
                // 保存 false 值；kind 已在前面统一标记。
                value.boolean = false;
                // 消费 false 的五个字符。
                position_ += 5;
                // 字面量解析成功。
                return true;
            }
            // t/f 开头但不是受支持的完整 true/false。
            error = "非法布尔字面量";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // n 开头只接受 null。
        if (ch == 'n') {
            // 匹配四字符 null；越界或不匹配均走错误分支。
            if (input_.substr(position_, 4) == "null") {
                // 标记 null；其余值成员保持默认，字段读取时会按缺失处理。
                value.kind = JsonValue::Kind::Null;
                // 消费 true 的四个字符。
                position_ += 4;
                // 字面量解析成功。
                return true;
            }
            // n 开头但不是 null，拒绝非法字面量。
            error = "非法 null 字面量";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 数字仅在负号或数字字符开头时进入；加号、.5 等 JSON 不接受的形式不会进入此分支。
        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            // 复制当前位置之后的文本供 strtod 使用；这是为了得到 NUL 结尾的 C 字符串。
            const std::string text(input_.substr(position_));
            // end 由 strtod 设为未消费位置，用于计算实际数字长度。
            char *end = nullptr;
            // 调用 C 标准库转换；它可能接受部分非严格 JSON 数字语法（如十六进制），此处未额外校验完整 JSON 数字文法（需作者确认是否收紧）。
            const double number = std::strtod(text.c_str(), &end);
            // end 未前进表示没有数字；inf/nan 等非有限结果也被拒绝。
            if (end == text.c_str() || !std::isfinite(number)) {
                // 写入数字转换失败原因。
                error = "非法数字";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 按 strtod 实际消费的字节数推进原输入位置；尾随字符留给对象分隔符检查。
            position_ += static_cast<std::size_t>(end - text.c_str());
            // 标记数值类别。
            value.kind = JsonValue::Kind::Number;
            // 保存 double；整数/uint32/float 等范围由字段读取函数继续校验。
            value.number = number;
            // 字面量解析成功。
            return true;
        }
        // 其他起始字符（包括 [、{、引号外的非法字符）统一拒绝。
        error = std::string("不支持的 JSON 值起始字符 '") + ch + "'";
        // 解析失败，立即返回；out 可能保留已解析的部分内容。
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
        // 字符串必须以双引号开始；字段名错误与值错误共用此函数。
        if (!Consume('"')) {
            // 记录起始引号缺失；用于字段值时文案仍如此，属于现有错误文本。
            error = "字段名必须是字符串";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 清空输出字符串，准备追加解码后的 UTF-8 字节。
        out.clear();
        // 只要未到末尾就查看当前字节。
        while (position_ < input_.size()) {
            // 读取当前字符并立即推进位置；反斜杠后的转义字符将在下一轮单独读取。
            const char ch = input_[position_++];
            // 双引号开头：按 JSON 字符串解析。
            if (ch == '"') {
                // 字面量解析成功。
                return true;
            }
            // 拒绝未转义的 ASCII 控制字符；先转 unsigned char 避免符号扩展。
            if (static_cast<unsigned char>(ch) < 0x20) {
                // JSON 规范禁止字符串内出现未转义的控制字符（如裸换行），这里直接拒绝。
                error = "字符串包含未转义控制字符";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 普通字符（包括 UTF-8 后续字节）无需转义，直接追加。
            if (ch != '\\') {
                // 复制普通字符到输出。
                out += ch;
                // 回到循环开头，跳过本轮流结束逻辑。
                continue;
            }
            // 读取值前先检查是否缺少内容。
            if (position_ >= input_.size()) {
                // 输入在反斜杠后结束，转义不完整。
                error = "转义序列被截断";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
            // 读取并消费反斜杠后的转义类型字符。
            const char escaped = input_[position_++];
            // 按转义字符类型补充转义文本。
            switch (escaped) {
                // JSON \"：输出一个双引号。
                case '"':
                    // 追加双引号转义。
                    out += '"';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // JSON \\：输出一个反斜杠。
                case '\\':
                    // 追加反斜杠转义。
                    out += '\\';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // JSON \/：输出普通斜杠。
                case '/':
                    // 追加正斜杠转义。
                    out += '/';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \b：输出退格字符。
                case 'b':
                    // 追加退格符转义。
                    out += '\b';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \f：输出换页字符。
                case 'f':
                    // 追加换页符转义。
                    out += '\f';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \n：输出换行字符。
                case 'n':
                    // 追加换行符转义。
                    out += '\n';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \r：输出回车字符。
                case 'r':
                    // 追加回车符转义。
                    out += '\r';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \t：输出水平制表符。
                case 't':
                    // 追加制表符转义。
                    out += '\t';
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // \u：继续读取四位十六进制码点。
                case 'u':
                    // 解析 \uXXXX 并编码为 UTF-8；失败时直接返回。
                    if (!ParseUnicodeEscape(out, error)) {
                        // 解析失败，立即返回；out 可能保留已解析的部分内容。
                        return false;
                    }
                    // 当前转义已处理，退出转义 switch，继续扫描字符串后续字符。
                    break;
                // 不属于 JSON 允许的转义字母，进入错误分支。
                default:
                    // 拒绝 \x、\' 等非 JSON 标准转义。
                    error = "不支持的转义字符";
                    // 解析失败，立即返回；out 可能保留已解析的部分内容。
                    return false;
            }
        }
        // 扫描到输入末尾仍未遇到结束双引号。
        error = "字符串未闭合";
        // 解析失败，立即返回；out 可能保留已解析的部分内容。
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
        // \u 后必须还有四个字符；该加法在当前输入长度内不会发生实际溢出风险。
        if (position_ + 4 > input_.size()) {
            // 四位十六进制数字不完整。
            error = "\\u 转义被截断";
            // 解析失败，立即返回；out 可能保留已解析的部分内容。
            return false;
        }
        // 累积四位十六进制数表示的 Unicode 码点。
        unsigned codepoint = 0;
        // 固定读取四个 hex 数字。
        for (int i = 0; i < 4; ++i) {
            // 读取当前字符并立即推进位置；反斜杠后的转义字符将在下一轮单独读取。
            const char ch = input_[position_++];
            // 已有高位左移四位，为当前数字腾出低四位。
            codepoint <<= 4;
            // 接受数字 0~9。
            if (ch >= '0' && ch <= '9') {
                // 将当前 hex 数值按位或到码点低位。
                codepoint |= static_cast<unsigned>(ch - '0');
            // 接受小写 a~f。
            } else if (ch >= 'a' && ch <= 'f') {
                // 将当前 hex 数值按位或到码点低位。
                codepoint |= static_cast<unsigned>(ch - 'a' + 10);
            // 接受大写 A~F。
            } else if (ch >= 'A' && ch <= 'F') {
                // 将当前 hex 数值按位或到码点低位。
                codepoint |= static_cast<unsigned>(ch - 'A' + 10);
            // 其他非 ASCII 码点按 UTF-8 多字节编码。
            } else {
                // 四位中出现非 hex 字符，拒绝该转义。
                error = "\\u 转义包含非十六进制字符";
                // 解析失败，立即返回；out 可能保留已解析的部分内容。
                return false;
            }
        }
        // U+0000~U+007F 使用单字节 UTF-8。
        if (codepoint <= 0x7F) {
            // ASCII 码点直接追加。
            out += static_cast<char>(codepoint);
        // 双字节 UTF-8 分支。
        } else if (codepoint <= 0x7FF) {
            // 输出两字节编码的首字节：110xxxxx + 高五位。
            out += static_cast<char>(0xC0 | (codepoint >> 6));
            // 输出两字节编码的续字节：10xxxxxx + 低六位。
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        // 其余码点按三字节 UTF-8 编码。
        } else {
            // 输出三字节编码首字节及高四位。
            out += static_cast<char>(0xE0 | (codepoint >> 12));
            // 输出中间续字节，携带码点中间六位。
            out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            // 输出两字节编码的续字节：10xxxxxx + 低六位。
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        }
        // Unicode 转义已全部编码写入，返回成功。
        return true;
    }

    // 只读输入视图与当前扫描位置（字节偏移）。
    std::string_view input_;
    // 下一个待扫描字节的偏移；0 表示尚未消费输入。
    std::size_t position_ = 0;
};

// 对外只暴露"解析顶层 object"这一入口，JsonParser 类保持文件内可见。
bool ParseJsonObject(std::string_view input, JsonObject &out, std::string &error) {
    // 在栈上创建无共享状态的解析器。
    JsonParser parser(input);
    // 转发解析结果；函数返回后 input_ 视图失效，但不会被再次使用。
    return parser.ParseObject(out, error);
}

}  // namespace rm2027_c_detail
