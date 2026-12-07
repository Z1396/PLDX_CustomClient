// commander_panel_controls.hpp：指挥台共享的按钮原语与模式主题。
#pragma once

#include <pch.hpp>
#include "imgui.h"
#include "ui/hud_primitives.hpp"

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::Colors;

inline constexpr ImU32 kLine = RoboGo::ui::WithAlpha(0xFFFFFFFFU, 12);
inline constexpr ImU32 kPurple = IM_COL32(160, 143, 214, 255);

struct ModeTheme {
    const char *name;
    const char *code;
    ImU32 accent;
};

inline constexpr ModeTheme kModeThemes[3] = {
        {"哨兵", "SENTRY", kPurple},
        {"飞镖", "DART", IM_COL32(112, 190, 214, 255)},
        {"空中", "AIR", IM_COL32(146, 202, 160, 255)},
};

inline int g_active_tab = 0;  // 0 哨兵 / 1 飞镖 / 2 空中

enum class ButtonKind { Ghost, Primary, Danger, TabOn, TabOff };

ImU32 Alpha(ImU32 color, int alpha);
ImVec4 Col(ImU32 color);
float SoftBadge(ImDrawList *dl, ImVec2 p, const char *text, ImU32 color, const Colors &c, float s);
bool DeckButton(const char *label, ImVec2 p, ImVec2 size, ButtonKind kind, bool enabled = true,
                const char *tooltip = nullptr, ImU32 accent = 0);
void GridButton(const char *label, ImVec2 origin, float width, float row_h, float gap,
                int columns, int row, int col, int col_span, ButtonKind kind, bool enabled,
                const char *tooltip, const std::function<void()> &on_click);

}  // namespace RoboGo::panel::detail
