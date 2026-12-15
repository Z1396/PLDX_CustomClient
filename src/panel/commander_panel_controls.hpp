// commander_panel_controls.hpp：指挥台共享的按钮原语与模式主题。
//
// 提供三种工具：SoftBadge（软徽标）、DeckButton（单按钮）、GridButton（网格按钮），
// 以及三套模式主题与当前页签状态；实现见 commander_panel_controls.cpp。
#pragma once

#include <pch.hpp>
#include "imgui.h"
#include "ui/hud_primitives.hpp"

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::Colors;

// 控件默认描边色：白色、alpha 12/255，所有"细线"共用。
inline constexpr ImU32 kLine = RoboGo::ui::WithAlpha(0xFFFFFFFFU, 12);
// 哨兵页主色（紫）：同时作为 TabOn / Primary 的默认强调色。
inline constexpr ImU32 kPurple = IM_COL32(160, 143, 214, 255);

// 页签主题：name 为中文页签名，code 为英文短码（用于角标），accent 为该页强调色。
struct ModeTheme {
    const char *name;
    const char *code;
    ImU32 accent;
};

// 三套模式主题，下标与 g_active_tab 一一对应：0 哨兵 / 1 飞镖 / 2 空中。
inline constexpr ModeTheme kModeThemes[3] = {
        {"哨兵", "SENTRY", kPurple},
        {"飞镖", "DART", IM_COL32(112, 190, 214, 255)},
        {"空中", "AIR", IM_COL32(146, 202, 160, 255)},
};

// 0 哨兵 / 1 飞镖 / 2 空中
// 跨子模块共享的当前页签，取值 0~2 并直接索引 kModeThemes；只在页签切换处写入。
inline int g_active_tab = 0;

// 按钮语义：Ghost=默认弱化、Primary=主操作、Danger=破坏性操作、
// TabOn/TabOff=页签选中/未选中（只影响配色，不影响布局）。
enum class ButtonKind { Ghost, Primary, Danger, TabOn, TabOff };

// 覆盖颜色 alpha 通道（0~255），保留 RGB。
ImU32 Alpha(ImU32 color, int alpha);
// ImU32 → ImVec4，供 PushStyleColor 使用。
ImVec4 Col(ImU32 color);
// 软徽标；返回徽标实际宽度（像素），便于横向串联。
float SoftBadge(ImDrawList *dl, ImVec2 p, const char *text, ImU32 color, float s);
// 通用按钮；返回本帧是否被点击。enabled=false 时禁用但保留 tooltip。
bool DeckButton(const char *label, ImVec2 p, ImVec2 size, ButtonKind kind, bool enabled = true,
                const char *tooltip = nullptr, ImU32 accent = 0);
// 网格按钮：按行列坐标换算出位置后调用 DeckButton，点击时执行 on_click。
void GridButton(const char *label, ImVec2 origin, float width, float row_h, float gap,
                int columns, int row, int col, int col_span, ButtonKind kind, bool enabled,
                const char *tooltip, const std::function<void()> &on_click);

}  // namespace RoboGo::panel::detail
