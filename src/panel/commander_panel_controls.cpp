// commander_panel_controls.cpp：指挥台共享按钮原语（DeckButton / GridButton / SoftBadge）。
//
// 布局数据流：调用方传入已缩放的左上角、尺寸、行高和间距；GridButton 按列宽、
// 跨列数与行列号计算屏幕矩形，DeckButton 再通过 SetCursorScreenPos 交给 ImGui。
// 交互数据流：ImGui::Button 的返回值只表示本帧点击；GridButton 随后执行 on_click，
// 本文件不直接访问 MqttClient，也不知道具体协议。
// 不变量：禁用按钮不会触发 on_click；tooltip 允许在禁用状态下悬停；
// 压入的 5 个颜色和 2 个样式变量必须在所有提前返回之前成对恢复（本实现无中途 return）。
#include "commander_panel_controls.hpp"

namespace RoboGo::panel::detail {

// HUD 文本绘制辅助。
using RoboGo::ui::hud::AddText;
// HUD 文本尺寸测量，用于徽标宽度。
using RoboGo::ui::hud::TextSize;
// 按指定 alpha 生成颜色。
using RoboGo::ui::WithAlpha;

/**
 * @brief 替换颜色 alpha 通道并保留 RGB。
 * @param color 原打包颜色。
 * @param alpha 新 alpha，左移到 ImU32 的高 8 位。
 * @return 新的打包颜色。
 */
ImU32 Alpha(const ImU32 color, const int alpha) {
    // 低 24 位保留原 RGB，高 8 位写入新透明度后合并。
    return (color & 0x00FFFFFFU) | (static_cast<ImU32>(alpha) << 24U);
}

/**
 * @brief ImU32 转 ImGui 浮点颜色。
 * @param color 输入的 RGBA32 颜色。
 * @return ImGui 样式所需的 ImVec4。
 */
ImVec4 Col(const ImU32 color) {
    // 使用 ImGui 自带转换，避免手动处理通道顺序。
    return ImGui::ColorConvertU32ToFloat4(color);
}

/**
 * @brief 绘制半透明软徽标并返回实际宽度。
 * @param dl 当前窗口绘制列表。
 * @param p 左上角屏幕坐标。
 * @param text 徽标文字。
 * @param color 强调色。
 * @param s DPI 缩放。
 * @return 文本宽度加左右内边距后的总宽度。
 */
float SoftBadge(ImDrawList *dl, const ImVec2 p, const char *text, const ImU32 color,
                // 参数续行：缩放比例。
                const float s) {
    // 以 9px 字号测量文字；TextSize 内部使用当前字体。
    const ImVec2 size = TextSize(text, 9);
    // 左右各 6*s 内边距，因此总宽为文字宽加 12*s。
    const float w = size.x + 12.0f * s;
    // 高度固定 16*s，右下角由计算出的宽度和高度得到。
    const ImVec2 q(p.x + w, p.y + 16.0f * s);
    // 用强调色的低 alpha 画填充底。
    dl->AddRectFilled(p, q, Alpha(color, 22), 4.0f * s);
    // 用稍高 alpha 画 0.5px 描边。
    dl->AddRect(p, q, Alpha(color, 55), 4.0f * s, 0.5f);
    // 文字左缩进 6*s、垂直方向用 2.5*s 微调。
    AddText(dl, ImVec2(p.x + 6.0f * s, p.y + 2.5f * s), Alpha(color, 235), text, 9);
    // 返回宽度，供调用方串联下一个徽标或右对齐。
    return w;
}

/**
 * @brief 按语义配色绘制一个 ImGui 按钮。
 * @param label 按钮文本及 ImGui ID 来源。
 * @param p 左上角屏幕坐标。
 * @param size 按钮宽高。
 * @param kind 按钮语义。
 * @param enabled false 时用 BeginDisabled 禁用交互。
 * @param tooltip 可选悬停说明。
 * @param accent 可选主题强调色，0 表示使用默认色。
 * @return true=本帧发生点击；false=未点击或被禁用。
 */
bool DeckButton(const char *label, const ImVec2 p, const ImVec2 size, const ButtonKind kind,
                // 参数续行：可用状态、提示文本与强调色。
                const bool enabled, const char *tooltip, const ImU32 accent) {
    // ui 别名用于访问统一主题色和 Tint。
    namespace ui = RoboGo::ui;
    // 默认 Ghost：白色 7/255 的弱填充。
    ImU32 fill = WithAlpha(0xFFFFFFFFU, 7);
    // 默认细描边。
    ImU32 border = kLine;
    // 默认次级文字色。
    ImU32 text = ui::kTextSecondary;
    // 默认悬停填充。
    ImU32 hover = WithAlpha(0xFFFFFFFFU, 34);
    // 默认按下填充。
    ImU32 active = WithAlpha(0xFFFFFFFFU, 55);
    // 按按钮语义覆盖五组颜色。
    switch (kind) {
        // 主按钮样式。
        case ButtonKind::Primary: {
            // 主操作优先使用调用方强调色，否则使用全局强调色。
            const ImU32 base = accent ? accent : ui::kAccent;
            // 主操作使用中等透明度填充。
            fill = Alpha(base, 45);
            // 描边比 Ghost 更明显。
            border = Alpha(base, 90);
            // 文字由强调色向亮色混合，保证对比度。
            text = ui::Tint(base, 0.3f, 0.45f);
            // 悬停时提高填充不透明度。
            hover = Alpha(base, 80);
            // 按下时进一步提高不透明度。
            active = Alpha(base, 120);
            // 结束 Primary 的局部作用域。
            break;
        }
        // 危险按钮样式。
        case ButtonKind::Danger:
            // 危险/谨慎操作使用红色底。
            fill = Alpha(ui::kTeamRed, 33);
            // 红色描边。
            border = Alpha(ui::kTeamRed, 78);
            // 浅红文字。
            text = ui::Tint(ui::kTeamRed, 0.3f, 0.5f);
            // 悬停红色反馈。
            hover = Alpha(ui::kTeamRed, 65);
            // 按下红色反馈。
            active = Alpha(ui::kTeamRed, 105);
            // 结束 Danger 分支。
            break;
        // 选中页签样式。
        case ButtonKind::TabOn: {
            // 选中页签优先使用当前模式色，缺省为哨兵紫。
            const ImU32 base = accent ? accent : kPurple;
            // 选中态底色。
            fill = Alpha(base, 40);
            // 选中态描边。
            border = Alpha(base, 72);
            // 选中态文字。
            text = ui::Tint(base, 0.3f, 0.4f);
            // 选中页签的悬停反馈。
            hover = Alpha(base, 78);
            // 选中页签的按下反馈。
            active = Alpha(base, 110);
            // 结束 TabOn 局部作用域。
            break;
        }
        // 未选中页签样式。
        case ButtonKind::TabOff:
            // 未选中页签使用更弱的底色。
            fill = WithAlpha(0xFFFFFFFFU, 4);
            // 未选中页签沿用细线边框。
            border = kLine;
            // 未选中文字使用三级弱化色。
            text = ui::kTextTertiary;
            // 未选中页签悬停时略微提亮。
            hover = WithAlpha(0xFFFFFFFFU, 22);
            // 按下时继续提亮。
            active = WithAlpha(0xFFFFFFFFU, 40);
            // 结束 TabOff 分支。
            break;
        // 其余类型按普通样式兜底。
        default:
            // Ghost 仅在提供强调色时改变描边和悬停色，其余保留默认灰白。
            if (accent) {
                // 用低 alpha 强调色描边。
                border = Alpha(accent, 34);
                // 用更低 alpha 强调色作为悬停底。
                hover = Alpha(accent, 26);
            }
            // 结束 Ghost/default 分支。
            break;
    }
    // 压入按钮默认填充色。
    ImGui::PushStyleColor(ImGuiCol_Button, Col(fill));
    // 压入按钮悬停色。
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Col(hover));
    // 压入按钮按下色。
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Col(active));
    // 压入按钮文字色。
    ImGui::PushStyleColor(ImGuiCol_Text, Col(text));
    // 圆角随 DPI 缩放。
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f * ImGui::GetScale());
    // 按钮边框固定 0.5 逻辑像素。
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.5f);
    // 第五个颜色单独压入 Border，与末尾 PopStyleColor(5) 对应。
    ImGui::PushStyleColor(ImGuiCol_Border, Col(border));
    // 将 ImGui 光标移到调用方指定的绝对屏幕位置。
    ImGui::SetCursorScreenPos(p);
    // enabled=false 时开始禁用交互；内部仍保留 item 供悬停检测。
    ImGui::BeginDisabled(!enabled);
    // 提交按钮并保存本帧点击结果，不能在 EndDisabled 后直接依赖禁用状态。
    const bool clicked = ImGui::Button(label, size);
    // 结束禁用作用域，恢复其他控件的交互状态。
    ImGui::EndDisabled();
    // 仅在提供 tooltip 且本项被悬停时显示；AllowWhenDisabled 让禁用按钮也能解释原因。
    if (tooltip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled |
                                                   // 条件续行：考虑悬停提示标志。
                                                   ImGuiHoveredFlags_ForTooltip)) {
        // 使用 "%s" 防止 tooltip 文本中的百分号被当成格式占位符。
        ImGui::SetTooltip("%s", tooltip);
    }
    // 恢复 Button/ButtonHovered/ButtonActive/Text/Border 五个颜色。
    ImGui::PopStyleColor(5);
    // 恢复 FrameRounding 和 FrameBorderSize 两个样式变量。
    ImGui::PopStyleVar(2);
    // 把点击事件交给调用方。
    return clicked;
}

/**
 * @brief 在指定网格的行列位置放置可跨列按钮。
 * @param label 按钮文本。
 * @param origin 网格左上角。
 * @param width 网格总宽。
 * @param row_h 行高。
 * @param gap 行/列间距。
 * @param columns 总列数。
 * @param row 行索引，从 0 开始。
 * @param col 起始列索引，从 0 开始。
 * @param col_span 跨越列数，1 表示普通单格。
 * @param kind 按钮配色语义。
 * @param enabled 是否可点击。
 * @param tooltip 可选提示。
 * @param on_click 点击回调。
 */
void GridButton(const char *label, const ImVec2 origin, const float width, const float row_h,
                // 参数续行：间距、列行号与跨列。
                const float gap, const int columns, const int row, const int col,
                // 参数续行：按钮类型、可用状态与提示。
                const int col_span, const ButtonKind kind, const bool enabled,
                // 参数续行：提示文本与点击回调。
                const char *tooltip, const std::function<void()> &on_click) {
    // 总宽先减去 columns-1 个间距，再均分为单元格宽度。
    const float cell_w =
            // 参数续行：按列数计算单列宽度。
            (width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
    // 跨 col_span 列时，还要包含这些列之间的 col_span-1 个间距。
    const float w = cell_w * static_cast<float>(col_span) +
                    // 参数续行：跨列宽度补偿。
                    gap * static_cast<float>(col_span - 1);
    // 列号推进 X，行号推进 Y；行列索引不做边界检查，由调用方保证布局合法。
    const ImVec2 p(origin.x + (cell_w + gap) * static_cast<float>(col),
                   // 参数续行：按钮纵向位置。
                   origin.y + (row_h + gap) * static_cast<float>(row));
    // 使用当前页签主题强调色绘制按钮，并仅在本帧点击时进入条件体。
    if (DeckButton(label, p, ImVec2(w, row_h), kind, enabled, tooltip,
                   // 参数续行：当前页签主题强调色。
                   kModeThemes[g_active_tab].accent)) {
        // 执行调用方绑定的发送或本地状态更新；禁用按钮不会走到这里。
        on_click();
    }
}

}  // namespace RoboGo::panel::detail
