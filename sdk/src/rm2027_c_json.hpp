// rm2027_c_json.hpp：C ABI 层的内部 JSON 解析与上行字段编码。
//
// 仅 rm2027_c.cpp / rm2027_c_json.cpp 使用，不对外导出。
#pragma once

// std::map：保存顶层 JSON object，并按字段名确定性遍历。
#include <map>
// std::unique_ptr：输出构造完成的多态上行消息。
#include <memory>
// std::string：字段名、字符串值与错误文本。
#include <string>
// std::string_view：不复制的待解析 JSON 输入。
#include <string_view>

// 消息类型与原生消息定义。
#include "message_codec.hpp"

// C ABI 内部实现命名空间，不导出为公共 C++ API。
namespace rm2027_c_detail {

/**
 * @brief 最小 JSON 标量值。
 * @note 同一时刻只有与 kind 对应的成员有效；其余成员保持默认值，不使用 union 以简化所有权。
 */
struct JsonValue {
    /// 值的实际类别。
    enum class Kind { Null, Bool, Number, String };
    /// 当前类别，默认 null。
    Kind kind = Kind::Null;
    /// Kind::Bool 时的布尔值。
    bool boolean = false;
    /// Kind::Number 时的 double 值；整数校验由字段读取函数完成。
    double number = 0.0;
    /// Kind::String 时的 UTF-8 文本；bytes 字段的十六进制文本也存放于此。
    std::string text;
};

/// 顶层 JSON object：字段名 -> 标量值；map 同时保证重复键可通过 emplace 检测。
using JsonObject = std::map<std::string, JsonValue>;

/**
 * @brief 解析仅含标量值的顶层 JSON object。
 * @param input 完整 JSON 文本视图，仅在调用期间有效。
 * @param out 输出对象；失败时可能已包含部分字段，调用方不得继续使用。
 * @param error 失败时写入语法错误原因。
 * @return true 表示完整输入解析成功且无重复键、无尾随内容。
 */
bool ParseJsonObject(std::string_view input, JsonObject &out, std::string &error);

/**
 * @brief 按上行消息白名单将 JSON 标量转换为具体消息。
 * @param type 目标上行消息类型。
 * @param object 已解析的 JSON object。
 * @param out 成功时接收新消息的独占所有权；失败时保持原指针不变。
 * @param error 失败时写入未知字段、类型、范围或十六进制格式原因。
 * @return true 表示全部字段合法；false 表示不能构造合法消息。
 */
bool BuildUpstream(rm2027::MessageType type, const JsonObject &object,
                   // 参数续行：输出消息与错误文本。
                   std::unique_ptr<rm2027::Message> &out, std::string &error);

}  // namespace rm2027_c_detail
