// string_utils.hpp：应用层通用字符串工具。
// 线程模型：纯函数，只读输入并返回新字符串，可在任意线程调用。
// 上下游：供命令行、TOML/ini 配置、MQTT 地址等输入清理路径复用。
// 不变量：只裁剪首尾四种 ASCII 空白，不修改调用方输入，也不裁剪内部空白。

#pragma once

// std::size_t：首尾下标。
#include <cstddef>
// std::string：返回裁剪后的拥有型字符串。
#include <string>
// std::string_view：不复制的输入切片。
#include <string_view>

namespace RoboGo::app {

/**
 * @brief 去掉字符串首尾的 ASCII 空白（空格/制表/回车/换行），不依赖 locale。
 * @param text 待裁剪文本；内部不会修改原字符串。
 * @return 裁剪后复制得到的 std::string；若全是空白则返回空串。
 * @note 命令行、配置文件、MQTT 地址输入都可能有前后空格，统一走这里避免各写一份。
 *       不处理 Unicode 空白，也不裁剪字符串内部空白。
 */
inline std::string TrimAscii(std::string_view text) {
    // 判断单个字符是否属于本函数支持的四种 ASCII 空白。
    const auto is_space = [](const char character) {
        // 空格、水平制表、回车、换行。
        return character == ' ' || character == '\t' || character == '\r' || character == '\n';
    };
    // begin 指向第一个非空白字符，初始为字符串开头。
    std::size_t begin = 0;
    // end 指向最后一个待保留字符的后一位，初始为字符串长度。
    std::size_t end = text.size();
    // 从前向后跳过空白；begin<end 防止越界，也防止全空白时继续前进。
    while (begin < end && is_space(text[begin])) {
        // 遇到首个非空白字符前持续右移 begin。
        ++begin;
    }
    // 从后向前跳过空白；end>begin 保证不会越过左侧起点。
    while (end > begin && is_space(text[end - 1])) {
        // 遇到末尾首个非空白字符前持续左移 end。
        --end;
    }
    // substr 复制 [begin, end) 区间，再隐式构造 std::string 返回。
    return std::string(text.substr(begin, end - begin));
}

}  // namespace RoboGo::app
