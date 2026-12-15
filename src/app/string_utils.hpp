// string_utils.hpp：应用层通用字符串工具。
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace RoboGo::app {

// 去掉首尾 ASCII 空白（空格/制表/回车/换行），不依赖 locale。
// 命令行、配置文件、MQTT 地址输入都可能有前后空格，统一走这里避免各写一份。
inline std::string TrimAscii(std::string_view text) {
    const auto is_space = [](const char character) {
        return character == ' ' || character == '\t' || character == '\r' || character == '\n';
    };
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) {
        ++begin;
    }
    while (end > begin && is_space(text[end - 1])) {
        --end;
    }
    // .substr() 会复制字符串，这里用 view 转换为 string。
    return std::string(text.substr(begin, end - begin));
}

}  // namespace RoboGo::app
