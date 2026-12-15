// commander_panel.cpp：指挥手全屏综合指挥台的总装入口。
//
// 用 ImGui 自绘「一条顶栏 + 左/中/右三栏」的全屏指挥视图。拆分后的模块分工：
// · commander_panel_layout.*   —— 三栏布局计算、共享绘制原语、建筑数据投影；
// · commander_panel_left.cpp   —— 我方阵容 / 建筑（含资源摘要） / 现场画面；
// · commander_panel_center.cpp —— KPI / 事件流（最近 5 条） / 关键机制（4 项，含能量机关激活）；
// · commander_panel_right.cpp  —— 敌方阵容 / 建筑 / 指挥指令页签；
// · commander_panel_map.cpp    —— 战术地图；
// · commander_panel_tabs.cpp   —— 哨兵 / 飞镖 / 空中页签；
// · commander_panel_controls.* —— 按钮、徽标、模式主题。
// 本文件只保留顶栏与总装：窗口、背景扫描线、中栏地图与下方区块的排布。
//
// 数据流：State 是主线程每帧由 MQTT 下行消息刷新的只读快照，所有 Draw* 函数只读它；
// 交互经 io::CommandActions 门面下发。文件不持有跨帧业务状态（页签状态在 controls 里）。
// 设计要点：
// · 全部走 ImDrawList 直接绘制，布局由 ComputeLayout 按 ImGui::GetScale() 一次算好，
// 所有尺寸以 1280×800 设计稿为基准乘 s，保证高 DPI 下不糊不越界；
// · 数据缺失时显示「未知 / 等待数据」而非臆造数值，所有 optional 都先 has_value() 再解引用；
// · 阵营统一走 team_util::WeAreRed / IsRedRobotId；base_health / enemy_base_* 是相对语义，
// outpost_r_* / outpost_b_* 是绝对红蓝，不能交换。
// 注意：本文件只读 State；需要改变比赛状态时必须回到 MQTT handler 或主线程，不要在这里写回。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
#include "commander_panel.hpp"
#include "commander_panel_controls.hpp"
#include "commander_panel_internal.hpp"
#include "commander_panel_layout.hpp"
// 指挥手角色、退出指挥台
#include "keyboard_mouse_state_manager.hpp"
// SPDLOG_INFO 日志宏
#include "logging/logging.hpp"
#include "ui/theme.hpp"
#include "ui/hud_primitives.hpp"
// FormatClockTo / 居中文本
#include "ui/format_utils.hpp"
// 阶段码 -> 中文（唯一来源）
#include "app/match_display.hpp"
// WeAreRed
#include "app/team_util.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

using RoboGo::app::match_display::StageName;
using RoboGo::app::team_util::WeAreRed;
using RoboGo::panel::detail::At;
using RoboGo::panel::detail::ButtonKind;
using RoboGo::panel::detail::Card;
using RoboGo::panel::detail::Col;
using RoboGo::panel::detail::ComputeLayout;
using RoboGo::panel::detail::DeckButton;
using RoboGo::panel::detail::DrawEvents;
using RoboGo::panel::detail::DrawKpi;
using RoboGo::panel::detail::DrawLeftColumn;
using RoboGo::panel::detail::DrawMechanisms;
using RoboGo::panel::detail::DrawRightColumn;
using RoboGo::panel::detail::kBg;
using RoboGo::panel::detail::kMapHeightDm;
using RoboGo::panel::detail::kMapWidthDm;
using RoboGo::panel::detail::Layout;
using RoboGo::panel::detail::ShowTacticalMap;

namespace {

namespace hud = RoboGo::ui::hud;
using RoboGo::ui::WithAlpha;

using hud::AddText;
using hud::AddTextCenteredIn;
using hud::Colors;
using hud::TextSize;

// 背景极淡扫描线
constexpr ImU32 kScanLine = WithAlpha(0xFFFFFFFFu, 2);

/**
 * @brief 取本文件使用的统一色板。
 * @note 直接复用 hud_primitives.hpp 的 MakeColors()，保证指挥台与主 HUD 配色同源。
 */
Colors MakeColors() {
    return hud::MakeColors();
}

/**
 * @brief 画贯穿全宽的顶栏（身份 / 比分与阶段 / 经济 / 链路 / 返回）。
 * @param mqtt_client 用于读连接状态与退出登录；所有其它数据只读 State。
 * @param video_ready 图传是否就绪，用于顶栏的「图传」状态点。
 * @note 左侧身份按「是否指挥手 → 本车 ID → 未知」三档取文案；中间比分与倒计时取 GameStatus；
 *       右侧把链路状态压缩成 MQTT / 图传 / 雷达三个状态点，原右栏的链路卡已并入这里；
 *       「返回」按钮对指挥手会额外清 client_id 退出登录，普通身份只退出指挥台视图。
 */
void DrawTopBar(const State &state, RoboGo::io::MqttClient &mqtt_client,
                const bool video_ready, const Layout &layout, ImDrawList *dl,
                const Colors &c, float s) {
    const ImVec2 p = At(layout, layout.pad, layout.top_y);
    const ImVec2 q(p.x + layout.size.x - 2.0f * layout.pad, p.y + layout.top_h);
    Card(dl, p, q, c, 13.0f * s, c.surface);

    // 左：身份
    const float badge_x = p.x + 14.0f * s;
    dl->AddRectFilled(ImVec2(badge_x, p.y + 14.0f * s), ImVec2(badge_x + 20.0f * s, p.y + 34.0f * s),
                      c.red, 5.0f * s);
    dl->AddRectFilled(ImVec2(badge_x + 6.5f * s, p.y + 20.5f * s),
                      ImVec2(badge_x + 13.5f * s, p.y + 27.5f * s), WithAlpha(0xFFFFFFFFu, 235), 1.0f * s);
    AddText(dl, ImVec2(badge_x + 29.0f * s, p.y + 9.0f * s), c.text, "综合指挥台", 12);
    const uint32_t round = state.game_status.has_value() ? state.game_status->current_round() : 0;
    const uint32_t total_rounds = state.game_status.has_value() ? state.game_status->total_rounds() : 0;
    const uint32_t self_robot_id = state.robot_static_status.has_value() ? state.robot_static_status->robot_id() : 0;
    char identity[64];
    if (is_commander_role()) {
        std::snprintf(identity, sizeof(identity), "指挥手");
    } else if (self_robot_id != 0) {
        std::snprintf(identity, sizeof(identity), "ID %u", self_robot_id);
    } else {
        std::snprintf(identity, sizeof(identity), "未知身份");
    }
    char subtitle[96];
    std::snprintf(subtitle, sizeof(subtitle), "%s · %s · 第 %u/%u 局", identity,
                  WeAreRed(state) ? "红方" : "蓝方", round, total_rounds);
    AddText(dl, ImVec2(badge_x + 29.0f * s, p.y + 27.0f * s), c.dim, subtitle, 10.5f);

    // 中：红比分 / 时钟+阶段 / 蓝比分
    const uint32_t red_score = state.game_status.has_value() ? state.game_status->red_score() : 0;
    const uint32_t blue_score = state.game_status.has_value() ? state.game_status->blue_score() : 0;
    const int32_t countdown = state.game_status.has_value() ? state.game_status->stage_countdown_sec() : 0;
    const char *stage = state.game_status.has_value() ? StageName(state.game_status->current_stage()) : "等待数据";
    char clock[16];
    RoboGo::ui::FormatClockTo(clock, countdown);
    const float cx = p.x + (q.x - p.x) * 0.5f;
    const float clock_w = 108.0f * s;
    const auto sep = [&](float x) {
        dl->AddLine(ImVec2(x, p.y + 10.0f * s), ImVec2(x, q.y - 10.0f * s), c.border, 1.0f);
    };
    const float left_sep = cx - clock_w * 0.5f - 58.0f * s;
    const float right_sep = cx + clock_w * 0.5f + 58.0f * s;
    sep(left_sep);
    sep(right_sep);

    dl->AddCircleFilled(ImVec2(left_sep - 30.0f * s, p.y + 24.0f * s), 3.0f * s, c.red);
    const std::string red_text = std::to_string(red_score);
    AddText(dl, ImVec2(left_sep - 22.0f * s, p.y + 12.0f * s), c.text, red_text.c_str(), 19);
    AddTextCenteredIn(dl, cx - clock_w * 0.5f, cx + clock_w * 0.5f, p.y + 7.0f * s, c.text, clock, 20);
    AddTextCenteredIn(dl, cx - clock_w * 0.5f, cx + clock_w * 0.5f, p.y + 30.0f * s, c.dim, stage, 10.5f);
    const std::string blue_text = std::to_string(blue_score);
    AddText(dl, ImVec2(right_sep + 14.0f * s, p.y + 12.0f * s), c.text, blue_text.c_str(), 19);
    dl->AddCircleFilled(ImVec2(right_sep + 44.0f * s, p.y + 24.0f * s), 3.0f * s, c.blue);

    // 右：链路三态（MQTT / 图传 / 雷达）+ 经济 + 返回。
    // 链路卡已并入顶栏：三个圆点 + 短标签，右栏不再单独占一张卡片。
    const uint32_t gold = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->remaining_economy() : 0;
    char gold_text[24];
    std::snprintf(gold_text, sizeof(gold_text), "%u", gold);
    const float return_w = 56.0f * s;
    const float return_x = q.x - 14.0f * s - return_w;

    const bool connected = mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected;
    const bool radar_synced = state.radar_info_to_client.has_value();
    // muted=true 的项在未就绪时用中性灰（雷达只是"还没收到"，不是故障）。
    struct LinkIndicator {
        const char *label;
        bool ok;
        bool muted;
    };
    const LinkIndicator indicators[3] = {
            {"MQTT", connected, false},
            {"图传", video_ready, false},
            {"雷达", radar_synced, true},
    };
    const float indicator_gap = 10.0f * s;
    // 先算总宽，再整体右对齐到「返回」按钮左侧。
    float indicators_w = 0.0f;
    for (const auto &indicator : indicators) {
        indicators_w += 6.0f * s + TextSize(indicator.label, 10.5f).x + indicator_gap;
    }
    indicators_w -= indicator_gap;
    const float indicators_start_x = return_x - 16.0f * s - indicators_w;
    float indicator_x = indicators_start_x;
    const float indicator_dot_y = p.y + 24.0f * s;
    for (const auto &indicator : indicators) {
        const ImU32 dot_color = indicator.ok ? c.green : (indicator.muted ? c.dim : c.red);
        dl->AddCircleFilled(ImVec2(indicator_x + 3.0f * s, indicator_dot_y), 2.5f * s, dot_color);
        AddText(dl, ImVec2(indicator_x + 11.0f * s, indicator_dot_y - 6.0f * s), c.text2,
                indicator.label, 10.5f);
        indicator_x += 6.0f * s + TextSize(indicator.label, 10.5f).x + indicator_gap;
    }

    // 经济在状态指示左侧，用一条竖线与链路状态分开。
    const float econ_w = TextSize(gold_text, 14).x + TextSize("剩余经济", 10.5f).x + 10.0f * s;
    const float econ_x = indicators_start_x - 20.0f * s - econ_w;
    AddText(dl, ImVec2(econ_x, p.y + 15.0f * s), c.gold, gold_text, 14);
    AddText(dl, ImVec2(econ_x + TextSize(gold_text, 14).x + 5.0f * s, p.y + 20.0f * s),
            c.dim, "剩余经济", 10.5f);
    dl->AddLine(ImVec2(econ_x - 12.0f * s, p.y + 10.0f * s),
                ImVec2(econ_x - 12.0f * s, q.y - 10.0f * s), c.border, 1.0f);

    const bool commander_exit = is_commander_role();
    const char *exit_tooltip = commander_exit
            ? "指挥手没有上一层：退出指挥台并退出登录，回到身份选择页。"
            : "返回上一层，保持登录连接（要退出登录请回开局面板的「登录控制」）。";
    if (DeckButton("返回", ImVec2(return_x, p.y + 10.0f * s),
                   ImVec2(return_w, 28.0f * s), ButtonKind::Ghost, true, exit_tooltip)) {
        if (commander_exit) {
            SPDLOG_INFO("退出指挥台并退出登录（指挥手）client_id={}", mqtt_client.get_client_id());
            set_commander_role(false);
            mqtt_client.set_client_id("");
        } else {
            exit_commander_console();
        }
    }
}

}  // namespace

/**
 * @brief 指挥台总入口。详见头文件。
 * @note 开一个覆盖全视口、无边框无滚动条的 ImGui 窗口 → 画深色底 + 极淡扫描线 → 画顶栏与左右栏
 *       → 中栏按场地宽高比算地图高度，再依次排 KPI、事件流、关键机制。
 *       所有尺寸来自 ComputeLayout，窗口本身不接收滚动，避免操作手误触。
 * @note 参数：video_* / map_* —— 由 platform_backend 提供的纹理句柄与尺寸，均为只读快照；
 *       video_inverted 表示现场画面预览是否按 180° 方向显示（只影响 UV）。
 * @note 注意：整个函数不写 State，也不持有任何纹理所有权；纹理生命周期归 PlatformBackend。
 */
void ShowCommanderPanel(const State &state,
                        RoboGo::io::MqttClient &mqtt_client,
                        ImTextureRef video_texture_ref,
                        const ImVec2 &video_size,
                        bool video_ready,
                        bool video_inverted,
                        ImTextureRef map_texture_ref,
                        const ImVec2 &map_texture_size,
                        ImTextureRef map_terrain_texture_ref,
                        const ImVec2 &map_terrain_texture_size) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float s = ImGui::GetScale();
    const Layout layout = ComputeLayout(viewport->Pos, viewport->Size, s);
    const Colors colors = MakeColors();
    const ImU32 ours = WeAreRed(state) ? colors.red : colors.blue;
    const ImU32 theirs = WeAreRed(state) ? colors.blue : colors.red;

    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Col(kBg));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::Begin("CommanderConsole", nullptr, flags);
    ImDrawList *dl = ImGui::GetWindowDrawList();

    // 背景：与主 HUD 一致的深色中性底，叠一层几乎不可见的扫描线。
    dl->AddRectFilled(layout.origin,
                      ImVec2(layout.origin.x + layout.size.x, layout.origin.y + layout.size.y), kBg);
    for (float y = layout.origin.y; y < layout.origin.y + layout.size.y; y += 4.0f * s) {
        dl->AddLine(ImVec2(layout.origin.x, y), ImVec2(layout.origin.x + layout.size.x, y), kScanLine, 1.0f);
    }

    DrawTopBar(state, mqtt_client, video_ready, layout, dl, colors, s);
    DrawLeftColumn(state, video_texture_ref, video_size, video_ready, video_inverted, layout, dl,
                   colors, ours, theirs, s);
    DrawRightColumn(state, layout, dl, colors, ours, theirs, s);

    // 中栏：地图（项目原设计）/ KPI / 事件流与关键机制。
    const ImVec2 mid = At(layout, layout.mid_x, layout.col_y);
    // 场地原始宽高比 280:150。地图矩形必须严格保持这个比例：ShowTacticalMap 里底图是
    // AddImage 到整个矩形、所有建筑/雷达/点击坐标也按 map_width / map_height 分别线性映射，
    // 矩形比例一变，整张场地连同圆形标记就会被一起拉伸（点位不错位，但形状失真）。
    // 布局优先级：地图占满中栏 > 保持 1.87:1 比例 > 下方信息区高度。
    // 地图「变小」靠 ComputeLayout 加宽左右侧栏、压窄中栏来实现，而不是在地图两侧留空带；
    // KPI / 事件 / 机制区同用 mid_w，会跟着一起变窄，整列视觉对齐。
    constexpr float kMapAspect = kMapWidthDm / kMapHeightDm;
    const float gap = 12.0f * s;
    // DrawKpi 内容需要 ≥75px（标签+数值+底部控制带）
    const float min_kpi_h = 80.0f * s;
    // 事件流/机制卡的最低可用高度
    const float min_lower_h = 120.0f * s;
    // 只有极端宽矮屏（如 2560×1080）才会触发高度预算，此时地图等比缩小并居中，仍不失真。
    const float map_h_budget = std::max(
            layout.col_h - gap * 2.0f - min_kpi_h - min_lower_h, 180.0f * s);
    // 高度始终由宽度反算，1.87:1 比例与所有坐标映射不变；只有极端宽矮屏会触发
    // map_h_budget，让地图等比缩小并居中（那时才有少量边，比例依旧正确）。
    const float map_w = std::min(layout.mid_w, map_h_budget * kMapAspect);
    const float map_h = map_w / kMapAspect;
    const float map_x = mid.x + (layout.mid_w - map_w) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(map_x, mid.y));
    ShowTacticalMap(state, map_texture_ref, map_texture_size,
                    map_terrain_texture_ref, map_terrain_texture_size,
                    ImVec2(map_w, map_h));
    const char *map_hint = "点击地图 = 向全队（含哨兵）下发标记";
    const ImVec2 hint_size = TextSize(map_hint, 10.5f);
    const ImVec2 hint_p(map_x + map_w - hint_size.x - 24.0f * s, mid.y + 9.0f * s);
    dl->AddRectFilled(ImVec2(hint_p.x - 7.0f * s, hint_p.y - 3.0f * s),
                      ImVec2(hint_p.x + hint_size.x + 7.0f * s, hint_p.y + hint_size.y + 3.0f * s),
                      IM_COL32(8, 10, 14, 160), 5.0f * s);
    AddText(dl, hint_p, WithAlpha(0xFFFFFFFFu, 128), map_hint, 10.5f);

    // 下方两块按剩余高度分配：KPI 取 38%（夹在 80~100），其余全给事件流与关键机制。
    const float kpi_y = mid.y + map_h + gap;
    const float remaining = mid.y + layout.col_h - kpi_y - gap;
    const float kpi_h = std::clamp(remaining * 0.38f, min_kpi_h, 100.0f * s);
    DrawKpi(state, dl, ImVec2(mid.x, kpi_y), layout.mid_w, kpi_h, colors, ours, theirs, s);

    const float lower_y = kpi_y + kpi_h + gap;
    const float lower_h = std::max(mid.y + layout.col_h - lower_y, min_lower_h);
    // 机制卡固定 4 项单列，宽度取中栏的 30%（夹在 240~300）即可，不再需要紧凑模式的 4×2 分支。
    const float mech_w = std::clamp(layout.mid_w * 0.30f, 240.0f * s, 300.0f * s);
    const float ev_w = std::max(layout.mid_w - mech_w - gap, 160.0f * s);
    DrawEvents(state, dl, ImVec2(mid.x + 4.0f * s, lower_y + 4.0f * s), ev_w - 8.0f * s,
               lower_h - 8.0f * s, colors, s);
    DrawMechanisms(state, mqtt_client, dl, ImVec2(mid.x + ev_w + 12.0f * s, lower_y),
                   mech_w, lower_h, colors, s);

    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}
