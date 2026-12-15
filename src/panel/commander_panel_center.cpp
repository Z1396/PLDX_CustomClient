// commander_panel_center.cpp：指挥台中栏（KPI / 事件流 / 关键机制）。
//
// 全部为 ImDrawList 立即模式绘制：数据来自 State 的全局状态快照（控制度/伤害/经济/机制/日志），
// 由指挥台主绘制函数每帧在 UI 线程调用一次；本文件不发指令，唯一例外是「激活能量机关」按钮
// 经 CommandActions 下发 activate=1（需二次确认 + 10Hz 限频）。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"
#include "commander_panel_layout.hpp"

#include "imgui.h"
// WeAreRed
#include "app/team_util.hpp"
// 能量机关激活与限频查询
#include "io/command_actions.hpp"
#include "ui/hud_primitives.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace RoboGo::panel::detail {

using RoboGo::app::team_util::WeAreRed;
using RoboGo::ui::hud::AddText;
using RoboGo::ui::WithAlpha;

/**
 * @brief 中栏顶部 KPI 卡：控制度 / 总伤害 / 存活 / 剩余经济四格 + 双色控制度带。
 * @param ours/theirs 我方/敌方队色，已由调用方按 WeAreRed 解析好。
 * @param s DPI 缩放，本函数内所有像素常量都乘 s。
 * @note 存活数把「血量未知」也计入存活（未知 != 阵亡），避免数据未到时报 0 制造恐慌。
 * @note 控制度带按 cp_ally/(cp_ally+cp_enemy) 分界；双方都为 0 时各占一半。
 */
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
    // 阵营编号约定：本行用 slot.id（红 1~7）与其 +100（蓝 101~107）分别取双方血量。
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

    // 四格等宽：先扣掉左右各 16*s 内边距再均分，避免首尾列贴边。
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

/**
 * @brief 中栏事件流：合并系统日志与车辆日志，按 sequence 倒序展示最新至多 5 条。
 * @param width 预留列宽（当前未启用截断），保留以便与下方区块对齐。
 * @param height 可用高度；行高 27*s，越界的行直接截断，不提供滚动。
 * @note 左侧色条：type==2 红（错误）、type==1 琥珀（警告）、其余灰；重复事件在文案后追加 ×N。
 * @note 只保留最近 5 条：本区块是"刚刚发生了什么"的提示，不是完整日志（完整记录见日志面板）。
 */
void DrawEvents(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
                const float height, const Colors &c, const float s) {
    // 事件流按列宽截断暂未启用，保留参数与下方区块对齐
    (void) width;
    std::vector<const LogEntry *> entries;
    entries.reserve(state.system_logs.size() + state.vehicle_logs.size());
    for (const LogEntry &entry : state.system_logs) entries.push_back(&entry);
    for (const LogEntry &entry : state.vehicle_logs) entries.push_back(&entry);
    // 两个来源共用全局递增序号，合并后排序才能得到统一时间线。
    std::ranges::sort(entries, [](const LogEntry *a, const LogEntry *b) { return a->sequence > b->sequence; });

    if (entries.empty()) {
        AddText(dl, ImVec2(p.x, p.y + 6.0f * s), c.dim, "暂无事件", 11.5f);
        return;
    }
    // 最多 5 条：事件流只用于"最近发生了什么"，再多会把中栏撑满。
    const size_t count = std::min<size_t>(entries.size(), 5);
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

// 「激活能量机关」按钮的本地 UI 状态：是否处于二次确认、上次下发结果。
// 只影响按钮文案与反馈行，不属于协议状态；进程内保存，重启后回到初始态。
struct RuneActivateUiState {
    bool confirming = false;
    bool has_result = false;
    RoboGo::io::RuneActionResult last_result = RoboGo::io::RuneActionResult::Queued;
};
RuneActivateUiState g_rune_activate_ui;

}  // namespace

/**
 * @brief 关键机制卡：4 项状态（能量机关/飞镖闸门/哨兵姿态/护甲状态）+ 激活入口。
 * @param mqtt_client 保留形参：指令统一走 CommandActions，本函数不直接发布。
 * @param height 卡片高度；说明文字只在底部空间足够时绘制。
 * @note 精简原则：堡垒、前哨站、科技等级已由左栏建筑与资源摘要展示，这里不再重复；
 *       保留的 4 项都是需要指挥手关注或干预的实时状态。
 * @note 协议字段映射：rune_status 1=未激活 2=激活中 其他=已激活；
 *       dart.open 2/1/0=已开启/开启中/已关闭；posture_id 1/2/3=进攻/防御/移动；
 *       base_status 0/1/2=100% 防御增益/未展开/已展开。
 */
void DrawMechanisms(const State &state, RoboGo::io::MqttClient &mqtt_client,
                    ImDrawList *dl, const ImVec2 p, const float width, const float height,
                    const Colors &c, const float s) {
    // 指令统一走 CommandActions，保留参数以稳定调用点
    (void) mqtt_client;
    const ImVec2 q(p.x + width, p.y + height);
    Card(dl, p, q, c, kCardRadius * s, c.surface);
    AddText(dl, ImVec2(p.x + 14.0f * s, p.y + 12.0f * s), c.text2, "关键机制", 10.5f);

    // 每个字段先给「未同步/无数据」兜底文案，收到对应 proto 后再覆盖。
    char rune[48] = "未激活 · 0 环";
    if (state.rune_status_sync.has_value()) {
        const auto &v = *state.rune_status_sync;
        const char *status = v.rune_status() == 1 ? "未激活" : v.rune_status() == 2 ? "激活中" : "已激活";
        std::snprintf(rune, sizeof(rune), "%s · %.1f 环", status, static_cast<double>(v.average_rings()));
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
    char armor[48] = "等待数据";
    if (state.global_unit_status.has_value()) {
        const auto &u = *state.global_unit_status;
        std::snprintf(armor, sizeof(armor), "%s",
                      u.base_status() == 0 ? "100% 防御增益" : u.base_status() == 1 ? "未展开" : "已展开");
    }

    // 4 项都保留单列：屏幕再矮也能完整显示，不需要 4×2 的紧凑排布。
    const char *labels[4] = {"能量机关", "飞镖闸门", "哨兵姿态", "护甲状态"};
    const char *values[4] = {rune, dart, sentry, armor};
    constexpr int kRows = 4;
    const float row_h = 20.0f * s;
    const float top = p.y + 46.0f * s;
    // 说明文字固定在卡片底部：状态与说明之间自然留白，避免卡片头重脚轻。
    const float note_h = 30.0f * s;
    const bool show_note = top + static_cast<float>(kRows) * row_h + note_h + 6.0f * s <= q.y;
    const float note_y = q.y - 6.0f * s - 30.0f * s;
    const float list_bottom = show_note ? note_y - 6.0f * s : q.y - 6.0f * s;
    for (int i = 0; i < kRows; ++i) {
        const float y = top + static_cast<float>(i) * row_h;
        // 单项越界只跳过自己
        if (y + row_h > list_bottom) continue;
        KvRow(dl, ImVec2(p.x + 14.0f * s, y), width - 28.0f * s, c, labels[i], values[i], s);
    }

    // 能量机关受控入口固定在「关键机制」标题右侧：首次点击只展开二次确认，
    // 再次点击「确认发送」才下发；不自动循环，也不绑定 Esc 或其他键位。
    // RuneLinkReady 表示 MQTT 已连接且订阅已确认；未就绪时「确认发送」置灰、不会真正下发。
    const bool connected = RoboGo::io::CommandActions::Default().RuneLinkReady();
    const long long cooldown_ms = RoboGo::io::CommandActions::Default().RuneCooldownMs();
    const bool rate_limited = cooldown_ms > 0;
    const float action_h = 22.0f * s;
    const float action_gap = 5.0f * s;
    const float cancel_w = 42.0f * s;
    const float confirm_w = 72.0f * s;
    const float activate_w = 104.0f * s;
    // 按钮右对齐贴卡片右上角；进入确认态后整组左移，为「取消 + 确认发送」腾位。
    float action_x = q.x - 14.0f * s - activate_w;
    if (g_rune_activate_ui.confirming) {
        action_x = q.x - 14.0f * s - cancel_w - action_gap - confirm_w;
    }
    // 「激活」按钮只负责展开/收起二次确认，本身不发送任何指令。
    if (DeckButton(g_rune_activate_ui.confirming ? "取消" : "激活能量机关",
                   ImVec2(action_x, p.y + 7.0f * s),
                   ImVec2(g_rune_activate_ui.confirming ? cancel_w : activate_w, action_h),
                   ButtonKind::Ghost, true,
                   g_rune_activate_ui.confirming ? "取消本次激活，不发送指令。"
                                                 : "需二次确认；每次确认只发送一次 activate=1。")) {
        g_rune_activate_ui.confirming = !g_rune_activate_ui.confirming;
    }
    // 确认按钮在未连接或限频时置灰，tooltip 说明原因，避免操作手反复点。
    if (g_rune_activate_ui.confirming) {
        if (DeckButton("确认发送", ImVec2(action_x + cancel_w + action_gap, p.y + 7.0f * s),
                       ImVec2(confirm_w, action_h), ButtonKind::Danger,
                       connected && !rate_limited,
                       !connected ? "MQTT 未连接或订阅未就绪，不会发送。"
                                  : rate_limited ? "10Hz 限频中，请稍候。"
                                                 : "仅发送一次 activate=1，不会自动循环。")) {
            // 仅此处真正下发 activate=1；限频失败保留确认态允许重试，其他结果收起确认防止重复发送。
            const auto result = RoboGo::io::CommandActions::Default().ActivateRune();
            g_rune_activate_ui.has_result = true;
            g_rune_activate_ui.last_result = result;
            if (result != RoboGo::io::RuneActionResult::RateLimited) {
                g_rune_activate_ui.confirming = false;
            }
        }
    }

    // 反馈行按「未连接 > 限频 > 上次结果 > 就绪」的优先级出文案，颜色随状态切换。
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
