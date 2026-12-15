// commander_panel_right.cpp：指挥台右栏（敌方阵容 / 建筑 / 指令区）。
//
// 链路状态（MQTT/图传/雷达）已并入顶栏的紧凑状态指示，右栏只保留操作相关内容。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"
#include "commander_panel_layout.hpp"

#include "imgui.h"
// WeAreRed
#include "app/team_util.hpp"
#include "ui/hud_primitives.hpp"
// Tint
#include "ui/theme.hpp"

#include <cstdio>

namespace RoboGo::panel::detail {

using RoboGo::app::team_util::WeAreRed;
using RoboGo::ui::hud::AddText;
using RoboGo::ui::hud::AddTextRightAligned;
using RoboGo::ui::hud::TextSize;
using RoboGo::ui::WithAlpha;

namespace {

/**
 * @brief 画「哨兵 / 飞镖 / 空中」的模式切换分段控件，返回本帧选中的模式索引。
 * @note 思路：与下方分离式指令按钮刻意做成不同形态 —— 一整条连通胶囊、选中段填当前模式主题色并带底部指示线、每段前有专属几何标记（菱形 / 三角 / 圆点）。
 */
int DrawModeTabs(ImDrawList *dl, ImVec2 p, float width, float h,
                 const Colors &c, int active, float s) {
    const float w = width / 3.0f;
    const ImVec2 q(p.x + width, p.y + h);
    dl->AddRectFilled(p, q, WithAlpha(0xFFFFFFFFu, 4), 8.0f * s);
    dl->AddRect(p, q, kLine, 8.0f * s, 0.5f);
    int result = active;
    for (int i = 0; i < 3; ++i) {
        const ImVec2 a(p.x + w * static_cast<float>(i), p.y);
        const ImVec2 b(p.x + w * static_cast<float>(i + 1), p.y + h);
        const bool on = (i == active);
        const ImU32 accent = kModeThemes[i].accent;
        if (on) {
            dl->AddRectFilled(a, b, Alpha(accent, 46), 7.0f * s);
            dl->AddRect(a, b, Alpha(accent, 100), 7.0f * s, 0.5f);
            dl->AddRectFilled(ImVec2(a.x + 12.0f * s, b.y - 3.0f * s),
                              ImVec2(b.x - 12.0f * s, b.y - 1.0f * s), accent, 1.0f * s);
        }
        const ImVec2 mark(a.x + 14.0f * s, p.y + h * 0.5f);
        const ImU32 mark_color = on ? accent : WithAlpha(0xFFFFFFFFu, 60);
        const float r = 3.5f * s;
        // 哨兵：菱形
        if (i == 0) {
            const ImVec2 pts[4] = {
                    ImVec2(mark.x, mark.y - r), ImVec2(mark.x + r, mark.y),
                    ImVec2(mark.x, mark.y + r), ImVec2(mark.x - r, mark.y)};
            dl->AddConvexPolyFilled(pts, 4, mark_color);
        // 飞镖：三角
        } else if (i == 1) {
            dl->AddTriangleFilled(ImVec2(mark.x, mark.y - r),
                                 ImVec2(mark.x - r, mark.y + r),
                                 ImVec2(mark.x + r, mark.y + r), mark_color);
        // 空中：圆点
        } else {
            dl->AddCircleFilled(mark, r, mark_color);
        }
        const ImVec2 label_size = TextSize(kModeThemes[i].name, 11);
        AddText(dl, ImVec2(a.x + 24.0f * s, p.y + (h - label_size.y) * 0.5f),
                on ? RoboGo::ui::Tint(accent, 0.25f, 0.45f) : c.dim,
                kModeThemes[i].name, 11);
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(a);
        if (ImGui::InvisibleButton("mode_tab", ImVec2(w, h))) result = i;
        ImGui::PopID();
    }
    return result;
}

/**
 * @brief 画右栏指令区（模式分段控件 + 当前页内容 + 指令回执）。
 * @note g_active_tab 决定整套视觉主题；切换时页签、色带、按钮色调、回执色标一起变。
 */
void DrawCommandDeck(const State &state, ImDrawList *dl, ImVec2 p, float width,
                     const Colors &c, float s) {
    const ModeTheme &theme = kModeThemes[g_active_tab];
    SectionLabel(dl, p, width, c, "指挥指令", nullptr);
    char mode_hint[64];
    std::snprintf(mode_hint, sizeof(mode_hint), "%s · %s", theme.code, theme.name);
    AddTextRightAligned(dl, p.x + width, p.y + 1.0f, Alpha(theme.accent, 220), mode_hint, 10.5f);
    float y = p.y + kSectH * s;

    // 页签：连通分段控件，与下方分离式指令按钮形态刻意不同。
    g_active_tab = DrawModeTabs(dl, ImVec2(p.x, y), width, 25.0f * s, c, g_active_tab, s);
    y += 25.0f * s + 9.0f * s;

    // 模式色带：横贯指令区的一条主题色细线，切换模式时整块区域一起换色。
    dl->AddRectFilled(ImVec2(p.x, y - 5.0f * s), ImVec2(p.x + width, y - 3.0f * s),
                      Alpha(theme.accent, 130), 1.0f * s);

    const ImVec2 grid_origin(p.x, y);
    if (g_active_tab == 0) DrawSentryTab(dl, grid_origin, width, c, s);
    else if (g_active_tab == 1) DrawDartTab(state, dl, grid_origin, width, c, s);
    else DrawAirTab(state, dl, grid_origin, width, c, s);
    y += (29.0f + 6.0f) * 4.0f * s;

    // 指令回执
    const ImVec2 rp(p.x, y);
    const ImVec2 rq(p.x + width, y + 34.0f * s);
    Card(dl, rp, rq, c, 9.0f * s, WithAlpha(0xFFFFFFFFu, 7));
    // 回执条左侧色标：让「上一条指令」也带上当前模式的身份。
    dl->AddRectFilled(ImVec2(rp.x + 2.0f * s, rp.y + 7.0f * s),
                      ImVec2(rp.x + 5.0f * s, rq.y - 7.0f * s), Alpha(theme.accent, 170), 1.5f * s);
    char receipt[96];
    if (state.sentry_ctrl_result.has_value()) {
        std::snprintf(receipt, sizeof(receipt), "上一条指令 #%u · 结果 %u",
                      state.sentry_ctrl_result->command_id(), state.sentry_ctrl_result->result_code());
    } else {
        std::snprintf(receipt, sizeof(receipt), "暂无指令回执");
    }
    AddText(dl, ImVec2(rp.x + 14.0f * s, rp.y + 10.0f * s), c.text2, receipt, 10.5f);
    AddTextRightAligned(dl, rq.x - 12.0f * s, rp.y + 10.0f * s, c.dim, "链路正常", 10.5f);
}

}  // namespace

void DrawRightColumn(const State &state, const Layout &layout, ImDrawList *dl,
                     const Colors &c, const ImU32 ours, const ImU32 theirs, const float s) {
    const ImVec2 base = At(layout, layout.right_x, layout.col_y);
    const float w = layout.right_w;
    float y = 0.0f;

    DrawRoster(state, dl, ImVec2(base.x, base.y + y), w, false, c, theirs, s);
    y += (kSectH + kUnitH * 2.0f + kUnitGap + kBlockGap) * s;

    const float next = DrawBuildings(dl, ImVec2(base.x, base.y + y), w,
                                     EnemyBuildings(state, WeAreRed(state), ours, theirs),
                                     c, theirs, true, s);
    y = next - base.y + kBlockGap * s;

    // 指令页签是右栏的主要操作区；链路状态已并入顶栏，不再单独占一张卡片。
    DrawCommandDeck(state, dl, ImVec2(base.x, base.y + y), w, c, s);
    y += (kSectH + 25.0f + 9.0f + (29.0f + 6.0f) * 4.0f + 34.0f + 12.0f) * s;

    // 底部规则提示：原链路卡里的说明保留为纯文本（不占卡片），空间不足时自动省略。
    // 右栏较窄，拆成三行短句，避免长句被窗口边缘裁掉。
    const float note_top = base.y + layout.col_h - 46.0f * s;
    if (note_top > base.y + y + 40.0f * s) {
        AddText(dl, ImVec2(base.x, note_top), c.dim, "命中固定目标不扣群体血；", 10.0f);
        AddText(dl, ImVec2(base.x, note_top + 14.0f * s), c.dim, "4 发全中触发对方护甲展开。", 10.0f);
        AddText(dl, ImVec2(base.x, note_top + 28.0f * s), c.dim, "空中系统全自动，仅监视。", 10.0f);
    }
}

}  // namespace RoboGo::panel::detail
