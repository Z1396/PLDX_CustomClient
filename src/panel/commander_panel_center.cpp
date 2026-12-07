// commander_panel_center.cpp：指挥台中栏（KPI / 事件流 / 关键机制）。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"
#include "commander_panel_layout.hpp"

#include "imgui.h"
#include "app/team_util.hpp"          // WeAreRed
#include "io/command_actions.hpp"     // 能量机关激活与限频查询
#include "ui/format_utils.hpp"        // FormatClock
#include "ui/hud_primitives.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace RoboGo::panel::detail {

using RoboGo::app::team_util::WeAreRed;
using RoboGo::ui::FormatClock;
using RoboGo::ui::hud::AddText;
using RoboGo::ui::WithAlpha;

void DrawKpi(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
             const float height, const Colors &c, const ImU32 ours, const ImU32 theirs,
             const float s) {
    const ImVec2 q(p.x + width, p.y + height);
    Card(dl, p, q, c, kCardRadius * s, c.surface);

    const auto &unit = state.global_unit_status;
    const uint32_t cp_ally = unit.has_value() ? unit->total_cp_ally() : 0;
    const uint32_t cp_enemy = unit.has_value() ? unit->total_cp_enemy() : 0;
    const uint32_t dmg_ally = unit.has_value() ? unit->total_damage_ally() : 0;
    const uint32_t dmg_enemy = unit.has_value() ? unit->total_damage_enemy() : 0;
    int ally_alive = 0;
    int enemy_alive = 0;
    for (const RobotSlotDef &slot : kRobotSlots) {
        const UnitHp ally = GetUnitHp(state, WeAreRed(state) ? slot.id : slot.id + 100);
        const UnitHp enemy = GetUnitHp(state, WeAreRed(state) ? slot.id + 100 : slot.id);
        if (!ally.known || ally.hp > 0) ++ally_alive;
        if (!enemy.known || enemy.hp > 0) ++enemy_alive;
    }
    const uint32_t gold = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->remaining_economy() : 0;

    char cp_text[48], dmg_text[48], alive_text[48], gold_text[48];
    std::snprintf(cp_text, sizeof(cp_text), "%u : %u", cp_ally, cp_enemy);
    std::snprintf(dmg_text, sizeof(dmg_text), "%u : %u", dmg_ally, dmg_enemy);
    std::snprintf(alive_text, sizeof(alive_text), "%d : %d", ally_alive, enemy_alive);
    std::snprintf(gold_text, sizeof(gold_text), "%u", gold);
    const char *keys[4] = {"控制度", "总伤害", "存活", "剩余经济"};
    const char *values[4] = {cp_text, dmg_text, alive_text, gold_text};

    const float cell_w = (width - 32.0f * s) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        const float x = p.x + 16.0f * s + cell_w * static_cast<float>(i);
        AddText(dl, ImVec2(x, p.y + 14.0f * s), c.dim, keys[i], 10.5f);
        AddText(dl, ImVec2(x, p.y + 31.0f * s),
                i == 3 ? c.gold : c.text, values[i], 16);
    }

    // 双色控制度带：我方从左、敌方从右，中间一条分界。
    const ImVec2 band_min(p.x + 16.0f * s, q.y - 24.0f * s);
    const ImVec2 band_max(q.x - 16.0f * s, q.y - 18.0f * s);
    dl->AddRectFilled(band_min, band_max, kSlot, 3.0f * s);
    const uint32_t total = cp_ally + cp_enemy;
    const float ratio = total > 0 ? static_cast<float>(cp_ally) / static_cast<float>(total) : 0.5f;
    const float split = band_min.x + (band_max.x - band_min.x) * ratio;
    if (split > band_min.x) {
        dl->AddRectFilled(band_min, ImVec2(split, band_max.y), ours, 3.0f * s, ImDrawFlags_RoundCornersLeft);
    }
    if (split < band_max.x) {
        dl->AddRectFilled(ImVec2(split, band_min.y), band_max, theirs, 3.0f * s, ImDrawFlags_RoundCornersRight);
    }
}

void DrawEvents(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
                const float height, const Colors &c, const float s) {
    (void) width;  // 事件流按列宽截断暂未启用，保留参数与下方区块对齐
    std::vector<const LogEntry *> entries;
    entries.reserve(state.system_logs.size() + state.vehicle_logs.size());
    for (const LogEntry &entry : state.system_logs) entries.push_back(&entry);
    for (const LogEntry &entry : state.vehicle_logs) entries.push_back(&entry);
    std::ranges::sort(entries, [](const LogEntry *a, const LogEntry *b) { return a->sequence > b->sequence; });

    if (entries.empty()) {
        AddText(dl, ImVec2(p.x, p.y + 6.0f * s), c.dim, "暂无事件", 11.5f);
        return;
    }
    const size_t count = std::min<size_t>(entries.size(), 8);
    const float row_h = 27.0f * s;
    const float max_y = p.y + height;
    for (size_t i = 0; i < count; ++i) {
        const float y = p.y + static_cast<float>(i) * row_h;
        if (y + row_h > max_y) break;
        const LogEntry &entry = *entries[i];
        const ImU32 mark = entry.type == 2 ? c.red : (entry.type == 1 ? c.amber : WithAlpha(0xFFFFFFFFu, 46));
        const ImU32 text_color = entry.type == 2 ? IM_COL32(232, 188, 188, 255)
                                : entry.type == 1 ? IM_COL32(220, 187, 150, 255) : c.text2;
        dl->AddRectFilled(ImVec2(p.x, y + 3.0f * s), ImVec2(p.x + 3.0f * s, y + 15.0f * s), mark, 2.0f * s);
        AddText(dl, ImVec2(p.x + 12.0f * s, y + 2.0f * s), c.dim, entry.time, 10.5f);
        char text[256];
        if (entry.repeat_count > 1) {
            std::snprintf(text, sizeof(text), "%s (×%u)", entry.text.c_str(), entry.repeat_count);
        } else {
            std::snprintf(text, sizeof(text), "%s", entry.text.c_str());
        }
        AddText(dl, ImVec2(p.x + 84.0f * s, y + 1.0f * s), text_color, text, 11.5f);
    }
}

namespace {

struct RuneActivateUiState {
    bool confirming = false;
    bool has_result = false;
    RoboGo::io::RuneActionResult last_result = RoboGo::io::RuneActionResult::Queued;
};
RuneActivateUiState g_rune_activate_ui;

}  // namespace

void DrawMechanisms(const State &state, RoboGo::io::MqttClient &mqtt_client,
                    ImDrawList *dl, const ImVec2 p, const float width, const float height,
                    const Colors &c, const float s) {
    (void) mqtt_client;  // 指令统一走 CommandActions，保留参数以稳定调用点
    const ImVec2 q(p.x + width, p.y + height);
    Card(dl, p, q, c, kCardRadius * s, c.surface);
    AddText(dl, ImVec2(p.x + 14.0f * s, p.y + 12.0f * s), c.text2, "关键机制", 10.5f);

    char rune[48] = "未激活 · 0 环";
    if (state.rune_status_sync.has_value()) {
        const auto &v = *state.rune_status_sync;
        const char *status = v.rune_status() == 1 ? "未激活" : v.rune_status() == 2 ? "激活中" : "已激活";
        std::snprintf(rune, sizeof(rune), "%s · %.1f 环", status, static_cast<double>(v.average_rings()));
    }
    char fort[48] = "无占领计时";
    char enemy_fort[48] = "等待数据";
    if (state.global_special_mechanism.has_value()) {
        const auto &m = *state.global_special_mechanism;
        bool any = false;
        for (int i = 0; i < m.mechanism_id_size(); ++i) {
            const uint32_t id = m.mechanism_id(i);
            const int32_t sec = i < m.mechanism_time_sec_size() ? m.mechanism_time_sec(i) : 0;
            if (id == 1) { std::snprintf(fort, sizeof(fort), "%s", FormatClock(sec).c_str()); any = true; }
            if (id == 2) { std::snprintf(enemy_fort, sizeof(enemy_fort), "%s", FormatClock(sec).c_str()); any = true; }
        }
        if (!any) std::snprintf(fort, sizeof(fort), "无占领计时");
    }
    char dart[48] = "已关闭";
    if (state.dart_select_target_status_sync.has_value()) {
        const auto &d = *state.dart_select_target_status_sync;
        std::snprintf(dart, sizeof(dart), "%s",
                      d.open() == 2 ? "已开启" : d.open() == 1 ? "开启中" : "已关闭");
    }
    char sentry[48] = "等待同步";
    if (state.sentry_status_sync.has_value()) {
        const auto &v = *state.sentry_status_sync;
        std::snprintf(sentry, sizeof(sentry), "%s",
                      v.posture_id() == 1 ? "进攻" : v.posture_id() == 2 ? "防御"
                      : v.posture_id() == 3 ? "移动" : "未知");
    }
    char outpost[48] = "等待数据";
    char armor[48] = "等待数据";
    char tech[24] = "0";
    if (state.global_unit_status.has_value()) {
        const auto &u = *state.global_unit_status;
        const uint32_t status = WeAreRed(state) ? u.outpost_r_status() : u.outpost_b_status();
        std::snprintf(outpost, sizeof(outpost), "%s",
                      status == 1 ? "我方完全" : status == 2 ? "我方临时"
                      : status == 3 ? "敌方临时" : status == 4 ? "敌方完全" : "未知");
        std::snprintf(armor, sizeof(armor), "%s",
                      u.base_status() == 0 ? "100% 防御增益" : u.base_status() == 1 ? "未展开" : "已展开");
    }
    if (state.global_logistics_status.has_value()) {
        std::snprintf(tech, sizeof(tech), "%u", state.global_logistics_status->tech_level());
    }

    const char *labels[8] = {"能量机关", "堡垒", "飞镖闸门", "前哨站", "哨兵姿态", "护甲状态", "对方堡垒", "科技等级"};
    const char *values[8] = {rune, fort, dart, outpost, sentry, armor, enemy_fort, tech};
    // 高度不足时切成「4 行 × 2 列」：地图占满宽度后下方只剩约 150px，单列会丢掉后半状态。
    // 高度充足时保持原来的单列 8 行，观感不变；列宽由调用方在 compact 模式下加宽。
    const bool two_columns = height < 220.0f * s;
    const int rows = two_columns ? 4 : 8;
    const float row_h = (two_columns ? 19.0f : 20.0f) * s;
    const float inner_w = width - 28.0f * s;
    const float col_gap = 12.0f * s;
    const float col_w = two_columns ? (inner_w - col_gap) * 0.5f : inner_w;
    const float top = p.y + 46.0f * s;
    const float note_y = top + static_cast<float>(rows) * row_h + 6.0f * s;
    const bool show_note = note_y + 30.0f * s <= q.y - 6.0f * s;
    const float list_bottom = q.y - (show_note ? 30.0f : 6.0f) * s;
    for (int i = 0; i < 8; ++i) {
        const int col = two_columns ? i / rows : 0;
        const int row = two_columns ? i % rows : i;
        const float x = p.x + 14.0f * s + static_cast<float>(col) * (col_w + col_gap);
        const float y = top + static_cast<float>(row) * row_h;
        if (y + row_h > list_bottom) continue;  // 单项越界只跳过自己，不阻断另一列
        KvRow(dl, ImVec2(x, y), col_w, c, labels[i], values[i], s);
    }

    // 能量机关受控入口固定在「关键机制」标题右侧：首次点击只展开二次确认，
    // 再次点击「确认发送」才下发；不自动循环，也不绑定 Esc 或其他键位。
    const bool connected = RoboGo::io::CommandActions::Default().RuneLinkReady();
    const long long cooldown_ms = RoboGo::io::CommandActions::Default().RuneCooldownMs();
    const bool rate_limited = cooldown_ms > 0;
    const float action_h = 22.0f * s;
    const float action_gap = 5.0f * s;
    const float cancel_w = 42.0f * s;
    const float confirm_w = 72.0f * s;
    const float activate_w = 104.0f * s;
    float action_x = q.x - 14.0f * s - activate_w;
    if (g_rune_activate_ui.confirming) {
        action_x = q.x - 14.0f * s - cancel_w - action_gap - confirm_w;
    }
    if (DeckButton(g_rune_activate_ui.confirming ? "取消" : "激活能量机关",
                   ImVec2(action_x, p.y + 7.0f * s),
                   ImVec2(g_rune_activate_ui.confirming ? cancel_w : activate_w, action_h),
                   ButtonKind::Ghost, true,
                   g_rune_activate_ui.confirming ? "取消本次激活，不发送指令。"
                                                 : "需二次确认；每次确认只发送一次 activate=1。")) {
        g_rune_activate_ui.confirming = !g_rune_activate_ui.confirming;
    }
    if (g_rune_activate_ui.confirming) {
        if (DeckButton("确认发送", ImVec2(action_x + cancel_w + action_gap, p.y + 7.0f * s),
                       ImVec2(confirm_w, action_h), ButtonKind::Danger,
                       connected && !rate_limited,
                       !connected ? "MQTT 未连接或订阅未就绪，不会发送。"
                                  : rate_limited ? "10Hz 限频中，请稍候。"
                                                 : "仅发送一次 activate=1，不会自动循环。")) {
            const auto result = RoboGo::io::CommandActions::Default().ActivateRune();
            g_rune_activate_ui.has_result = true;
            g_rune_activate_ui.last_result = result;
            if (result != RoboGo::io::RuneActionResult::RateLimited) {
                g_rune_activate_ui.confirming = false;
            }
        }
    }

    char rune_feedback[128];
    const char *link_text = connected ? "已连接" : "未连接";
    if (!connected) {
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · 未发送", link_text);
    } else if (rate_limited) {
        std::snprintf(rune_feedback, sizeof(rune_feedback), "限频中 · %lldms 后可再次发送",
                       cooldown_ms);
    } else if (g_rune_activate_ui.has_result) {
        using Result = RoboGo::io::RuneActionResult;
        const char *result_text = "已提交，等待状态回执";
        if (g_rune_activate_ui.last_result == Result::NotConnected) result_text = "未连接，未发送";
        else if (g_rune_activate_ui.last_result == Result::RateLimited) result_text = "限频中，本次未发送";
        else if (g_rune_activate_ui.last_result == Result::PublishFailed) result_text = "校验/序列化失败，未发送";
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · %s", link_text, result_text);
    } else {
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · 就绪（10Hz 上限）", link_text);
    }
    AddText(dl, ImVec2(p.x + 14.0f * s, p.y + 28.0f * s),
            connected ? (rate_limited ? c.amber : c.dim) : c.red, rune_feedback, 9.5f);

    if (show_note) {
        AddText(dl, ImVec2(p.x + 14.0f * s, note_y), c.dim,
                "指挥手下发哨兵指令会覆盖自动决策；", 10.5f);
        AddText(dl, ImVec2(p.x + 14.0f * s, note_y + 15.0f * s), c.dim,
                "每次干预扣除全队金币。", 10.5f);
    }
}

}  // namespace RoboGo::panel::detail
