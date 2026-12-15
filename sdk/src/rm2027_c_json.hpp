// rm2027_c_json.hpp：C ABI 层的内部 JSON 解析与上行字段编码。
//
// 仅 rm2027_c.cpp / rm2027_c_json.cpp 使用，不对外导出。
#pragma once

#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "message_codec.hpp"

namespace rm2027_c_detail {

// 最小 JSON 值：只支持 null / bool / number / string 四种标量。
struct JsonValue {
    enum class Kind { Null, Bool, Number, String };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
};

// 顶层 JSON object：键 -> 标量值。
using JsonObject = std::map<std::string, JsonValue>;

// 解析顶层 JSON object；失败时 error 带可读原因。
bool ParseJsonObject(std::string_view input, JsonObject &out, std::string &error);

// 把 JSON 字段编码成待发布的上行消息；字段缺失/类型不符/含未知键时返回 false。
bool BuildUpstream(rm2027::MessageType type, const JsonObject &object,
                   std::unique_ptr<rm2027::Message> &out, std::string &error);

}  // namespace rm2027_c_detail
