// commander_panel_center.cpp：指挥台中栏（KPI / 事件流 / 关键机制）。
//
// 布局：KPI 是四格指标加底部双色控制度带；事件流按行高截取最近日志；
// 关键机制卡包含四行状态、右上能量机关操作入口和底部说明。
// 数据流：State 的 GlobalUnitStatus、GlobalLogisticsStatus、日志及各机制同步消息
// 提供只读快照；唯一发送动作是“确认发送”经 CommandActions::ActivateRune 提交一次
// activate=1，MQTT 客户端参数本身保留但未直接使用。
// 交互不变量：未知血量按存活计数；日志按 sequence 倒序最多显示 5 条且不滚动；
// 能量机关首次点击只进入/取消二次确认，连接未就绪或限频时确认按钮禁用；
// RateLimited 保留确认态以便重试，其他结果收起确认，避免连续重复发送。
#include "commander_panel_internal.hpp"
// DeckButton/ButtonKind 等按钮原语。
#include "commander_panel_controls.hpp"
// KvRow/Card 及布局常量。
#include "commander_panel_layout.hpp"

// ImGui 绘制和文本接口。
#include "imgui.h"
// WeAreRed：KPI 中双方编号的红蓝映射。
#include "app/team_util.hpp"
// CommandActions：能量机关连接状态、限频查询和发送结果。
#include "io/command_actions.hpp"
// HUD 文本辅助。
#include "ui/hud_primitives.hpp"

// std::min/max/clamp：日志数量和布局高度处理。
#include <algorithm>
// std::snprintf：指标、状态和反馈文本格式化。
#include <cstdio>
// std::vector<const LogEntry *>：合并两个日志来源。
#include <vector>

namespace RoboGo::panel::detail {

// 己方阵营判断。
using RoboGo::app::team_util::WeAreRed;
// HUD 左对齐文本。
using RoboGo::ui::hud::AddText;
// 按 alpha 调整颜色。
using RoboGo::ui::WithAlpha;

/**
 * @brief 绘制 KPI 卡：控制度、总伤害、存活、剩余经济和控制度带。
 * @param state 全局建筑/控制/伤害、机器人和经济状态。
 * @param dl 当前窗口绘制列表。
 * @param p 卡片左上角。
 * @param width 卡片宽度。
 * @param height 卡片高度。
 * @param c HUD 色板。
 * @param ours 我方颜色。
 * @param theirs 敌方颜色。
 * @param s DPI 缩放。
 * @note 血量未知也计入存活；控制度总和为 0 时比例取 0.5，即双方各半。
 */
void DrawKpi(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
             // 参数续行：KPI 高度、配色、双方颜色与缩放。
             const float height, const Colors &c, const ImU32 ours, const ImU32 theirs,
             // 参数续行：缩放比例。
             const float s) {
    // 卡片右下角。
    const ImVec2 q(p.x + width, p.y + height);
    // 画统一卡片底板。
    Card(dl, p, q, c, kCardRadius * s, c.surface);

    // GlobalUnitStatus 同时提供控制度和总伤害；未到时各项使用 0 占位。
    const auto &unit = state.global_unit_status;
    // 我方总控制度。
    const uint32_t cp_ally = unit.has_value() ? unit->total_cp_ally() : 0;
    // 敌方总控制度。
    const uint32_t cp_enemy = unit.has_value() ? unit->total_cp_enemy() : 0;
    // 我方总伤害。
    const uint32_t dmg_ally = unit.has_value() ? unit->total_damage_ally() : 0;
    // 敌方总伤害。
    const uint32_t dmg_enemy = unit.has_value() ? unit->total_damage_enemy() : 0;
    // 阵营编号约定：kRobotSlots 的 id 是红方基础编号，+100 为蓝方。
    int ally_alive = 0;
    // 统计敌方存活单位数量，用于上方人数徽标。
    int enemy_alive = 0;
    // 遍历与阵容一致的四个单位槽位。
    for (const RobotSlotDef &slot : kRobotSlots) {
        // 我方红用基础 ID，我蓝用 +100；敌方相反。
        const UnitHp ally = GetUnitHp(state, WeAreRed(state) ? slot.id : slot.id + 100);
        // 按阵营换算敌方编号并取血量快照。
        const UnitHp enemy = GetUnitHp(state, WeAreRed(state) ? slot.id + 100 : slot.id);
        // 未知或存活都计入我方。
        if (!ally.known || ally.hp > 0) ++ally_alive;
        // 未知或存活都计入敌方。
        if (!enemy.known || enemy.hp > 0) ++enemy_alive;
    }
    // 剩余经济来自物流状态，缺失时为 0。
    const uint32_t gold = state.global_logistics_status.has_value()
                                  // 三元续行：无物流状态时剩余经济为 0。
                                  ? state.global_logistics_status->remaining_economy() : 0;

    // 四个指标各自的格式化缓冲区。
    char cp_text[48], dmg_text[48], alive_text[48], gold_text[48];
    // 控制度按“我方 : 敌方”显示。
    std::snprintf(cp_text, sizeof(cp_text), "%u : %u", cp_ally, cp_enemy);
    // 总伤害按“我方 : 敌方”显示。
    std::snprintf(dmg_text, sizeof(dmg_text), "%u : %u", dmg_ally, dmg_enemy);
    // 存活数按“我方 : 敌方”显示。
    std::snprintf(alive_text, sizeof(alive_text), "%d : %d", ally_alive, enemy_alive);
    // 经济只显示我方剩余值。
    std::snprintf(gold_text, sizeof(gold_text), "%u", gold);
    // 四个指标标题，顺序与 values 对应。
    const char *keys[4] = {"控制度", "总伤害", "存活", "剩余经济"};
    // 四个指标值文本。
    const char *values[4] = {cp_text, dmg_text, alive_text, gold_text};

    // 四格等宽：左右各留 16*s，再将剩余宽度均分。
    const float cell_w = (width - 32.0f * s) / 4.0f;
    // 依次绘制四列。
    for (int i = 0; i < 4; ++i) {
        // 第 i 列起点，包含左边距 16*s。
        const float x = p.x + 16.0f * s + cell_w * static_cast<float>(i);
        // 标题位于卡片上部。
        AddText(dl, ImVec2(x, p.y + 14.0f * s), c.dim, keys[i], 10.5f);
        // 数值位于标题下方；最后一项经济使用金色，其余用主文字色。
        AddText(dl, ImVec2(x, p.y + 31.0f * s),
                // 参数续行：KPI 数值颜色与字号。
                i == 3 ? c.gold : c.text, values[i], 16);
    }

    // 控制度带左端，左右与四格内容对齐。
    const ImVec2 band_min(p.x + 16.0f * s, q.y - 24.0f * s);
    // 控制度带右端和下端，厚度 6*s。
    const ImVec2 band_max(q.x - 16.0f * s, q.y - 18.0f * s);
    // 先画完整暗色底槽。
    dl->AddRectFilled(band_min, band_max, kSlot, 3.0f * s);
    // 双方控制度总和，用于计算我方占比。
    const uint32_t total = cp_ally + cp_enemy;
    // 总和大于 0 时按实际比例，否则各占一半。
    const float ratio = total > 0 ? static_cast<float>(cp_ally) / static_cast<float>(total) : 0.5f;
    // 我方段右端/敌我分界 X。
    const float split = band_min.x + (band_max.x - band_min.x) * ratio;
    // 分界大于左端时绘制我方段，避免零宽矩形。
    if (split > band_min.x) {
        // 我方从左向右填充，仅左侧保留圆角。
        dl->AddRectFilled(band_min, ImVec2(split, band_max.y), ours, 3.0f * s, ImDrawFlags_RoundCornersLeft);
    }
    // 分界小于右端时绘制敌方段，避免零宽矩形。
    if (split < band_max.x) {
        // 敌方从分界向右填充，仅右侧保留圆角。
        dl->AddRectFilled(ImVec2(split, band_min.y), band_max, theirs, 3.0f * s, ImDrawFlags_RoundCornersRight);
    }
}

/**
 * @brief 合并系统/车辆日志并绘制最近事件。
 * @param state 两个日志来源。
 * @param dl 绘制列表。
 * @param p 列表左上角。
 * @param width 预留宽度；当前未做文本截断，因此未使用。
 * @param height 可用高度；放不下的后续行直接不画。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note sequence 被当作两个来源共用的递增序号；repeat_count>1 时追加 ×N。
 */
void DrawEvents(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
                // 参数续行：事件区域高度、配色与缩放。
                const float height, const Colors &c, const float s) {
    // 保留 width 参数以对齐调用接口；当前事件文本未按列宽截断。
    (void) width;
    // 指针数组避免复制较大的 LogEntry，同时合并两个来源。
    std::vector<const LogEntry *> entries;
    // 预留两个来源的总条目容量，减少重分配。
    entries.reserve(state.system_logs.size() + state.vehicle_logs.size());
    // 将系统日志地址加入数组。
    for (const LogEntry &entry : state.system_logs) entries.push_back(&entry);
    // 将车辆日志地址加入数组。
    for (const LogEntry &entry : state.vehicle_logs) entries.push_back(&entry);
    // 按 sequence 降序排列，最新的在前；两个来源共用全局递增序号。
    std::ranges::sort(entries, [](const LogEntry *a, const LogEntry *b) { return a->sequence > b->sequence; });

    // 没有任何日志时显示占位并提前返回。
    if (entries.empty()) {
        // 占位文字位于列表顶部。
        AddText(dl, ImVec2(p.x, p.y + 6.0f * s), c.dim, "暂无事件", 11.5f);
        // 结束本函数。
        return;
    }
    // 最多显示 5 条：这里只是“最近发生了什么”，完整日志由其他面板负责。
    const size_t count = std::min<size_t>(entries.size(), 5);
    // 每行高度 27*s。
    const float row_h = 27.0f * s;
    // 列表底部边界，用于按高度裁剪整行。
    const float max_y = p.y + height;
    // 按最新到最旧遍历最多 5 条。
    for (size_t i = 0; i < count; ++i) {
        // 第 i 行顶部 Y。
        const float y = p.y + static_cast<float>(i) * row_h;
        // 整行放不下时 break；后续行更靠下，也不可能放下。
        if (y + row_h > max_y) break;
        // 解引用排序后的日志指针。
        const LogEntry &entry = *entries[i];
        // 左侧色条：type==2 错误红，type==1 警告琥珀，其余淡白。
        const ImU32 mark = entry.type == 2 ? c.red : (entry.type == 1 ? c.amber : WithAlpha(0xFFFFFFFFu, 46));
        // 错误/警告使用不同的浅色正文，普通事件用次级文字色。
        const ImU32 text_color = entry.type == 2 ? IM_COL32(232, 188, 188, 255)
                                // 三元续行：事件类型对应的文本颜色。
                                : entry.type == 1 ? IM_COL32(220, 187, 150, 255) : c.text2;
        // 画 3*s 宽、12*s 高的事件级别色条。
        dl->AddRectFilled(ImVec2(p.x, y + 3.0f * s), ImVec2(p.x + 3.0f * s, y + 15.0f * s), mark, 2.0f * s);
        // 时间文本位于色条右侧。
        AddText(dl, ImVec2(p.x + 12.0f * s, y + 2.0f * s), c.dim, entry.time, 10.5f);
        // 事件正文缓冲区。
        char text[256];
        // 重复次数大于 1 时追加 ×N。
        if (entry.repeat_count > 1) {
            // 重复事件显示次数后缀。
            std::snprintf(text, sizeof(text), "%s (×%u)", entry.text.c_str(), entry.repeat_count);
        // 普通事件直接复制原文。
        } else {
            // 普通事件直接显示原文。
            std::snprintf(text, sizeof(text), "%s", entry.text.c_str());
        }
        // 正文固定从时间右侧 84*s 开始，使用按级别选择的颜色。
        AddText(dl, ImVec2(p.x + 84.0f * s, y + 1.0f * s), text_color, text, 11.5f);
    }
}

// 文件内部辅助绘制函数。
namespace {

// “激活能量机关”按钮的本地 UI 状态：是否二次确认、上次提交结果。
// 只影响按钮文案与反馈行，不属于协议状态；进程内保存，重启回到初始态。
struct RuneActivateUiState {
    // 是否已经展开“取消 + 确认发送”。
    bool confirming = false;
    // 是否已有一次发送结果可显示。
    bool has_result = false;
    // 最近一次发送结果，默认 Queued 但 has_result=false 时不展示。
    RoboGo::io::RuneActionResult last_result = RoboGo::io::RuneActionResult::Queued;
};

// 全文件共享的能量机关 UI 状态；面板重建不会清除确认态或结果文本。
RuneActivateUiState g_rune_activate_ui;

}  // namespace

/**
 * @brief 绘制关键机制卡及能量机关激活确认入口。
 * @param state 机制同步消息。
 * @param mqtt_client 保留参数；实际发送统一走 CommandActions。
 * @param dl 绘制列表。
 * @param p 卡片左上角。
 * @param width 卡片宽度。
 * @param height 卡片高度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 状态映射只解释代码中列出的真实字段：rune 1/2/其他、dart.open 2/1/其他、
 *       sentry posture 1/2/3、base_status 0/1/其他；未知值使用“未知/已展开”等既有分支。
 */
void DrawMechanisms(const State &state, RoboGo::io::MqttClient &mqtt_client,
                    // 参数续行：绘制列表、位置、宽高。
                    ImDrawList *dl, const ImVec2 p, const float width, const float height,
                    // 参数续行：配色与缩放。
                    const Colors &c, const float s) {
    // 指令统一走 CommandActions，保留参数以稳定调用点。
    (void) mqtt_client;
    // 卡片右下角。
    const ImVec2 q(p.x + width, p.y + height);
    // 卡片底板。
    Card(dl, p, q, c, kCardRadius * s, c.surface);
    // 卡片标题。
    AddText(dl, ImVec2(p.x + 14.0f * s, p.y + 12.0f * s), c.text2, "关键机制", 10.5f);

    // 能量机关默认文案：尚未收到同步时显示未激活、0 环。
    char rune[48] = "未激活 · 0 环";
    // 收到 RuneStatusSync 后覆盖状态和平均环数。
    if (state.rune_status_sync.has_value()) {
        // 只读引用。
        const auto &v = *state.rune_status_sync;
        // rune_status 1=未激活、2=激活中，其余在该三元表达式中归为“已激活”。
        const char *status = v.rune_status() == 1 ? "未激活" : v.rune_status() == 2 ? "激活中" : "已激活";
        // average_rings 以一位小数显示，并转 double 匹配 printf 的 %f。
        std::snprintf(rune, sizeof(rune), "%s · %.1f 环", status, static_cast<double>(v.average_rings()));
    }
    // 飞镖闸门默认已关闭。
    char dart[48] = "已关闭";
    // 收到飞镖选靶/闸门同步后读取 open。
    if (state.dart_select_target_status_sync.has_value()) {
        // 只读引用。
        const auto &d = *state.dart_select_target_status_sync;
        // open==2 已开启，==1 开启中，其余显示已关闭。
        std::snprintf(dart, sizeof(dart), "%s",
                      // 三元续行：飞镖闸门状态文本。
                      d.open() == 2 ? "已开启" : d.open() == 1 ? "开启中" : "已关闭");
    }
    // 哨兵姿态默认等待同步。
    char sentry[48] = "等待同步";
    // 收到 SentryStatusSync 后映射 posture_id。
    if (state.sentry_status_sync.has_value()) {
        // 只读引用。
        const auto &v = *state.sentry_status_sync;
        // 1 进攻、2 防御、3 移动，其他显示未知。
        std::snprintf(sentry, sizeof(sentry), "%s",
                      // 三元续行：哨兵姿态文本续行。
                      v.posture_id() == 1 ? "进攻" : v.posture_id() == 2 ? "防御"
                      // 三元续行：其他姿态默认未知。
                      : v.posture_id() == 3 ? "移动" : "未知");
    }
    // 基地护甲默认等待数据。
    char armor[48] = "等待数据";
    // GlobalUnitStatus 到达后读取我方基地 base_status。
    if (state.global_unit_status.has_value()) {
        // 只读引用。
        const auto &u = *state.global_unit_status;
        // 0=100% 防御增益，1=未展开，其余显示已展开。
        std::snprintf(armor, sizeof(armor), "%s",
                      // 三元续行：基地展开状态文本。
                      u.base_status() == 0 ? "100% 防御增益" : u.base_status() == 1 ? "未展开" : "已展开");
    }

    // 四个状态项始终单列，不使用 4×2 紧凑布局。
    const char *labels[4] = {"能量机关", "飞镖闸门", "哨兵姿态", "护甲状态"};
    // 与 labels 对应的已格式化值。
    const char *values[4] = {rune, dart, sentry, armor};
    // 状态行数固定为 4。
    constexpr int kRows = 4;
    // 每行高度 20*s。
    const float row_h = 20.0f * s;
    // 列表顶部在标题和反馈行之下。
    const float top = p.y + 46.0f * s;
    // 底部说明预留高度 30*s。
    const float note_h = 30.0f * s;
    // 只有四行、说明和间距都能放进卡片时才显示说明。
    const bool show_note = top + static_cast<float>(kRows) * row_h + note_h + 6.0f * s <= q.y;
    // 说明文字顶部 Y，固定距卡片底部 6*s+30*s。
    const float note_y = q.y - 6.0f * s - 30.0f * s;
    // 若显示说明，列表底界在 note_y 上方 6*s；否则列表可延伸到卡片底部上方 6*s。
    const float list_bottom = show_note ? note_y - 6.0f * s : q.y - 6.0f * s;
    // 逐行绘制机制状态。
    for (int i = 0; i < kRows; ++i) {
        // 第 i 行 Y。
        const float y = top + static_cast<float>(i) * row_h;
        // 单项越界只跳过自己，后续行更靠下也会继续判断，不改变布局状态。
        if (y + row_h > list_bottom) continue;
        // 使用统一键值行，左右各缩进 14*s。
        KvRow(dl, ImVec2(p.x + 14.0f * s, y), width - 28.0f * s, c, labels[i], values[i], s);
    }

    // 能量机关入口位于标题右侧：首次点击只展开二次确认，再次点击“确认发送”才下发。
    // 不自动循环，也不绑定 Esc 或其他键位。
    // RuneLinkReady 在本实现中要求客户端已绑定且 MQTT ConnectionState==Connected。
    const bool connected = RoboGo::io::CommandActions::Default().RuneLinkReady();
    // 查询进程级 100ms 限频器的剩余冷却毫秒；0 表示窗口已到期。
    const long long cooldown_ms = RoboGo::io::CommandActions::Default().RuneCooldownMs();
    // 剩余时间大于 0 时确认按钮禁用。
    const bool rate_limited = cooldown_ms > 0;
    // 操作按钮高度 22*s。
    const float action_h = 22.0f * s;
    // 取消与确认按钮间距 5*s。
    const float action_gap = 5.0f * s;
    // 确认态“取消”按钮宽 42*s。
    const float cancel_w = 42.0f * s;
    // “确认发送”按钮宽 72*s。
    const float confirm_w = 72.0f * s;
    // 非确认态“激活能量机关”按钮宽 104*s。
    const float activate_w = 104.0f * s;
    // 默认按钮右对齐卡片右上角。
    float action_x = q.x - 14.0f * s - activate_w;
    // 确认态需要并排放取消和确认，因此整组左移。
    if (g_rune_activate_ui.confirming) {
        // 计算按钮组的起始 X，使按钮右对齐到卡片右边界。
        action_x = q.x - 14.0f * s - cancel_w - action_gap - confirm_w;
    }
    // 第一个按钮：非确认态显示“激活能量机关”，确认态显示“取消”；只切换确认 UI。
    if (DeckButton(g_rune_activate_ui.confirming ? "取消" : "激活能量机关",
                   // 参数续行：动作按钮左上角位置。
                   ImVec2(action_x, p.y + 7.0f * s),
                   // 参数续行：按钮宽度与高度。
                   ImVec2(g_rune_activate_ui.confirming ? cancel_w : activate_w, action_h),
                   // 参数续行：按钮样式与可用状态。
                   ButtonKind::Ghost, true,
                   // 三元续行：取消确认提示。
                   g_rune_activate_ui.confirming ? "取消本次激活，不发送指令。"
                                                 // 三元续行：激活按钮提示。
                                                 : "需二次确认；每次确认只发送一次 activate=1。")) {
        // 翻转确认态；此分支不调用 ActivateRune。
        g_rune_activate_ui.confirming = !g_rune_activate_ui.confirming;
    }
    // 只有确认态才显示第二个“确认发送”按钮。
    if (g_rune_activate_ui.confirming) {
        // 连接未就绪或限频时 enabled=false；tooltip 按优先级说明原因。
        if (DeckButton("确认发送", ImVec2(action_x + cancel_w + action_gap, p.y + 7.0f * s),
                       // 参数续行：确认按钮位置与尺寸。
                       ImVec2(confirm_w, action_h), ButtonKind::Danger,
                       // 参数续行：按钮样式与可用条件。
                       connected && !rate_limited,
                       // 三元续行：未连接时提示文本。
                       !connected ? "MQTT 未连接或订阅未就绪，不会发送。"
                                  // 三元续行：限频中提示文本。
                                  : rate_limited ? "10Hz 限频中，请稍候。"
                                                 // 三元续行：就绪提示文本。
                                                 : "仅发送一次 activate=1，不会自动循环。")) {
            // 此处才真正提交一次 activate=1；门面返回 Queued/NotConnected/RateLimited/PublishFailed。
            const auto result = RoboGo::io::CommandActions::Default().ActivateRune();
            // 标记已有结果，供反馈行显示。
            g_rune_activate_ui.has_result = true;
            // 保存本次结果。
            g_rune_activate_ui.last_result = result;
            // 限频失败保留确认态，允许冷却后直接重试；其他结果收起确认，防止重复点击。
            if (result != RoboGo::io::RuneActionResult::RateLimited) {
                // 取消确认状态，关闭二次确认。
                g_rune_activate_ui.confirming = false;
            }
        }
    }

    // 反馈文本缓冲区。
    char rune_feedback[128];
    // 连接文本只用于反馈行。
    const char *link_text = connected ? "已连接" : "未连接";
    // 未连接优先级最高，明确未发送。
    if (!connected) {
        // 未连接/未就绪时的反馈文本。
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · 未发送", link_text);
    // 其次显示限频剩余时间。
    } else if (rate_limited) {
        // 限频中显示剩余冷却时间。
        std::snprintf(rune_feedback, sizeof(rune_feedback), "限频中 · %lldms 后可再次发送",
                       // 参数续行：冷却剩余毫秒。
                       cooldown_ms);
    // 再次显示最近一次动作结果。
    } else if (g_rune_activate_ui.has_result) {
        // Result 别名简化枚举引用。
        using Result = RoboGo::io::RuneActionResult;
        // 默认文案对应 Queued：已交给发布出口，等待状态回执。
        const char *result_text = "已提交，等待状态回执";
        // 未连接结果。
        if (g_rune_activate_ui.last_result == Result::NotConnected) result_text = "未连接，未发送";
        // 限频结果。
        else if (g_rune_activate_ui.last_result == Result::RateLimited) result_text = "限频中，本次未发送";
        // 校验/序列化/发布失败结果。
        else if (g_rune_activate_ui.last_result == Result::PublishFailed) result_text = "校验/序列化失败，未发送";
        // 组合连接状态和结果文本。
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · %s", link_text, result_text);
    // 没有历史结果且当前可发送时显示就绪与频率上限。
    } else {
        // 就绪时显示 10Hz 上限提示。
        std::snprintf(rune_feedback, sizeof(rune_feedback), "MQTT %s · 就绪（10Hz 上限）", link_text);
    }
    // 反馈行位于标题下方；未连接红色，限频琥珀，其余弱化色。
    AddText(dl, ImVec2(p.x + 14.0f * s, p.y + 28.0f * s),
            // 参数续行：反馈文本颜色与字号。
            connected ? (rate_limited ? c.amber : c.dim) : c.red, rune_feedback, 9.5f);

    // 仅在高度足够时显示底部两条规则说明。
    if (show_note) {
        // 第一条：哨兵人工干预会覆盖自动决策。
        AddText(dl, ImVec2(p.x + 14.0f * s, note_y), c.dim,
                // 参数续行：提示说明第一行。
                "指挥手下发哨兵指令会覆盖自动决策；", 10.5f);
        // 第二条：每次干预扣除全队金币。
        AddText(dl, ImVec2(p.x + 14.0f * s, note_y + 15.0f * s), c.dim,
                // 参数续行：提示说明第二行。
                "每次干预扣除全队金币。", 10.5f);
    }
}

}  // namespace RoboGo::panel::detail
