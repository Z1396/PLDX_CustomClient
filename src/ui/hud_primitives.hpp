// hud_primitives.hpp：主 HUD 自绘的共享度量/文字/配色工具（header-only）。
//
// 集中提供统一色板 Colors、按字号量文字的 TextSize，以及左对齐 / 右对齐 /
// 区间居中三种文字绘制原语。顶部条、队伍条、本车卡、控制度带、指挥台都用它。
// 为什么集中：这些「量文字 → 画文字 → 取色」的样板以前在各面板各写一份，
// 字号一旦不一致就会出现「量出来的宽度和画出来的宽度对不上」的错位；
// 收在这里后所有面板共享同一套契约。
// 关键契约（改动前务必理解）：
// · font_size 是 PushFont 的「未缩放基准值」，DPI 缩放由 ImGui 统一施加；
// 度量（TextSize）与绘制（AddText）必须用同一个 font_size，否则对齐会漂；
// · 每个原语内部都成对 PushFont / PopFont，调用方的字体状态不受影响；
// · Colors 全部来自 ui/theme.hpp 的全局视觉令牌，只补 HUD 专用的半透明表面/底槽。
// 依赖：ImGui（imgui_internal.h 提供 GetScale）、ui/theme.hpp。
// 注意：本头文件被大量面板 include，任何函数签名变更都会触发大范围重编；
// 新增能力优先加新函数，不要改已有原语的参数顺序。
// 定稿里的顶部条、队伍条、本车卡、控制度带都用 ImDrawList 直接画，
// 这些「量文字 → 画文字 → 取色」的样板以前会在各面板各写一份，统一收在这里。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
// [/pch-split]
#include "ui/theme.hpp"
namespace RoboGo::ui::hud {

// 统一色板：与全局主题同源，只补几块 HUD 专用的半透明表面/底槽。
// 字段按用途分组：surface/border（卡片）、text/text2/dim（三级字阶）、
// red/blue/amber/gold/green（语义色）、slot/chip（底槽与小片背景）。
struct Colors {
    // 卡片表面与低对比描边。
    ImU32 surface;
    // 卡片描边色。
    ImU32 border;
    // 三级字阶：主要文字、次要文字、弱化/禁用文字。
    ImU32 text;
    // 次级文字色。
    ImU32 text2;
    // 弱化/禁用文字色。
    ImU32 dim;
    // 队伍与状态语义色：红方、蓝方、警告、金币/高亮、主操作/在线。
    ImU32 red;
    // 蓝方/信息色。
    ImU32 blue;
    // 警告/标记色。
    ImU32 amber;
    // 金币/高亮专用色。
    ImU32 gold;
    // 成功/在线色。
    ImU32 green;
    // 进度底槽与小块背景。
    ImU32 slot;
    // 小片背景色。
    ImU32 chip;
};

/**
 * @brief 构造一份 HUD 色板。
 * @note 思路：全部从 ui/theme.hpp 常量派生，surface/slot/chip 用 WithAlpha 叠透明度，gold 是 HUD 专用的固定值。返回聚合初始化的值类型，
 *        无动态分配。
 */
inline Colors MakeColors() {
    // 按 Colors 字段声明顺序聚合初始化，不能调换顺序，否则颜色会错位。
    return Colors{
            // 卡片表面：kSurface1 再乘 alpha 215，使背景视频隐约透出。
            RoboGo::ui::WithAlpha(RoboGo::ui::kSurface1, 215),
            // 卡片描边：直接使用全局低对比边框色。
            RoboGo::ui::kBorder,
            // 主文字 / 次文字 / 弱化文字。
            RoboGo::ui::kTextPrimary,
            // 配色续行：次级文字色。
            RoboGo::ui::kTextSecondary,
            // 配色续行：弱化文字色。
            RoboGo::ui::kTextTertiary,
            // 红方、蓝方、警告、金币色、主操作色。
            RoboGo::ui::kTeamRed,
            // 配色续行：蓝方信息色。
            RoboGo::ui::kTeamBlue,
            // 配色续行：警告色。
            RoboGo::ui::kWarning,
            // HUD 金币/高亮专用金黄色（不随队伍主题变化）。
            IM_COL32(230, 180, 85, 255),
            // 配色续行：强调色。
            RoboGo::ui::kAccent,
            // 进度条底槽：白色 alpha 18/255。
            RoboGo::ui::WithAlpha(0xFFFFFFFFu, 18),
            // 小芯片背景：白色 alpha 9/255，比底槽更弱。
            RoboGo::ui::WithAlpha(0xFFFFFFFFu, 9),
    };
}

// 字号走 PushFont 的「未缩放基准值」，DPI 缩放由 ImGui 施加；度量与绘制必须用同一字号。
// 思路：临时 PushFont(font_size) 后 CalcTextSize，再 PopFont；
//       必须与 AddText 使用同一 font_size，否则右对齐/居中会算错位置。
// 返回值：含 DPI 缩放后的 ImVec2 尺寸。
inline ImVec2 TextSize(const char *text, float font_size) {
    // 临时切换到调用方指定的基准字号；第一个参数传当前字体，只改大小。
    ImGui::PushFont(ImGui::GetFont(), font_size);
    // 在相同字号下计算文本尺寸，得到的是已包含 DPI 缩放的像素宽高。
    const ImVec2 size = ImGui::CalcTextSize(text);
    // 恢复之前的字体状态，避免影响后续控件或其他面板。
    ImGui::PopFont();
    // 返回测量结果，供右对齐和居中计算左上角。
    return size;
}

/**
 * @brief 在绝对坐标处按指定字号画一段文字。
 * @param pos 屏幕绝对左上角；color —— ImU32 打包色；font_size —— 未缩放基准字号。
 * @note 注意：内部 PushFont/PopFont 成对，调用方字体状态不受影响。
 */
inline void AddText(ImDrawList *draw_list, const ImVec2 &pos, ImU32 color,
                    // 参数续行：文本与字号。
                    const char *text, float font_size) {
    // 与 TextSize 使用完全相同的 font_size，保证“量出来的宽度”对应“实际画出的宽度”。
    ImGui::PushFont(ImGui::GetFont(), font_size);
    // 在绝对坐标 pos 处绘制文本；颜色为 ImU32 打包格式。
    draw_list->AddText(pos, color, text);
    // 绘制命令已记录，恢复字体状态。
    ImGui::PopFont();
}

/**
 * @brief 右对齐画文字（right 为右边界 x）。
 * @note 思路：先用 TextSize 量宽，再把左上角设为 (right - width, y)，复用 AddText。
 */
inline void AddTextRightAligned(ImDrawList *draw_list, float right, float y, ImU32 color,
                                // 参数续行：文本与字号。
                                const char *text, float font_size) {
    // 先量出文本在目标字号下的宽度。
    const ImVec2 size = TextSize(text, font_size);
    // 右边界固定为 right，因此左上角 x = right - width；y 由调用方指定。
    AddText(draw_list, ImVec2(right - size.x, y), color, text, font_size);
}

/**
 * @brief 在 [left, right] 区间内水平居中画文字。
 * @note 思路：x = left + (right-left-size.x)*0.5；竖直方向仍由调用方给的 y 决定。
 */
inline void AddTextCenteredIn(ImDrawList *draw_list, float left, float right, float y, ImU32 color,
                              // 参数续行：文本与字号。
                              const char *text, float font_size) {
    // 量取文本宽度，用于计算水平居中位置。
    const ImVec2 size = TextSize(text, font_size);
    // 可用宽度为 right-left，减去文本宽度后平分到左右两侧；竖直方向不居中，仍使用 y。
    AddText(draw_list, ImVec2(left + (right - left - size.x) * 0.5f, y), color, text, font_size);
}

}  // namespace RoboGo::ui::hud
