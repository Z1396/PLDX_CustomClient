// UI 数值与文本工具：比例、时间格式、居中文本。
// 这几件事以前在 commander / header / robot_status 各写一遍，边界处理（除零、夹紧、负数）
// 稍有出入就会让同一份数据在两个界面显示得不一样，因此统一收在这里。
//
// 线程模型：全部为 header-only 内联函数；纯计算函数可在任意线程调用，
//           AddTextCentered 会写入 ImDrawList，只能在 ImGui 帧构建阶段由主线程调用。
#pragma once

// 预编译头：提供 uint32_t、int32_t、std::snprintf、std::string 等基础声明。
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImGui 基础类型：ImVec2、ImU32 与文字尺寸计算。
#include "imgui.h"
// ImGui 内部 API：当前文件使用 ImGui::CalcTextSize 的区间文本重载。
#include "imgui_internal.h"
// [/pch-split]

namespace RoboGo::ui {

/**
 * @brief 计算 value / max_value 并夹到 [0,1]，用于血条、热量条等比例填充。
 * @param value 当前值。
 * @param max_value 上限值；为 0 时直接返回 0，避免除零。
 * @return 0.0f~1.0f 的比例；value 超过上限时返回 1.0f。
 */
inline float RatioOf(uint32_t value, uint32_t max_value) {
    // 上限为 0 通常表示数据尚未到达或配置无效，按空进度处理而不是产生 NaN/Inf。
    if (max_value == 0) {
        // 返回零比例，保证进度条为空。
        return 0.0f;
    }
    // 先转 float 再相除，避免整数除法把小数部分直接截成 0。
    const float ratio = static_cast<float>(value) / static_cast<float>(max_value);
    // 只 clamp 上限；value 是无符号数，比例天然不会小于 0。
    return ratio > 1.0f ? 1.0f : ratio;
}

/**
 * @brief 把秒数格式化为 "mm:ss" 并写入调用方缓冲区。
 * @param buffer 输出字符数组，大小由调用方保证至少能容纳 "mm:ss" 和结尾 '\0'；
 *               当前调用方统一传 char[16]。
 * @param seconds 倒计时秒数；负数按 0 处理。
 * @note 零分配，可在逐帧 UI 路径使用。超过 99 分钟时分钟位按 %02d 自然扩展，
 *       不截断也不改成小时，与原有界面保持一致。
 */
inline void FormatClockTo(char (&buffer)[16], int32_t seconds) {
    // 负数（例如时间戳尚未同步）统一显示为 00:00。
    const int32_t safe = seconds < 0 ? 0 : seconds;
    // 分钟 = 总秒数 / 60；秒 = 除 60 的余数；%02d 保证至少两位、不足补 0。
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", safe / 60, safe % 60);
}

/**
 * @brief 把秒数格式化为 std::string，适合拼接或长期保存。
 * @param seconds 倒计时秒数；负数按 0 处理。
 * @return "mm:ss" 形式的新字符串。
 * @note 有字符串分配；逐帧高频绘制应优先使用零分配的 FormatClockTo。
 */
inline std::string FormatClock(int32_t seconds) {
    // 栈上临时缓冲区，16 字节足够容纳常规 mm:ss。
    char buffer[16];
    // 复用同一套边界与格式逻辑，避免两个入口显示不一致。
    FormatClockTo(buffer, seconds);
    // 用缓冲区内容构造并返回字符串。
    return std::string(buffer);
}

/**
 * @brief 在给定矩形的正中央绘制一段文本。
 * @param draw_list 目标窗口/背景的绘制列表。
 * @param text_begin 文本起始指针。
 * @param text_end 文本结束指针（不含该位置），支持 std::string 的 data()+size()。
 * @param left 矩形左边界。
 * @param top 矩形上边界。
 * @param right 矩形右边界。
 * @param bottom 矩形下边界。
 * @param col ImGui 打包 RGBA 颜色。
 * @note 文字尺寸与绘制使用同一个当前字体，调用方需保证字体状态符合预期。
 */
inline void AddTextCentered(ImDrawList *draw_list, const char *text_begin, const char *text_end,
                            // 参数续行：矩形边界与颜色。
                            float left, float top, float right, float bottom, ImU32 col) {
    // 按 [text_begin, text_end) 区间计算实际像素尺寸，避免依赖 strlen。
    const ImVec2 text_size = ImGui::CalcTextSize(text_begin, text_end);
    // 水平、垂直都按“矩形中心 - 文字尺寸一半”定位左上角，然后用指定颜色绘制。
    draw_list->AddText(
            // 参数续行：居中文本位置。
            ImVec2(left + (right - left) / 2 - text_size.x / 2, top + (bottom - top) / 2 - text_size.y / 2),
            // 参数续行：颜色与文本范围。
            col, text_begin, text_end);
}

}  // namespace RoboGo::ui
