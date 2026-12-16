// header_panel.cpp：主 HUD 顶部区（状态条 + 双方队伍条）与判罚/事件浮层的实现。
//
// 每帧绘制四块互不重叠的内容：
// 1) ShowHeaderPanel：居中状态胶囊（比分 / 倒计时 / 阶段 / 金币 / 自瞄·小陀螺）
// + 左右各 300px 的队伍条（基地、前哨、2×2 单位块）；
// 2) ShowPenaltyBanner：判罚横幅（按类型配色 + 本地倒计时）；
// 3) ShowEventToasts：最近重要事件的堆叠提示（3.5 秒起淡出、6 秒移除、最多 6 条）；
// 4) GetPenaltyTypeName：判罚类型码 → 中文，供日志/横幅复用。
// 数据流：只读 State。状态胶囊取 GameStatus / GlobalLogisticsStatus；
// 队伍条取 GlobalUnitStatus + RobotStaticStatus + State::red_robots/blue_robots；
// 浮层取 State::penalty_info / event_toasts（都由 MQTT handler 写入）。
// 设计要点：
// · 全部 ImDrawList 自绘且窗口带 NoInputs，不与下方本车卡、日志面板抢交互；
// · 只显示 1/3/4/7 四台有血量的单位，2027 协议里 2/6/8/9 无血量故不占位；
// · 敌方栏做整体镜像（队头靠右、建筑标签靠右、数值靠左），保证两侧视觉对称；
// · 己方/对方建筑血量按 WeAreRed 换算到红/蓝槽位，前哨站字段本身是绝对红蓝，不参与交换；
// · 浮层用 steady_clock 算本地剩余时间，不受系统时间调整影响，也不依赖服务器持续推送。
// 依赖：ImGui（imgui_internal.h 提供 GetScale）、messages.pb.h、ui/theme.hpp、
// ui/hud_primitives.hpp、ui/format_utils.hpp、app/match_display.hpp、app/robot_registry.hpp、
// app/team_util.hpp。
// 注意：本文件不接收任何输入，所有按钮态都来自 State 里已解析好的字段。
// 2027-11-06 按「主界面定稿」实装：
// · 顶部由横跨全屏的 9 条细血条，改为居中状态胶囊 + 左右各 300px 的队伍条；
// · 队伍条为「基地 / 前哨 + 2×2 大数值单位块」，只显示 1/3/4/7 四台有血量的单位；
// · 2 保留位、6 空中、8 飞镖、9 雷达在 2027 协议里没有血量，不再占位；
// · 兵种名、弹药行、角标等重复/无用文字全部去掉。
// 全部使用 ImDrawList 直接绘制（不接收交互），由主窗口在每帧开头调用。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
#include "header_panel.hpp"
#include <cstdio>
#include <cstring>
#include <string>

#include "app/match_display.hpp"
#include "app/robot_registry.hpp"
#include "app/team_util.hpp"
// 控制看门狗状态（比赛模式 + 300ms 无成功上报）
#include "keyboard_mouse_state_manager.hpp"
#include "ui/format_utils.hpp"
#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"
namespace {

using RoboGo::ui::WithAlpha;  // 复用透明度混合，避免各绘制点重复计算 alpha。
using RoboGo::ui::hud::AddText;  // 复用带 DPI 字号的文字绘制原语。
using RoboGo::ui::hud::AddTextCenteredIn;  // 复用指定矩形内水平居中的文字绘制。
using RoboGo::ui::hud::AddTextRightAligned;  // 复用右对齐文字绘制，保证数值贴齐。
using RoboGo::ui::hud::Colors;  // 复用统一 HUD 色板类型。
using RoboGo::ui::hud::TextSize;  // 复用与实际字号一致的文字尺寸测量。

// 定稿只显示四台有血量的单位，编号与兵种名一一对应。
// 用户要求去掉纯数字编号、直接写清兵种：1 重装 / 3 步兵3 / 4 步兵4 / 7 哨兵。
constexpr std::array<int, 4> kHudRobotIds = {1, 3, 4, 7};
constexpr std::array<const char *, 4> kHudRobotLabels = {"重装", "步兵3", "步兵4", "哨兵"};  // 与 kHudRobotIds 按下标对应，直接显示兵种而非裸编号。
static_assert(kHudRobotIds.size() == kHudRobotLabels.size());  // 编译期保证编号和名称数量一致，防止越界取标签。

constexpr uint32_t kOutpostMaxHealth = 1000;  // 前哨站满血固定为 1000，用于血条比例。
constexpr uint32_t kBaseMaxHealth = 10000;  // 基地满血固定为 10000，用于血条比例。

/**
 * @brief 取主 HUD 统一色板（转发 hud_primitives.hpp 的 MakeColors）。
 * @return Colors 值类型，供本文件所有 Draw* 共享，避免各处重复取色。
 */
Colors MakeHudColors() {
    return RoboGo::ui::hud::MakeColors();  // 每次取当前主题色板，保持与其他 HUD 一致。
}

// 比赛阶段文案：技术暂停优先；结算阶段带结果码时拼成「结算 · 红方胜利」。
// 思路：优先级为「未连接 → 技术暂停中 → StageName(阶段)」；结算阶段(stage==5)且带
//       game_result 时追加「· 红方胜利/蓝方胜利/平局」，未知结果码则只显示阶段名。
// 参数：state —— 只读全局状态。
// 返回值：可直接交给 AddText 的 std::string。
std::string ResolveStageText(const State &state) {
    if (!state.game_status.has_value()) {  // 尚未收到 GameStatus：无法判断阶段。
        return "未连接";  // 返回未连接文案，不读取空 optional。
    }
    const GameStatus &status = *state.game_status;  // 取得已到达的比赛状态引用。
    if (status.is_paused()) {  // 技术暂停优先于普通阶段名。
        return "技术暂停中";  // 暂停期间显示明确的技术暂停文案。
    }
    const char *base = RoboGo::app::match_display::StageName(status.current_stage());  // 将协议阶段码转换为基础中文名称。
    if (status.current_stage() == 5 && status.has_game_result()) {  // 仅结算阶段且携带结果时追加胜负信息。
        const char *result = nullptr;  // 未知结果码保持空指针，稍后只显示阶段名。
        switch (status.game_result()) {  // 按 game_result 协议值映射胜负。
            case 0: result = "平局"; break;  // 结果码 0 表示平局。
            case 1: result = "红方胜利"; break;  // 结果码 1 表示红方胜利。
            case 2: result = "蓝方胜利"; break;  // 结果码 2 表示蓝方胜利。
            default: break;  // 其他结果码不改变 result，保留未知状态。
        }
        if (result != nullptr) {  // 只有识别出结果文案才拼接后缀。
            return std::string(base) + " · " + result;  // 阶段名与胜负之间用间隔点连接。
        }
    }
    return base;  // 无结果或未知结果时返回基础阶段名。
}

// 顶部胶囊：红方比分 / 倒计时 + 阶段 / 蓝方比分 / 金币 / 自瞄与小陀螺。
// 全部是裁判系统真实字段，没有装饰性假数据。
// 思路：按 52/142/52/92/132 五段划分宽度，依次是红方比分、倒计时+阶段、蓝方比分、
//       金币、自瞄/小陀螺两个状态 chip；段间用 1px 竖线分隔。所有数值缺数据时按 0，
//       阶段 0 强制把倒计时归零，避免显示上一局残留时间。
// 参数：viewport_size —— 主视口尺寸，用于水平居中；colors —— 统一色板。
void DrawTopBar(const State &state, ImDrawList *draw_list, const ImVec2 &viewport_size,
                const Colors &colors) {  // colors 由调用方统一构造，避免重复读取主题。
    const float s = ImGui::GetScale();  // 读取当前 UI 缩放，所有设计尺寸都乘该系数。
    const float bar_w = 470.0f * s;  // 状态胶囊设计宽度 470px。
    const float bar_h = 48.0f * s;  // 状态胶囊设计高度 48px。
    const float left = (viewport_size.x - bar_w) * 0.5f;  // 按主视口宽度计算水平居中的左边界。
    const float top = 18.0f * s;  // 胶囊距视口顶部 18px，与两侧队伍条齐平。
    const float bottom = top + bar_h;  // 由顶部坐标加高度得到下边界。

    draw_list->AddRectFilled(ImVec2(left, top), ImVec2(left + bar_w, bottom), colors.surface, 13.0f * s);  // 绘制胶囊实心背景和 13px 圆角。
    draw_list->AddRect(ImVec2(left, top), ImVec2(left + bar_w, bottom), colors.border, 13.0f * s, 0.5f);  // 绘制 0.5px 描边；该线宽不随 DPI 放大。

    uint32_t red_score = 0;  // 红方比分缺省为 0。
    uint32_t blue_score = 0;  // 蓝方比分缺省为 0。
    int32_t countdown = 0;  // 阶段倒计时缺省为 0。
    if (state.game_status.has_value()) {  // 仅在 GameStatus 已到达时读取真实比分和倒计时。
        red_score = state.game_status->red_score();  // 读取红方累计比分。
        blue_score = state.game_status->blue_score();  // 读取蓝方累计比分。
        countdown = state.game_status->stage_countdown_sec();  // 读取当前阶段剩余秒数。
        if (state.game_status->current_stage() == 0) {  // 阶段 0 表示未开始，不能展示上一局残留倒计时。
            countdown = 0;  // 未开始阶段强制倒计时为 0。
        }
    }
    const uint32_t gold = state.global_logistics_status.has_value()  // 已收到全局后勤状态时读取剩余经济，否则按 0。
                                  ? state.global_logistics_status->remaining_economy()  // remaining_economy 是金币数值来源。
                                  : 0;  // 无后勤消息时显示 0，而不是留空或读取空值。

    char clock_text[16];  // 倒计时文本缓冲区，最多容纳时钟格式和结尾空字符。
    RoboGo::ui::FormatClockTo(clock_text, countdown);  // 将秒数格式化为 mm:ss 一类时钟文本。
    const std::string stage_text = ResolveStageText(state);  // 解析阶段、暂停和胜负的完整文案。
    const std::string red_text = std::to_string(red_score);  // 红方比分转成可绘制字符串。
    const std::string blue_text = std::to_string(blue_score);  // 蓝方比分转成可绘制字符串。
    const std::string gold_text = std::to_string(gold);  // 金币转成可绘制字符串。

    // 五段的横向边界：52 / 142 / 52 / 92 / 132（合计 470）。
    const float seg1 = left + 52.0f * s;  // 第 1 段红方比分宽 52px，这里得到其右边界。
    const float seg2 = seg1 + 142.0f * s;  // 第 2 段倒计时与阶段宽 142px，这里得到其右边界。
    const float seg3 = seg2 + 52.0f * s;  // 第 3 段蓝方比分宽 52px，这里得到其右边界。
    const float seg4 = seg3 + 92.0f * s;  // 第 4 段金币宽 92px，其右侧为自瞄/小陀螺区域。  // 第 3 段蓝方比分宽 52px。
    const auto separator = [&](float x) {  // 定义段间竖线绘制 lambda，x 为分隔线横坐标。
        draw_list->AddLine(ImVec2(x, top + 10.0f * s), ImVec2(x, bottom - 10.0f * s), colors.border, 1.0f);  // 竖线上下各内缩 10px，避免顶到胶囊边缘。
    };
    const float middle_y = top + (bar_h - TextSize("0", 20).y) * 0.5f;  // 以 20px 数字的实际字高计算垂直居中的文字顶部。

    // 红方比分
    draw_list->AddCircleFilled(ImVec2(left + 14.0f * s, top + bar_h * 0.5f), 3.0f * s, colors.red);
    AddText(draw_list, ImVec2(left + 25.0f * s, middle_y), colors.text, red_text.c_str(), 20);  // 红方数字从色点右侧起笔，并使用统一垂直中线。
    separator(seg1);  // 红方比分右侧绘制第 1 条分隔线。

    // 倒计时 + 阶段
    AddTextCenteredIn(draw_list, seg1, seg2, top + 7.0f * s, colors.text, clock_text, 21);
    AddTextCenteredIn(draw_list, seg1, seg2, top + 29.0f * s, colors.dim, stage_text.c_str(), 9.5f);  // 阶段名使用较小字号，在第 2 段下部居中。
    separator(seg2);  // 倒计时段右侧绘制第 2 条分隔线。

    // 蓝方比分
    const ImVec2 blue_size = TextSize(blue_text.c_str(), 20);  // 先测量蓝方数字宽度，以便把蓝点放在数字右侧。
    AddText(draw_list, ImVec2(seg2 + 8.0f * s, middle_y), colors.text, blue_text.c_str(), 20);  // 蓝方数字从第 3 段左侧 8px 起笔。
    draw_list->AddCircleFilled(ImVec2(seg2 + 8.0f * s + blue_size.x + 10.0f * s, top + bar_h * 0.5f),  // 蓝点位于数字右侧 10px，并与胶囊垂直中线对齐。
                               3.0f * s, colors.blue);  // 圆点半径 3px，颜色区分蓝方。
    separator(seg3);  // 蓝方比分右侧绘制第 3 条分隔线。

    // 金币
    const float econ_y = top + (bar_h - TextSize(gold_text.c_str(), 15).y - 12.0f * s) * 0.5f;  // 金币数字与下方「金币」标签作为整体垂直居中。
    AddText(draw_list, ImVec2(seg3 + 12.0f * s, econ_y), colors.gold, gold_text.c_str(), 15);  // 金币数值使用金色和 15px 字号。
    AddText(draw_list, ImVec2(seg3 + 12.0f * s, econ_y + 15.0f * s), colors.dim, "金币", 9.5f);  // 金币标签位于数值下方 15px，使用暗灰色。
    separator(seg4);  // 金币段右侧绘制第 4 条分隔线。

    // 自瞄 / 小陀螺
    const float chip_y = top + (bar_h - 25.0f * s) * 0.5f;  // 两个状态 chip 高 25px，在胶囊内垂直居中。
    const float chip_w = 52.0f * s;  // 每个 chip 固定宽 52px。
    const auto draw_chip = [&](float x, const char *label, bool on) {  // 定义 chip 绘制 lambda：x 为左边界，label 为名称，on 为启用态。
        draw_list->AddRectFilled(ImVec2(x, chip_y), ImVec2(x + chip_w, chip_y + 25.0f * s),  // 启用时使用低透明绿色底，关闭时使用普通 chip 底。
                                 on ? WithAlpha(colors.green, 24) : colors.chip, 7.0f * s);  // 圆角 7px，背景色随开关状态变化。
        draw_list->AddRect(ImVec2(x, chip_y), ImVec2(x + chip_w, chip_y + 25.0f * s),  // 启用时绿色描边更明显，关闭时使用普通边框。
                           on ? WithAlpha(colors.green, 70) : colors.border, 7.0f * s, 0.5f);  // 描边宽度固定 0.5px。
        draw_list->AddCircleFilled(ImVec2(x + 9.0f * s, chip_y + 12.5f * s), 2.5f * s,  // 状态圆点距左侧 9px，纵向位于 chip 中线。
                                   on ? colors.green : colors.dim);  // 圆点启用为绿色，关闭为暗灰色。
        const ImVec2 text_size = TextSize(label, 10);  // 测量标签宽度，用于垂直居中。
        AddText(draw_list, ImVec2(x + 16.0f * s, chip_y + (25.0f * s - text_size.y) * 0.5f),  // 标签从圆点右侧 16px 起笔，启用时提高文字对比度。
                on ? colors.text2 : colors.dim, label, 10);  // 以 10px 字号绘制自瞄或小陀螺。
    };
    draw_chip(seg4 + 9.0f * s, "自瞄", state.auto_aim);  // 在第 5 段左侧绘制自瞄状态，数据来自 State::auto_aim。
    draw_chip(seg4 + 9.0f * s + chip_w + 5.0f * s, "小陀螺", state.gyro);  // 自瞄 chip 右侧间隔 5px 绘制小陀螺状态。
}

// 前哨站 / 基地血量，已按我方阵营换算到红/蓝槽位。
// base_health / enemy_base_* 是「己方 / 对方」相对语义，必须按阵营交换；
// outpost_R_* / outpost_B_* 是绝对红/蓝前哨，不能交换。
// 思路：把「相对语义」的协议字段在读取时一次性转成绝对红蓝，后续绘制不再判断阵营。
struct BuildingHealth {
    uint32_t red_outpost = 0;  // 绝对红方前哨血量，缺省 0。
    uint32_t red_base = 0;  // 绝对红方基地血量，缺省 0。
    uint32_t blue_outpost = 0;  // 绝对蓝方前哨血量，缺省 0。
    uint32_t blue_base = 0;  // 绝对蓝方基地血量，缺省 0。
};

/**
 * @brief 从 GlobalUnitStatus 读出四个建筑血量并按己方阵营归位。
 * @param we_are_red 由 team_util::WeAreRed(state) 得到。
 * @note 思路：base_health / enemy_base_health 是「己方/对方」相对语义，必须按 we_are_red 交换；outpost_r_health / outpost_b_health
 *        是绝对红蓝前哨，直接取值即可。缺少 GlobalUnitStatus 或 RobotStaticStatus 时返回全 0（界面显示 0 而不崩）。
 * @return BuildingHealth 值类型。
 */
BuildingHealth ReadBuildingHealth(const State &state, bool we_are_red) {
    BuildingHealth health;  // 先创建全 0 结果；缺数据时直接返回它。
    if (!state.global_unit_status.has_value() || !state.robot_static_status.has_value()) {  // 建筑血量同时依赖全局单位状态和机器静止状态中的阵营信息。
        return health;  // 任一可选状态缺失都返回全 0，避免解引用空 optional。
    }
    const GlobalUnitStatus &unit = *state.global_unit_status;  // 取得全局单位状态引用。
    if (we_are_red) {  // 红方视角下，己方基地字段就是红方基地。
        health.red_base = unit.base_health();  // 己方基地直接写入红方槽位。
        health.blue_base = unit.enemy_base_health();  // 敌方基地写入蓝方槽位。
    } else {  // 蓝方视角下，己方与敌方语义需要交换到绝对颜色。
        health.red_base = unit.enemy_base_health();  // 敌方基地实际是红方基地。
        health.blue_base = unit.base_health();  // 己方基地实际是蓝方基地。
    }
    health.red_outpost = unit.outpost_r_health();  // 前哨字段本身按绝对红蓝命名，因此不随阵营交换。
    health.blue_outpost = unit.outpost_b_health();  // 直接保存蓝方前哨血量。
    return health;  // 返回已归位的四个建筑血量。
}

// 一侧队伍条：队头 + 基地/前哨两行 + 2×2 大数值单位块。
// mirror=true 时整体镜像（右侧蓝方：队头靠右、建筑标签靠右、数值靠左）。
// 思路：mirror=true 为右侧蓝方做整体镜像；单位块遍历 kHudRobotIds(1/3/4/7)，
//       从 robots[id-1] 取血量。本车用红色描边+顶部亮线，阵亡弱化，低血(<40%)琥珀，
//       底部细血条按 RatioOf 填充。存活计数同样用 health>0 判定。
// 参数：left/top/width —— 该栏矩形；self_id/we_are_red —— 本车编号与己方阵营。
void DrawTeamBlock(const State &state, const BuildingHealth &health, ImDrawList *draw_list,
                   const Colors &colors, float left, float top, float width,  // red_side 决定读取红方还是蓝方机器人和建筑。
                   bool red_side, bool mirror, int self_id, bool we_are_red) {  // self_id/we_are_red 用于识别本车，mirror 控制左右镜像。
    const float s = ImGui::GetScale();  // 本栏单独读取缩放，保证所有尺寸使用同一 DPI 系数。
    const ImU32 team_color = red_side ? colors.red : colors.blue;  // 按红/蓝方选择队伍色。
    const RobotStatus *robots = red_side ? state.red_robots : state.blue_robots;  // 选择对应阵营的机器人固定长度数组，下标为机器人编号减 1。
    const char *team_name = red_side ? "红方" : "蓝方";  // 队伍标题用于队头显示。

    int alive_count = 0;  // 存活计数从 0 开始，只统计定稿展示的四台机器人。
    for (int id : kHudRobotIds) {  // 遍历 1/3/4/7 四个有血量的机器人编号。
        if (robots[id - 1].health > 0) {  // health>0 视为存活；未收到数据时默认 0，不会误计。
            ++alive_count;  // 该编号存活时计数加一。
        }
    }
    char alive_text[32];  // 存活文本缓冲区。
    std::snprintf(alive_text, sizeof(alive_text), "%d / 4 存活", alive_count);  // 生成「n / 4 存活」文案。

    // 队头
    const float head_h = 18.0f * s;
    const ImVec2 name_size = TextSize(team_name, 11);  // 测量队名宽度，供镜像和垂直居中使用。
    if (!mirror) {  // 左侧红方不镜像：色块和队名在左，存活数右对齐。
        draw_list->AddRectFilled(ImVec2(left, top + 7.0f * s), ImVec2(left + 6.0f * s, top + 13.0f * s),  // 绘制队头左侧 6px 宽的阵营色条。
                                 team_color, 2.0f * s);  // 色条纵向位于头部区域中线上。
        AddText(draw_list, ImVec2(left + 13.0f * s, top + (head_h - name_size.y) * 0.5f),  // 队名放在色条右侧 13px，并按字高垂直居中。
                colors.text2, team_name, 11);  // 以 11px 主文字色绘制红方队名。
        AddTextRightAligned(draw_list, left + width, top + 2.0f * s, colors.dim, alive_text, 10);  // 存活数与栏右边界对齐，并略向下偏移 2px。
    } else {  // 右侧蓝方镜像：存活数在左，队名和色块在右。
        AddText(draw_list, ImVec2(left, top + 2.0f * s), colors.dim, alive_text, 10);  // 镜像侧存活数从栏左边界起笔。
        const float dot_x = left + width - 6.0f * s;  // 右侧色块的左边界为栏右边界减 6px。
        draw_list->AddRectFilled(ImVec2(dot_x, top + 7.0f * s), ImVec2(dot_x + 6.0f * s, top + 13.0f * s),  // 绘制与左侧等大的阵营色条。
                                 team_color, 2.0f * s);  // 色条位置与左侧对称。
        AddTextRightAligned(draw_list, dot_x - 7.0f * s, top + (head_h - name_size.y) * 0.5f,  // 队名右对齐到色块左侧 7px，并保持相同纵向位置。
                            colors.text2, team_name, 11);  // 绘制蓝方队名。
    }

    // 基地 / 前哨：细条 + 数值，镜像侧左右对调。
    const float row_h = 22.0f * s;
    const float rows_top = top + head_h + 8.0f * s;  // 每条建筑行高 22px。
    const auto draw_building_row = [&](float y, const char *label, uint32_t value, uint32_t max_value) {  // 定义建筑行 lambda：y 为顶部，label 为名称，value/max_value 决定数值和比例。
        const float label_w = 30.0f * s;  // 名称列固定宽 30px。
        const float val_w = 48.0f * s;  // 数值列固定宽 48px。
        const float gap = 9.0f * s;  // 名称、血条、数值之间保留 9px 间隔。
        float label_x;  // 名称横坐标稍后按是否镜像计算。
        float val_x;  // 数值横坐标稍后按是否镜像计算。
        float bar_left;  // 血条左端横坐标稍后计算。
        float bar_right;  // 血条右端横坐标稍后计算。
        if (!mirror) {  // 非镜像侧名称在左、数值在右，血条填满中间。
            label_x = left;  // 名称列从栏左边界开始。
            val_x = left + width - val_w;  // 数值列贴齐栏右边界。
            bar_left = left + label_w + gap;  // 血条从名称列加间隔后开始。
            bar_right = left + width - val_w - gap;  // 血条到数值列前的间隔处结束。
        } else {  // 镜像侧数值在左、名称在右，血条仍位于中间。
            label_x = left + width - label_w;  // 名称列贴齐栏右边界。
            val_x = left;  // 数值列从栏左边界开始。
            bar_left = left + val_w + gap;  // 血条从左侧数值列加间隔后开始。
            bar_right = left + width - label_w - gap;  // 血条到右侧名称列前的间隔处结束。
        }
        const ImVec2 label_size = TextSize(label, 11);  // 测量名称实际尺寸以在固定列内居中。
        AddText(draw_list, ImVec2(label_x + (label_w - label_size.x) * 0.5f, y + (row_h - label_size.y) * 0.5f),  // 名称在名称列内水平居中、在行内垂直居中。
                colors.text2, label, 11);  // 绘制 11px 建筑名称。

        char value_text[32];  // 建筑数值文本缓冲区。
        std::snprintf(value_text, sizeof(value_text), "%u", value);  // 使用无符号格式写入当前血量。
        const ImVec2 value_size = TextSize(value_text, 13);  // 测量数值尺寸以在数值列内居中。
        AddText(draw_list, ImVec2(val_x + (val_w - value_size.x) * 0.5f, y + (row_h - value_size.y) * 0.5f),  // 数值在固定数值列内水平和垂直居中。
                colors.text2, value_text, 13);  // 以 13px 绘制当前血量。

        const float bar_y = y + (row_h - 3.0f * s) * 0.5f;  // 3px 高血条在行内垂直居中。
        draw_list->AddRectFilled(ImVec2(bar_left, bar_y), ImVec2(bar_right, bar_y + 3.0f * s),  // 先绘制整条暗色轨道，圆角 2px。
                                 colors.slot, 2.0f * s);  // 轨道左右边界由镜像布局计算得到。
        const float ratio = RoboGo::ui::RatioOf(value, max_value);  // 将当前值/上限换算为 0~1 的比例，并处理非法上限。
        if (ratio > 0.0f) {  // 比例大于 0 才绘制填充，避免空血条产生多余图元。
            if (red_side) {  // 红方血条从左向右填充。
                draw_list->AddRectFilled(ImVec2(bar_left, bar_y),  // 填充右端 = 左端 + 可用长度×比例。
                                         ImVec2(bar_left + (bar_right - bar_left) * ratio, bar_y + 3.0f * s),  // 绘制红方当前血量覆盖层。
                                         team_color, 2.0f * s);  // 填充使用队伍色和相同圆角。
            } else {  // 蓝方血条从右向左填充，保持镜像视觉。
                draw_list->AddRectFilled(ImVec2(bar_right - (bar_right - bar_left) * ratio, bar_y),  // 填充左端 = 右端 - 可用长度×比例。
                                         ImVec2(bar_right, bar_y + 3.0f * s),  // 绘制到固定右端，使血量减少时左缘向右收缩。
                                         team_color, 2.0f * s);  // 蓝方填充同样使用队伍色。
            }
        }  // 结束比例判断，空血只保留暗色轨道。
    };
    draw_building_row(rows_top, "基地", red_side ? health.red_base : health.blue_base, kBaseMaxHealth);  // 第一行绘制基地，按阵营选择绝对血量并使用 10000 上限。
    draw_building_row(rows_top + row_h, "前哨", red_side ? health.red_outpost : health.blue_outpost,  // 第二行绘制前哨，使用 1000 上限。
                      kOutpostMaxHealth);  // 前哨行位于基地行下方一个 row_h。

    const float divider_y = rows_top + 2.0f * row_h + 9.0f * s;  // 两条建筑行下方 9px 处放置分隔线。
    draw_list->AddLine(ImVec2(left, divider_y), ImVec2(left + width, divider_y), colors.border, 1.0f);  // 分隔线横跨整个队伍栏，颜色使用低对比边框。

    // 2×2 单位块：形状 = 单位身份，描边 = 阵营，顶部亮线 = 本车，琥珀 = 低血，弱化 = 阵亡。
    const float grid_top = divider_y + 9.0f * s;  // 分隔线下方 9px 开始 2×2 单位网格。
    const float gap = 8.0f * s;  // 单位块之间的横纵间距均为 8px。
    const float block_w = (width - gap) * 0.5f;  // 两列等宽，先从总宽中扣除一个间距再平分。
    const float block_h = 52.0f * s;  // 每个单位块固定高 52px。
    for (size_t i = 0; i < kHudRobotIds.size(); ++i) {  // 按固定编号顺序遍历四个单位。
        const int id = kHudRobotIds[i];  // 取出当前机器人的协议编号。
        const RobotStatus &robot = robots[id - 1];  // 编号 1 对应数组下标 0，取得该方机器人状态。
        const float bx = left + static_cast<float>(i % 2) * (block_w + gap);  // i%2 得到列号，计算块左边界。
        const float by = grid_top + static_cast<float>(i / 2) * (block_h + gap);  // i/2 得到行号，计算块顶部坐标。
        const bool mine = (red_side == we_are_red) && (id == self_id);  // 阵营与本车阵营相同且编号一致时，才标记为本车。
        const bool dead = robot.max_health == 0 || robot.health == 0;  // 最大血量为 0 或当前血量为 0 都按阵亡/无数据处理。
        const float ratio = RoboGo::ui::RatioOf(robot.health, robot.max_health);  // 计算当前生命比例，供低血和底部血条使用。
        const bool low = !dead && ratio < 0.4f;  // 非阵亡且血量低于 40% 时进入低血琥珀色状态。

        ImU32 background = colors.chip;  // 默认背景为普通 chip 色。
        ImU32 border = colors.border;  // 默认描边为低对比边框色。
        if (mine) {  // 本车使用独立的暗红背景和红色描边。
            background = IM_COL32(45, 22, 26, 140);  // 本车背景为固定半透明暗红。
            border = WithAlpha(colors.red, 130);  // 本车描边使用带 130 alpha 的队伍红。
        }
        if (dead) {  // 阵亡状态进一步压暗背景。
            background = WithAlpha(0xFFFFFFFFu, 5);  // 阵亡背景叠一层低透明白，避免与存活本车样式混淆。
        }
        draw_list->AddRectFilled(ImVec2(bx, by), ImVec2(bx + block_w, by + block_h), background, 9.0f * s);  // 绘制单位块圆角背景。
        draw_list->AddRect(ImVec2(bx, by), ImVec2(bx + block_w, by + block_h), border, 9.0f * s, 0.5f);  // 绘制单位块 0.5px 描边。
        if (mine) {  // 本车额外绘制顶部亮线。
            draw_list->AddRectFilled(ImVec2(bx + 10.0f * s, by - 1.0f * s),  // 亮线左右各内缩 10px，并略微越过块顶 1px。
                                     ImVec2(bx + block_w - 10.0f * s, by + 1.0f * s), colors.red, 2.0f * s);  // 亮线高约 2px，使用红色圆角。
        }

        // 编号（很淡的角标）+ 兵种名（主标签）：一眼能认出是哪台，也不丢协议编号。
        char id_text[8];
        std::snprintf(id_text, sizeof(id_text), "%d", id);  // 编号角标文本缓冲区。
        const ImVec2 id_size = TextSize(id_text, 9.5f);  // 将机器人编号转成十进制文本。
        AddText(draw_list, ImVec2(bx + 10.0f * s, by + 7.0f * s),  // 测量编号宽度，以便在其后排列兵种名。
                WithAlpha(colors.dim, 170), id_text, 9.5f);  // 编号放在块内左上区域，并降低透明度。
        AddText(draw_list, ImVec2(bx + 10.0f * s + id_size.x + 5.0f * s, by + 6.0f * s),  // 编号使用 9.5px 暗灰色。
                dead ? WithAlpha(colors.dim, 140) : colors.text2, kHudRobotLabels[i], 10.5f);  // 兵种名排在编号右侧 5px；阵亡时进一步弱化。

        char hp_text[24];  // 血量或阵亡文案缓冲区。
        if (dead) {  // 阵亡/无数据时不显示协议血量数字。
            std::snprintf(hp_text, sizeof(hp_text), "阵亡");  // 写入「阵亡」。
        } else {  // 存活时显示当前血量。
            std::snprintf(hp_text, sizeof(hp_text), "%u", robot.health);  // 以无符号整数格式写入 health。
        }
        const float hp_font = dead ? 12.0f : 17.0f;  // 阵亡使用较小字号，存活使用 17px 大数字。
        const ImU32 hp_color = dead ? WithAlpha(colors.dim, 150)  // 阵亡文字暗化；低血使用琥珀色，其余使用主文字色。
                                    : (low ? colors.amber : colors.text);  // 完成血量颜色三元表达式。
        AddTextRightAligned(draw_list, bx + block_w - 10.0f * s, by + 5.0f * s, hp_color, hp_text, hp_font);  // 血量/阵亡文案右对齐到块内右侧 10px。

        const float track_left = bx + 10.0f * s;  // 底部血条左端内缩 10px。
        const float track_right = bx + block_w - 10.0f * s;  // 底部血条右端内缩 10px。
        const float track_y = by + block_h - 10.0f * s;  // 血条位于块底上方 10px。
        draw_list->AddRectFilled(ImVec2(track_left, track_y), ImVec2(track_right, track_y + 3.0f * s),  // 绘制 3px 高的暗色血量轨道。
                                 colors.slot, 2.0f * s);  // 轨道使用 slot 色和 2px 圆角。
        if (!dead && ratio > 0.0f) {  // 仅存活且比例大于 0 时绘制当前血量。
            draw_list->AddRectFilled(ImVec2(track_left, track_y),  // 从左端开始绘制，长度按生命比例计算。
                                     ImVec2(track_left + (track_right - track_left) * ratio, track_y + 3.0f * s),  // 低血用琥珀色，否则使用队伍色。
                                     low ? colors.amber : team_color, 2.0f * s);  // 填充保持与轨道一致的高度和圆角。
        }
    }
}

}  // namespace

/**
 * @brief 绘制主 HUD 顶部区（状态胶囊 + 左右队伍条）。
 * @param state 只读全局状态。
 * @note 思路：整窗覆盖全视口但不接收输入，所有元素按定稿的绝对坐标自绘，避免与下方日志/本车卡抢布局。
 * @note 思路：开一个覆盖全视口且带 NoInputs 的透明窗口，全部用 ImDrawList 按绝对坐标自绘，不与下方日志面板/本车卡抢布局与交互；队伍条与胶囊同为 top=18*s，
 *        视觉上连成一条带。
 */
void ShowHeaderPanel(const State &state) {
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration  // 窗口标志：禁止导航、装饰、输入、移动、背景和布局保存。
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove  // NoInputs 让顶部覆盖层不抢占下方面板交互。
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;  // 所有标志按位或后传给 Begin。
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;  // 主视口尺寸决定覆盖窗口和两侧队伍条位置。
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);  // 覆盖窗口固定从视口左上角开始。
    ImGui::SetNextWindowSize(viewport_size, ImGuiCond_Always);  // 窗口尺寸始终等于主视口，形成全视口绘制层。
    if (!ImGui::Begin("HeaderWindow", nullptr, window_flags)) {  // Begin 失败（例如被裁剪）时不继续取窗口绘制资源。
        ImGui::End();  // 即使 Begin 返回 false 也必须配对 End。
        return;  // 提前结束本帧顶部绘制。
    }

    ImDrawList *draw_list = ImGui::GetWindowDrawList();  // 取得当前窗口的 ImDrawList，所有图形均为立即模式绘制。
    const float s = ImGui::GetScale();  // 读取 DPI 缩放，供两侧布局使用。
    const Colors colors = MakeHudColors();  // 构造本帧统一 HUD 色板。
    const bool we_are_red = RoboGo::app::team_util::WeAreRed(state);  // 从机器人静态状态和阵营配置判断当前是否红方。
    const int self_id = state.robot_static_status.has_value()  // 本车编号取静态状态 robot_id 的末两位；无数据时为 0。
                                ? static_cast<int>(state.robot_static_status->robot_id() % 100)  // 对 robot_id 模 100 后转 int，与队伍数组编号一致。
                                : 0;  // 缺少静态状态时使用 0，确保没有单位被误认为本车。
    const BuildingHealth health = ReadBuildingHealth(state, we_are_red);  // 预先把相对己方/敌方建筑血量换算为绝对红蓝。

    DrawTopBar(state, draw_list, viewport_size, colors);  // 先绘制居中的比分、阶段、金币与状态胶囊。

    const float side = 24.0f * s;  // 左右队伍栏距视口边缘 24px。
    const float team_w = 300.0f * s;  // 每侧队伍栏设计宽度 300px。
    // 用户评审：左右上角原本空了一整条，把队伍条提到与顶部胶囊齐平，
    // 队头 + 基地/前哨正好填满胶囊两侧，视觉上形成一条完整信息带。
    const float team_top = 18.0f * s;  // 队伍栏顶部与胶囊同为 18px。
    DrawTeamBlock(state, health, draw_list, colors, side, team_top, team_w,  // 左侧绘制红方队伍栏，不镜像。
                  true, false, self_id, we_are_red);  // 传入左侧坐标、宽度、本车编号和阵营信息。
    DrawTeamBlock(state, health, draw_list, colors, viewport_size.x - side - team_w, team_top, team_w,  // 右侧蓝方栏的左边界为视口宽度减边距和栏宽。
                  false, true, self_id, we_are_red);  // mirror=true 使蓝方栏整体左右镜像。

    ImGui::End();  // 结束全视口覆盖窗口，与 Begin 严格配对。
}
