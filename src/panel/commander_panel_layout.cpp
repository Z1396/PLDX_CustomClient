// commander_panel_layout.cpp：指挥台布局计算、共享绘制原语与建筑数据投影。
#include "commander_panel_layout.hpp"

#include "ui/format_utils.hpp"  // RatioOf
#include "ui/theme.hpp"         // kTextSecondary

#include <algorithm>
#include <cstdio>

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::AddText;
using RoboGo::ui::hud::AddTextRightAligned;
using RoboGo::ui::RatioOf;
using RoboGo::ui::WithAlpha;

Layout ComputeLayout(const ImVec2 &viewport_pos, const ImVec2 &viewport_size, const float s) {
    const float pad = kPad * s;
    const float side_w = std::clamp(viewport_size.x * kSideRatio, kSideMinW * s, kSideMaxW * s);
    const float left_w = side_w;
    const float right_w = side_w;
    const float gap = kColGap * s;
    const float mid_w = std::max(viewport_size.x - 2.0f * pad - 2.0f * gap - left_w - right_w,
                                 240.0f * s);
    const float col_y = kColTop * s;
    return Layout{
            viewport_pos, viewport_size, pad,
            kTopY * s, kTopH * s,
            col_y, std::max(viewport_size.y - col_y - kColBottom * s, 320.0f * s),
            pad, left_w,
            pad + left_w + gap, mid_w,
            pad + left_w + gap + mid_w + gap, right_w,
    };
}

ImVec2 At(const Layout &layout, const float x, const float y) {
    return ImVec2(layout.origin.x + x, layout.origin.y + y);
}

void Card(ImDrawList *dl, const ImVec2 p, const ImVec2 q, const Colors &c,
          const float radius, const ImU32 fill) {
    dl->AddRectFilled(p, q, fill, radius);
    dl->AddRect(p, q, c.border, radius, 0.5f);
}

void SectionLabel(ImDrawList *dl, const ImVec2 p, const float width, const Colors &c,
                  const char *title, const char *right) {
    AddText(dl, p, c.text2, title, 11.5f);
    if (right != nullptr && right[0] != '\0') {
        AddTextRightAligned(dl, p.x + width, p.y + 1.0f, c.dim, right, 10.5f);
    }
}

ImU32 UnitAccent(const UnitVisual &unit, const Colors &c, const ImU32 team_color) {
    if (unit.known && unit.hp == 0) return WithAlpha(c.dim, 170);
    if (unit.known && RatioOf(unit.hp, unit.max_hp) < 0.4f) return c.amber;
    return team_color;
}

void UnitBlock(ImDrawList *dl, const ImVec2 p, const float width, const UnitVisual &unit,
               const Colors &c, const ImU32 team_color, const float s) {
    const ImVec2 q(p.x + width, p.y + kUnitH * s);
    const bool dead = unit.known && unit.hp == 0;
    const bool low = unit.known && !dead && RatioOf(unit.hp, unit.max_hp) < 0.4f;
    const ImU32 accent = UnitAccent(unit, c, team_color);

    Card(dl, p, q, c, 9.0f * s, unit.mine ? kMineBg : WithAlpha(0xFFFFFFFFu, 7));
    if (unit.mine) {
        dl->AddRectFilled(ImVec2(p.x + 10.0f * s, p.y - 1.0f),
                          ImVec2(q.x - 10.0f * s, p.y + 1.0f), team_color, 2.0f * s);
    }
    AddText(dl, ImVec2(p.x + 10.0f * s, p.y + 7.0f * s),
            dead ? c.dim : c.text2, unit.label, 10.5f);

    char hp_text[24];
    if (!unit.known) {
        std::snprintf(hp_text, sizeof(hp_text), "—");
    } else if (dead) {
        std::snprintf(hp_text, sizeof(hp_text), "阵亡");
    } else {
        std::snprintf(hp_text, sizeof(hp_text), "%u", unit.hp);
    }
    AddTextRightAligned(dl, q.x - 10.0f * s, p.y + 6.0f * s,
                        dead ? c.dim : (low ? c.amber : c.text), hp_text, 17);

    const ImVec2 bar_min(p.x + 10.0f * s, q.y - 9.0f * s);
    const ImVec2 bar_max(q.x - 10.0f * s, q.y - 6.0f * s);
    dl->AddRectFilled(bar_min, bar_max, kSlot, 2.0f * s);
    if (unit.known && unit.hp > 0) {
        const float fill = (bar_max.x - bar_min.x) * RatioOf(unit.hp, unit.max_hp);
        dl->AddRectFilled(bar_min, ImVec2(bar_min.x + fill, bar_max.y), accent, 2.0f * s);
    }
}

void BuildingRow(ImDrawList *dl, const ImVec2 p, const float width, const BuildingLine &line,
                 const Colors &c, const ImU32 team_color, const bool mirror, const float s) {
    const float cy = p.y + kBuildH * s * 0.5f;
    const float lb_w = 30.0f * s;
    const float val_w = 48.0f * s;
    const float bar_x0 = p.x + (mirror ? val_w + 9.0f * s : lb_w + 9.0f * s);
    const float bar_x1 = p.x + width - (mirror ? lb_w + 9.0f * s : val_w + 9.0f * s);

    char value[24];
    std::snprintf(value, sizeof(value), "%u", line.hp);
    if (mirror) {
        AddText(dl, ImVec2(p.x, cy - 7.0f * s), c.text2, value, 12);
        AddTextRightAligned(dl, p.x + width, cy - 6.0f * s, c.dim, line.label, 10.5f);
    } else {
        AddText(dl, ImVec2(p.x, cy - 6.0f * s), c.dim, line.label, 10.5f);
        AddTextRightAligned(dl, p.x + width, cy - 7.0f * s, c.text2, value, 12);
    }

    dl->AddRectFilled(ImVec2(bar_x0, cy - 1.5f * s), ImVec2(bar_x1, cy + 1.5f * s), kSlot, 2.0f * s);
    if (line.hp > 0) {
        const float fill = (bar_x1 - bar_x0) * RatioOf(line.hp, line.max_hp);
        if (mirror) {
            dl->AddRectFilled(ImVec2(bar_x1 - fill, cy - 1.5f * s), ImVec2(bar_x1, cy + 1.5f * s),
                              team_color, 2.0f * s);
        } else {
            dl->AddRectFilled(ImVec2(bar_x0, cy - 1.5f * s), ImVec2(bar_x0 + fill, cy + 1.5f * s),
                              team_color, 2.0f * s);
        }
    }
}

void KvRow(ImDrawList *dl, const ImVec2 p, const float width, const Colors &c,
           const char *label, const char *value, const float s, const ImU32 value_color) {
    AddText(dl, ImVec2(p.x, p.y + 4.0f * s), c.dim, label, 11);
    AddTextRightAligned(dl, p.x + width, p.y + 3.0f * s,
                        value_color == 0 ? c.text2 : value_color, value, 11.5f);
}

BuildingInfo MakeOutpostInfo(const char *label, const uint32_t hp, const uint32_t status,
                             const ImU32 ours, const ImU32 theirs) {
    BuildingInfo info{label, hp, 1000, "未知", RoboGo::ui::kTextSecondary, ""};
    switch (status) {
        case 1: info.control = "我方完全"; info.control_color = ours; break;
        case 2: info.control = "我方临时"; info.control_color = ours; break;
        case 3: info.control = "敌方临时"; info.control_color = theirs; break;
        case 4: info.control = "敌方完全"; info.control_color = theirs; break;
        default: break;
    }
    return info;
}

BuildingInfo MakeBaseInfo(const char *label, const uint32_t hp, const uint32_t shield,
                          const bool own_base, const uint32_t base_status,
                          const ImU32 ours, const ImU32 theirs) {
    BuildingInfo info{label, hp, 10000, "未知", RoboGo::ui::kTextSecondary, ""};
    if (own_base) {
        if (shield == 1) { info.control = "我方完全"; info.control_color = ours; }
        else if (shield == 2) { info.control = "敌方临时"; info.control_color = theirs; }
    } else {
        if (shield == 1) { info.control = "敌方完全"; info.control_color = theirs; }
        else if (shield == 2) { info.control = "我方临时"; info.control_color = ours; }
    }
    switch (base_status) {
        case 0: info.extra = "100% 防御增益"; break;
        case 1: info.extra = "护甲未展开"; break;
        case 2: info.extra = "护甲展开"; break;
        default: info.extra = ""; break;
    }
    return info;
}

std::array<BuildingInfo, 2> OurBuildings(const State &state, const bool we_red,
                                         const ImU32 ours, const ImU32 theirs) {
    const GlobalUnitStatus *unit = state.global_unit_status.has_value() ? &*state.global_unit_status : nullptr;
    if (unit == nullptr) {
        return {BuildingInfo{"基地", 0, 10000, "未知", RoboGo::ui::kTextSecondary, ""},
                BuildingInfo{"前哨", 0, 1000, "未知", RoboGo::ui::kTextSecondary, ""}};
    }
    BuildingInfo base = MakeBaseInfo("基地", unit->base_health(), unit->base_shield(), true,
                                     unit->base_status(), ours, theirs);
    BuildingInfo outpost = we_red
            ? MakeOutpostInfo("前哨", unit->outpost_r_health(), unit->outpost_r_status(), ours, theirs)
            : MakeOutpostInfo("前哨", unit->outpost_b_health(), unit->outpost_b_status(), ours, theirs);
    return {base, outpost};
}

std::array<BuildingInfo, 2> EnemyBuildings(const State &state, const bool we_red,
                                           const ImU32 ours, const ImU32 theirs) {
    const GlobalUnitStatus *unit = state.global_unit_status.has_value() ? &*state.global_unit_status : nullptr;
    if (unit == nullptr) {
        return {BuildingInfo{"基地", 0, 10000, "未知", RoboGo::ui::kTextSecondary, ""},
                BuildingInfo{"前哨", 0, 1000, "未知", RoboGo::ui::kTextSecondary, ""}};
    }
    BuildingInfo base = MakeBaseInfo("基地", unit->enemy_base_health(), unit->enemy_base_shield(), false,
                                     unit->enemy_base_status(), ours, theirs);
    BuildingInfo outpost = we_red
            ? MakeOutpostInfo("前哨", unit->outpost_b_health(), unit->outpost_b_status(), ours, theirs)
            : MakeOutpostInfo("前哨", unit->outpost_r_health(), unit->outpost_r_status(), ours, theirs);
    return {base, outpost};
}

}  // namespace RoboGo::panel::detail
