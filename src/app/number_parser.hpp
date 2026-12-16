// number_parser.hpp：无异常的整数解析（C++23 std::expected + std::from_chars）。
// 取代原先 std::stoi / std::atoi + try-catch 的写法：不抛异常、不分配、失败带原因。
// 线程模型：所有函数均为纯函数/模板，只读入参，可在任意线程并发调用。
// 关键约束：必须消费完整字符串；不跳过前导空白，也不接受数字后的多余字符。
// 上下游：供启动参数、配置、机器人 ID 等需要严格整数解析的模块调用，不依赖具体业务状态。
// 不变量：解析不跳过空白、不消费部分字符串；无符号与有符号目标都必须通过最终类型范围检查。

#pragma once

// std::from_chars：不分配、不抛异常的底层整数转换。
#include <charconv>
// std::expected/std::unexpected：成功值或具体错误。
#include <expected>
// std::numeric_limits：目标整数类型的上下界。
#include <limits>
// std::string_view：只读输入切片，避免解析时复制。
#include <string_view>
// std::errc：from_chars 的错误码。
#include <system_error>
// std::is_integral/std::is_same：限制 T 必须是非 bool 整数。
#include <type_traits>

namespace RoboGo::app {

// 解析失败的具体原因：用于日志与单测，避免「一个 nullopt 什么都说不清」。
enum class IntegerParseError {
    // 输入为空
    Empty,
    // 开头不是合法十进制数字
    InvalidCharacter,
    // 超出目标类型（或 long long）的表示范围
    OutOfRange,
    // 数字之后还有多余字符（比 std::stoi 更严格）
    TrailingCharacters,
};

/**
 * @brief 把解析错误枚举转换为可读英文文本。
 * @param error 错误枚举值。
 * @return 静态字符串；未知枚举值返回 "unknown"。
 * @note noexcept 且不分配，可直接拼进日志。
 */
[[nodiscard]] inline constexpr const char *ToString(const IntegerParseError error) noexcept {
    // 逐一枚举所有失败原因。
    switch (error) {
        // 空字符串。
        case IntegerParseError::Empty:              return "empty";
        // 首个字符不是合法数字/符号。
        case IntegerParseError::InvalidCharacter:   return "invalid character";
        // 超出 long long 或目标类型范围。
        case IntegerParseError::OutOfRange:         return "out of range";
        // 数字合法但末尾仍有未消费字符。
        case IntegerParseError::TrailingCharacters: return "trailing characters";
    }
    // 防御未来新增枚举值或非法强转，避免返回空指针。
    return "unknown";
}

/**
 * @brief 把十进制字符串解析为整数，全程不抛异常、不分配内存。
 * @tparam T 目标整数类型，不能是 bool。
 * @param text 输入文本；必须是完整的十进制整数，前后空白不会被自动跳过。
 * @return 成功返回 T；失败返回 IntegerParseError。
 * @note 思路：统一用 long long 作中间类型（只依赖 from_chars 保证存在的重载），
 *       再按目标类型做范围检查，避开 uint16_t/uint32_t 等小整型重载的实现差异。
 * @note 与 std::stoi 不同，这里要求整串都是数字；"12abc" 会返回 TrailingCharacters。
 */
template <typename T>
// 模板参数 T 决定最终范围检查；函数声明为 noexcept，解析失败通过 expected 返回。
[[nodiscard]] std::expected<T, IntegerParseError> ParseInteger(const std::string_view text) noexcept {
    // 编译期拒绝浮点、bool 和非整数类型，防止误用导致截断或非预期实例化。
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>, "T must be an integer type");
    // 空输入没有首字符可供 from_chars 判断，单独返回更明确的 Empty。
    if (text.empty()) {
        // 空串单独归类为 Empty，不进入 from_chars。
        return std::unexpected(IntegerParseError::Empty);
    }
    // 先用所有平台都支持的 long long 接收结果。
    long long value = 0;
    // 输入区间起点；string_view 不保证以 '\0' 结尾，因此必须同时传终点。
    const char *const first = text.data();
    // 输入区间终点（不含）。
    const char *const last = first + text.size();
    // 默认 base 10，不跳前导空白；ptr 指向第一个未消费字符，ec 为错误码。
    const auto [ptr, ec] = std::from_chars(first, last, value);
    // invalid_argument 表示没有解析出任何数字，例如 "abc"。
    if (ec == std::errc::invalid_argument) {
        // from_chars 未解析出有效整数时映射为 InvalidCharacter。
        return std::unexpected(IntegerParseError::InvalidCharacter);
    }
    // result_out_of_range 表示数值超出 long long，而不是目标 T；后面还会做 T 的范围检查。
    if (ec == std::errc::result_out_of_range) {
        // 超出 long long 范围时直接判定 OutOfRange，不再检查目标类型。
        return std::unexpected(IntegerParseError::OutOfRange);
    }
    // ptr != last 说明数字后还有字符，例如 "12abc" 或 "12 "；本解析器要求整串消费完。
    if (ptr != last) {
        // 有未消费字符（包括空白、小数点或字母）时拒绝整个输入。
        return std::unexpected(IntegerParseError::TrailingCharacters);
    }
    // 目标为无符号类型时，还要额外拒绝负数和超过 T 最大值的正数。
    if constexpr (std::is_unsigned_v<T>) {
        // value 来自 long long，先检查 <0；再转 unsigned long long 与 T 的最大值比较。
        if (value < 0 ||
            // 条件续行：换算为无符号 64 位后比较上限。
            static_cast<unsigned long long>(value) > static_cast<unsigned long long>(std::numeric_limits<T>::max())) {
            // 越界值以 unexpected 返回，不发生窄化转换。
            return std::unexpected(IntegerParseError::OutOfRange);
        }
    // 有符号目标走独立的上下界检查。
    } else {
        // 有符号目标：分别与 T 的最小值、最大值比较，防止 long long 内的值在窄化时溢出。
        if (value < static_cast<long long>(std::numeric_limits<T>::min()) ||
            // 条件续行：比较有符号整型上限。
            value > static_cast<long long>(std::numeric_limits<T>::max())) {
            // 任一越界条件成立都返回 OutOfRange。
            return std::unexpected(IntegerParseError::OutOfRange);
        }
    }
    // 范围检查全部通过，安全窄化/转换为目标类型并作为 expected 的成功值返回。
    return static_cast<T>(value);
}

}  // namespace RoboGo::app
