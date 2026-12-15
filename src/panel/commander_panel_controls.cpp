// commander_panel_controls.cpp：指挥台共享的按钮原语（DeckButton / GridButton / SoftBadge）。
//
// 全部基于 ImGui 立即模式按钮 + 自定义配色；像素尺寸由调用方按 DPI 缩放后传入。
// DeckButton 以屏幕绝对坐标放置控件，GridButton 在其上做「行列 → 坐标」换算；
// 本文件不直接下发指令，点击后的副作用由调用方回调决定。
#include "commander_panel_controls.hpp"

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::AddText;
using RoboGo::ui::hud::TextSize;
using RoboGo::ui::WithAlpha;

// 替换颜色 alpha 通道（保留 RGB），调用方用它把主题色压成半透明底/边。
ImU32 Alpha(const ImU32 color, const int alpha) {
    return (color & 0x00FFFFFFU) | (static_cast<ImU32>(alpha) << 24U);
}

// ImU32 → ImVec4，供 ImGui::PushStyleColor 使用。
ImVec4 Col(const ImU32 color) {
    return ImGui::ColorConvertU32ToFloat4(color);
}

/**
 * @brief 软徽标：半透明底 + 同色描边 + 9 号小字。
 * @param color 徽标主色，底/边/文字按不同 alpha 派生。
 * @param s DPI 缩放（高度固定 16*s，水平内边距 6*s）。
 * @return 徽标实际宽度（像素），调用方据此横向串联多个徽标。
 */
float SoftBadge(ImDrawList *dl, const ImVec2 p, const char *text, const ImU32 color,
                const float s) {
    const ImVec2 size = TextSize(text, 9);
    const float w = size.x + 12.0f * s;
    const ImVec2 q(p.x + w, p.y + 16.0f * s);
    dl->AddRectFilled(p, q, Alpha(color, 22), 4.0f * s);
    dl->AddRect(p, q, Alpha(color, 55), 4.0f * s, 0.5f);
    AddText(dl, ImVec2(p.x + 6.0f * s, p.y + 2.5f * s), Alpha(color, 235), text, 9);
    return w;
}

/**
 * @brief 指挥台通用按钮：按 ButtonKind 取配色，支持禁用与悬停 tooltip。
 * @param p 按钮左上角屏幕坐标（内部 SetCursorScreenPos，绝对定位）。
 * @param kind Ghost/Primary/Danger/TabOn/TabOff，决定底/边/文字/悬停/按下五组颜色。
 * @param enabled false 时走 BeginDisabled，但仍允许悬停看 tooltip（AllowWhenDisabled）。
 * @param accent 非 0 时覆盖 Primary/TabOn 的基色；Ghost 用它取描边与悬停色。
 * @return true 表示本帧被点击（禁用时恒为 false）。
 * @note 内部压入 5 个颜色 + 2 个样式变量，函数末尾成对 Pop，调用后样式栈恢复原状。
 */
bool DeckButton(const char *label, const ImVec2 p, const ImVec2 size, const ButtonKind kind,
                const bool enabled, const char *tooltip, const ImU32 accent) {
    namespace ui = RoboGo::ui;
    ImU32 fill = WithAlpha(0xFFFFFFFFU, 7);
    ImU32 border = kLine;
    ImU32 text = ui::kTextSecondary;
    ImU32 hover = WithAlpha(0xFFFFFFFFU, 34);
    ImU32 active = WithAlpha(0xFFFFFFFFU, 55);
    switch (kind) {
        case ButtonKind::Primary: {
            const ImU32 base = accent ? accent : ui::kAccent;
            fill = Alpha(base, 45);
            border = Alpha(base, 90);
            text = ui::Tint(base, 0.3f, 0.45f);
            hover = Alpha(base, 80);
            active = Alpha(base, 120);
            break;
        }
        case ButtonKind::Danger:
            fill = Alpha(ui::kTeamRed, 33);
            border = Alpha(ui::kTeamRed, 78);
            text = ui::Tint(ui::kTeamRed, 0.3f, 0.5f);
            hover = Alpha(ui::kTeamRed, 65);
            active = Alpha(ui::kTeamRed, 105);
            break;
        case ButtonKind::TabOn: {
            const ImU32 base = accent ? accent : kPurple;
            fill = Alpha(base, 40);
            border = Alpha(base, 72);
            text = ui::Tint(base, 0.3f, 0.4f);
            hover = Alpha(base, 78);
            active = Alpha(base, 110);
            break;
        }
        case ButtonKind::TabOff:
            fill = WithAlpha(0xFFFFFFFFU, 4);
            border = kLine;
            text = ui::kTextTertiary;
            hover = WithAlpha(0xFFFFFFFFU, 22);
            active = WithAlpha(0xFFFFFFFFU, 40);
            break;
        default:
            if (accent) {
                border = Alpha(accent, 34);
                hover = Alpha(accent, 26);
            }
            break;
    }
    ImGui::PushStyleColor(ImGuiCol_Button, Col(fill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Col(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Col(active));
    ImGui::PushStyleColor(ImGuiCol_Text, Col(text));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f * ImGui::GetScale());
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Border, Col(border));
    ImGui::SetCursorScreenPos(p);
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::Button(label, size);
    ImGui::EndDisabled();
    if (tooltip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled |
                                                   ImGuiHoveredFlags_ForTooltip)) {
        ImGui::SetTooltip("%s", tooltip);
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    return clicked;
}

/**
 * @brief 在行列网格上放置一个可跨列的 DeckButton。
 * @param origin 网格左上角屏幕坐标；columns 为列数，gap 为格间距（像素）。
 * @param col_span 跨列数（>=1），宽度按 span 合并计算。
 * @param on_click 点击回调，只在按钮被点击时执行。
 * @note 强调色取当前页签主题 kModeThemes[g_active_tab].accent。
 */
void GridButton(const char *label, const ImVec2 origin, const float width, const float row_h,
                const float gap, const int columns, const int row, const int col,
                const int col_span, const ButtonKind kind, const bool enabled,
                const char *tooltip, const std::function<void()> &on_click) {
    const float cell_w =
            (width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
    const float w = cell_w * static_cast<float>(col_span) +
                    gap * static_cast<float>(col_span - 1);
    const ImVec2 p(origin.x + (cell_w + gap) * static_cast<float>(col),
                   origin.y + (row_h + gap) * static_cast<float>(row));
    if (DeckButton(label, p, ImVec2(w, row_h), kind, enabled, tooltip,
                   kModeThemes[g_active_tab].accent)) {
        on_click();
    }
}

}  // namespace RoboGo::panel::detail
