// commander_panel_tabs.cpp：指挥指令页签（哨兵 / 飞镖 / 空中）。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"

#include "imgui.h"
#include "io/command_actions.hpp"
#include "ui/hud_primitives.hpp"

#include <cstdio>

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::AddText;
using RoboGo::ui::hud::Colors;
using RoboGo::ui::hud::TextSize;

/**
 * @brief 画「哨兵」页签的 3×3 指令网格 + 确认/金币复活。
 * @note 思路：按钮的 label 与协议 2.2.31 的 command_id 一一对应，点击直接 SendSentryCtrlCommand；用 GridButton 的 col_span 让最后一行「金币复活」占两列。
 */
void DrawSentryTab(ImDrawList *dl, ImVec2 p, float width, const Colors &c, float s) {
    const float row_h = 29.0f * s;
    const float gap = 6.0f * s;
    // 一条哨兵指令：界面文案 + 协议 command_id（见 SentryCtrlCommand）。
    struct Cmd { const char *label; uint32_t id; };
    const Cmd cmds[9] = {
            {"进攻", 7}, {"防御", 8}, {"移动", 9},
            {"强化进攻", 10}, {"强化防御", 11}, {"强化移动", 12},
            {"远程补弹", 3}, {"远程回血", 4}, {"补弹", 1},
    };
    for (int i = 0; i < 9; ++i) {
        GridButton(cmds[i].label, p, width, row_h, gap, 3, i / 3, i % 3, 1,
                   ButtonKind::Ghost, true, nullptr,
                   [&, i]() { RoboGo::io::CommandActions::Default().Sentry(cmds[i].id); });
    }
    GridButton("确认复活", p, width, row_h, gap, 3, 3, 0, 1,
               ButtonKind::Primary, true, nullptr, [&]() { RoboGo::io::CommandActions::Default().Sentry(5); });
    GridButton("金币复活", p, width, row_h, gap, 3, 3, 1, 2,
               ButtonKind::Danger, true, nullptr, [&]() { RoboGo::io::CommandActions::Default().Sentry(6); });
    (void) dl; (void) c;
}

/**
 * @brief 画「飞镖」页签（5 个选靶 + 闸门开关 + 确认发射）。
 * @note 思路：target_id / gate_open 是函数内 static 的本地 UI 态，若服务端下发了DartSelectTargetStatusSync 则以服务端为准覆盖；
 *        「确认发射」仅在闸门完全开启(open==2) 时可用，未开启时 disabled + tooltip 说明原因。
 */
void DrawDartTab(const State &state, ImDrawList *dl, ImVec2 p, float width, const Colors &c, float s) {
    static const char *kTargets[5] = {"前哨站", "基地固定", "随机固定", "随机移动", "末端移动"};
    static uint32_t target_id = 1;
    static bool gate_open = false;
    if (state.dart_select_target_status_sync.has_value()) {
        target_id = state.dart_select_target_status_sync->target_id();
        gate_open = state.dart_select_target_status_sync->open() != 0;
    }
    const int gate_state = state.dart_select_target_status_sync.has_value()
                                   ? static_cast<int>(state.dart_select_target_status_sync->open()) : 0;

    const float row_h = 29.0f * s;
    const float gap = 6.0f * s;
    for (int i = 0; i < 5; ++i) {
        const bool selected = target_id == static_cast<uint32_t>(i + 1);
        GridButton(kTargets[i], p, width, row_h, gap, 3, i / 3, i % 3, 1,
                   selected ? ButtonKind::TabOn : ButtonKind::Ghost, true, nullptr,
                   [&, i]() {
                       target_id = static_cast<uint32_t>(i + 1);
                       RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, false);
                   });
    }
    GridButton(gate_open ? "关闭闸门" : "开启闸门", p, width, row_h, gap, 3, 2, 0, 1,
               ButtonKind::Ghost, true, nullptr,
               [&]() { gate_open = !gate_open; RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, false); });
    const bool can_launch = gate_state == 2;
    GridButton("确认发射", p, width, row_h, gap, 3, 2, 1, 2,
               ButtonKind::Danger, can_launch,
               can_launch ? "确认发射飞镖" : "闸门尚未完全开启，暂时无法发射",
               [&]() { RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, true); });

    char gate_text[64];
    std::snprintf(gate_text, sizeof(gate_text), "闸门 %s",
                  gate_state == 2 ? "已开启" : gate_state == 1 ? "开启中" : "已关闭");
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + (row_h + gap) * 3.0f + 8.0f * s), c.dim, gate_text, 11);
}

/**
 * @brief 画「空中」页签（只做状态监视）。
 * @note 思路：2027 起空中系统全自动、协议无下行指令，因此所有按钮都 disabled 并附说明，位置从 radar.robots_info(10) 取（旧 12 项布局中的空中槽位）
 *        。
 */
void DrawAirTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                const Colors &c, float s) {
    const float row_h = 29.0f * s;
    const float gap = 6.0f * s;
    bool found = false;
    float map_x = 0.0f, map_y = 0.0f;
    if (state.radar_info_to_client.has_value()) {
        const auto &radar = *state.radar_info_to_client;
        if (radar.robots_info_size() >= 12) {
            const auto &info = radar.robots_info(10);
            if (info.target_pos_x() != 0 || info.target_pos_y() != 0) {
                found = true;
                map_x = static_cast<float>(info.target_pos_x());
                map_y = static_cast<float>(info.target_pos_y());
            }
        }
    }
    char status[96];
    if (found) std::snprintf(status, sizeof(status), "在场 · 坐标 %.0f, %.0f", map_x, map_y);
    else std::snprintf(status, sizeof(status), "未获取到空中系统位置");
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + 2.0f * s), found ? c.green : c.dim, status, 11.5f);
    // 「仅监视」徽标：空中系统 2027 起全自动、没有下行指令，用徽标与另两个可操作模式区分。
    SoftBadge(dl, ImVec2(p.x + width - TextSize("仅监视", 9).x - 18.0f * s, p.y),
              "仅监视", kModeThemes[2].accent, c, s);

    GridButton("紧急停桨", p, width, row_h, gap, 3, 1, 0, 1, ButtonKind::Ghost, false,
               "2027 协议未提供空中系统下行指令；紧急停桨只能由遥控器执行。", []() {});
    GridButton("召回", p, width, row_h, gap, 3, 1, 1, 2, ButtonKind::Ghost, false,
               "2027 协议未提供空中系统下行指令；空中系统按规则全自动行动。", []() {});
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + (row_h + gap) * 2.0f + 10.0f * s), c.dim,
            "6 号全自动，仅做状态监视", 11);
}

}  // namespace RoboGo::panel::detail
