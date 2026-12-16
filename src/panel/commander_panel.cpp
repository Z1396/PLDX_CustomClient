// commander_panel.cpp：指挥手全屏综合指挥台的总装入口。
//
// 布局：一条全宽顶栏 + 左/中/右三栏。左栏为我方阵容、建筑/资源和现场画面；
// 中栏为保持场地比例的战术地图，以及 KPI、事件流、关键机制；右栏为敌方阵容、
// 镜像建筑和哨兵/飞镖/空中指令。所有矩形由 ComputeLayout 按视口与 DPI 统一计算。
// 数据流：State 是主线程每帧刷新的只读快照；纹理句柄由平台层提供；本文件只组装
// 各 Draw*，顶栏读取 MQTT 连接状态，指令由子模块经 CommandActions 等既有入口发送。
// 交互不变量：本文件不写回 State、不持有纹理、不保存跨帧比赛状态；返回按钮按
// 指挥手/普通身份区别处理；地图点击坐标换算和发送条件在 commander_panel_map.cpp。
//
// 拆分模块职责：
// · commander_panel_layout.*   —— 三栏布局计算、共享绘制原语、建筑数据投影；
// · commander_panel_left.cpp   —— 我方阵容 / 建筑（含资源摘要） / 现场画面；
// · commander_panel_center.cpp —— KPI / 事件流（最近 5 条） / 关键机制（4 项，含能量机关激活）；
// · commander_panel_right.cpp  —— 敌方阵容 / 建筑 / 指挥指令页签；
// · commander_panel_map.cpp    —— 战术地图；
// · commander_panel_tabs.cpp   —— 哨兵 / 飞镖 / 空中页签；
// · commander_panel_controls.* —— 按钮、徽标、模式主题。
//
// 视觉与数据约定：
// · 全部走 ImDrawList 直接绘制，设计稿常量以 1280×800 为基准并乘 ImGui::GetScale()；
// · 数据缺失时显示「未知 / 等待数据」而非臆造数值，optional 先 has_value() 再解引用；
// · 阵营统一走 team_util；base_health / enemy_base_* 是相对语义，
//   outpost_r_* / outpost_b_* 是绝对红蓝，不能交换。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImGui 窗口、控件、样式和绘图接口。
#include "imgui.h"
// ImGui 内部辅助：本文件使用其字体/文本等实现相关能力。
#include "imgui_internal.h"
// GameStatus 等 protobuf 生成类型的完整定义。
#include <messages.pb.h>
// [/pch-split]
// 本文件对应的对外接口。
#include "commander_panel.hpp"
// 按钮、颜色转换和页签主题。
#include "commander_panel_controls.hpp"
// 内部共享结构、常量和子模块声明。
#include "commander_panel_internal.hpp"
// Layout、At、Card 等布局与绘制原语。
#include "commander_panel_layout.hpp"
// 指挥手角色查询、退出指挥台和角色清理。
#include "keyboard_mouse_state_manager.hpp"
// SPDLOG_INFO：记录指挥手退出登录时的 client_id。
#include "logging/logging.hpp"
// 统一主题颜色。
#include "ui/theme.hpp"
// HUD 文本和色板辅助。
#include "ui/hud_primitives.hpp"
// FormatClockTo / 居中文本。
#include "ui/format_utils.hpp"
// 阶段码 -> 中文（唯一来源）。
#include "app/match_display.hpp"
// WeAreRed：判断己方阵营。
#include "app/team_util.hpp"

// std::max/min/clamp：地图与下方区域的尺寸预算。
#include <algorithm>
// std::snprintf：身份、比分、经济等固定缓冲区格式化。
#include <cstdio>
// std::string：比分转文本。
#include <string>

// 以下 using 只简化本文件调用，不改变符号或链接关系。
using RoboGo::app::match_display::StageName;
// 简化本文件内 WeAreRed 的引用。
using RoboGo::app::team_util::WeAreRed;
// 简化本文件内 At 的引用。
using RoboGo::panel::detail::At;
// 简化本文件内 ButtonKind 的引用。
using RoboGo::panel::detail::ButtonKind;
// 简化本文件内 Card 的引用。
using RoboGo::panel::detail::Card;
// 简化本文件内 Col 的引用。
using RoboGo::panel::detail::Col;
// 简化本文件内 ComputeLayout 的引用。
using RoboGo::panel::detail::ComputeLayout;
// 简化本文件内 DeckButton 的引用。
using RoboGo::panel::detail::DeckButton;
// 简化本文件内 DrawEvents 的引用。
using RoboGo::panel::detail::DrawEvents;
// 简化本文件内 DrawKpi 的引用。
using RoboGo::panel::detail::DrawKpi;
// 简化本文件内 DrawLeftColumn 的引用。
using RoboGo::panel::detail::DrawLeftColumn;
// 简化本文件内 DrawMechanisms 的引用。
using RoboGo::panel::detail::DrawMechanisms;
// 简化本文件内 DrawRightColumn 的引用。
using RoboGo::panel::detail::DrawRightColumn;
// 简化本文件内 kBg 的引用。
using RoboGo::panel::detail::kBg;
// 简化本文件内 kMapHeightDm 的引用。
using RoboGo::panel::detail::kMapHeightDm;
// 简化本文件内 kMapWidthDm 的引用。
using RoboGo::panel::detail::kMapWidthDm;
// 简化本文件内 Layout 的引用。
using RoboGo::panel::detail::Layout;
// 简化本文件内 ShowTacticalMap 的引用。
using RoboGo::panel::detail::ShowTacticalMap;

// 本文件内部辅助函数与常量使用匿名命名空间。
namespace {

// HUD 命名空间别名，用于统一色板类型和文本函数。
namespace hud = RoboGo::ui::hud;
// WithAlpha：生成半透明背景和扫描线颜色。
using RoboGo::ui::WithAlpha;

// HUD 文本绘制、居中、色板和尺寸测量。
using hud::AddText;
// 简化本文件内 AddTextCenteredIn 的引用。
using hud::AddTextCenteredIn;
// 简化本文件内 Colors 的引用。
using hud::Colors;
// 简化本文件内 TextSize 的引用。
using hud::TextSize;

// 背景极淡扫描线：白色 alpha=2，仅增加纹理感，不承载状态含义。
constexpr ImU32 kScanLine = WithAlpha(0xFFFFFFFFu, 2);

/**
 * @brief 取本文件使用的统一色板。
 * @return HUD 全局颜色快照。
 * @note 直接复用 hud_primitives.hpp 的 MakeColors()，保证指挥台与主 HUD 配色同源。
 */
Colors MakeColors() {
    // 每帧取一次，便于主题切换后整屏同步。
    return hud::MakeColors();
}

/**
 * @brief 画贯穿全宽的顶栏：身份、比分/阶段、经济、链路状态和返回。
 * @param state 比赛状态、经济、雷达与本车静态编号。
 * @param mqtt_client 读取连接状态；指挥手返回时清空 client_id。
 * @param video_ready 图传是否就绪。
 * @param layout 提供顶栏宽度和视口边距。
 * @param dl 当前窗口绘制列表。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 比分、局数、倒计时和阶段在 GameStatus 缺失时使用 0/等待数据；
 *       雷达状态仅表示是否收到 RadarInfoToClient，未收到时用中性灰而非故障红。
 */
void DrawTopBar(const State &state, RoboGo::io::MqttClient &mqtt_client,
                // 参数续行：图传就绪标记、布局、绘制列表。
                const bool video_ready, const Layout &layout, ImDrawList *dl,
                // 参数续行：配色与缩放比例。
                const Colors &c, float s) {
    // 顶栏左上角：左右使用 layout.pad，顶部使用布局计算后的 top_y。
    const ImVec2 p = At(layout, layout.pad, layout.top_y);
    // 顶栏右下角：宽度为视口宽减两个 pad，高度使用 top_h。
    const ImVec2 q(p.x + layout.size.x - 2.0f * layout.pad, p.y + layout.top_h);
    // 画顶栏卡片，圆角 13*s，填充使用 c.surface。
    Card(dl, p, q, c, 13.0f * s, c.surface);

    // ---------------- 左侧身份区 ----------------
    // 红色徽标左缘相对卡片左内边距 14*s。
    const float badge_x = p.x + 14.0f * s;
    // 画 20*s 见方的身份徽标底板，Y 方向居中于 48*s 顶栏。
    dl->AddRectFilled(ImVec2(badge_x, p.y + 14.0f * s), ImVec2(badge_x + 20.0f * s, p.y + 34.0f * s),
                      // 参数续行：阵营红色与线宽。
                      c.red, 5.0f * s);
    // 徽标内部画一个浅色小方块，作为指挥台图形标记。
    dl->AddRectFilled(ImVec2(badge_x + 6.5f * s, p.y + 20.5f * s),
                      // 参数续行：徽章位置、颜色与线宽。
                      ImVec2(badge_x + 13.5f * s, p.y + 27.5f * s), WithAlpha(0xFFFFFFFFu, 235), 1.0f * s);
    // 徽标右侧第一行显示固定标题。
    AddText(dl, ImVec2(badge_x + 29.0f * s, p.y + 9.0f * s), c.text, "综合指挥台", 12);
    // 当前局数；GameStatus 未到达时为 0。
    const uint32_t round = state.game_status.has_value() ? state.game_status->current_round() : 0;
    // 总局数；GameStatus 未到达时为 0。
    const uint32_t total_rounds = state.game_status.has_value() ? state.game_status->total_rounds() : 0;
    // 本车机器人编号；静态状态缺失时为 0，不能据此显示具体 ID。
    const uint32_t self_robot_id = state.robot_static_status.has_value() ? state.robot_static_status->robot_id() : 0;
    // 身份主文本缓冲区。
    char identity[64];
    // 指挥手角色优先于机器人 ID，因为指挥手可能没有本车编号。
    if (is_commander_role()) {
        // 明确显示当前为指挥手。
        std::snprintf(identity, sizeof(identity), "指挥手");
    // 非指挥手但有有效机器人编号时显示 ID。
    } else if (self_robot_id != 0) {
        // %u 对应 uint32_t 的无符号显示。
        std::snprintf(identity, sizeof(identity), "ID %u", self_robot_id);
    // 既不是指挥手也没有本车编号时显示未知。
    } else {
        // 身份缺失时显示占位文本。
        std::snprintf(identity, sizeof(identity), "未知身份");
    }
    // 第二行副标题缓冲区。
    char subtitle[96];
    // 组合身份、红蓝阵营和当前/总局数；WeAreRed 内部处理阵营未知时的既有默认逻辑。
    std::snprintf(subtitle, sizeof(subtitle), "%s · %s · 第 %u/%u 局", identity,
                  // 参数续行：红/蓝方名称与回合数。
                  WeAreRed(state) ? "红方" : "蓝方", round, total_rounds);
    // 副标题放在标题下方，使用弱化色。
    AddText(dl, ImVec2(badge_x + 29.0f * s, p.y + 27.0f * s), c.dim, subtitle, 10.5f);

    // ---------------- 中央比分、时钟与阶段 ----------------
    // 红方比分；消息缺失时为 0，仅作占位。
    const uint32_t red_score = state.game_status.has_value() ? state.game_status->red_score() : 0;
    // 蓝方比分。
    const uint32_t blue_score = state.game_status.has_value() ? state.game_status->blue_score() : 0;
    // 阶段倒计时秒数；缺失时为 0。
    const int32_t countdown = state.game_status.has_value() ? state.game_status->stage_countdown_sec() : 0;
    // 阶段中文名；缺失时明确显示“等待数据”。
    const char *stage = state.game_status.has_value() ? StageName(state.game_status->current_stage()) : "等待数据";
    // 时钟文本缓冲区，由统一格式化函数生成。
    char clock[16];
    // 将秒数格式化为时钟字符串。
    RoboGo::ui::FormatClockTo(clock, countdown);
    // 顶栏水平中心，作为中央时钟区的对称中心。
    const float cx = p.x + (q.x - p.x) * 0.5f;
    // 中央时钟预留宽度，两条分隔线据此定位。
    const float clock_w = 108.0f * s;
    // 分隔线绘制闭包：在给定 X 处画顶栏内部的竖线。
    const auto sep = [&](float x) {
        // 上下各缩进 10*s，避免竖线与卡片边缘相连。
        dl->AddLine(ImVec2(x, p.y + 10.0f * s), ImVec2(x, q.y - 10.0f * s), c.border, 1.0f);
    };
    // 左分隔线位于时钟区左缘再向外 58*s，给红方比分留空间。
    const float left_sep = cx - clock_w * 0.5f - 58.0f * s;
    // 右分隔线与左分隔线关于中心对称。
    const float right_sep = cx + clock_w * 0.5f + 58.0f * s;
    // 画左侧分隔线。
    sep(left_sep);
    // 画右侧分隔线。
    sep(right_sep);

    // 红方队色圆点位于左分隔线左侧。
    dl->AddCircleFilled(ImVec2(left_sep - 30.0f * s, p.y + 24.0f * s), 3.0f * s, c.red);
    // 红方比分转 std::string，便于 AddText 取 c_str。
    const std::string red_text = std::to_string(red_score);
    // 红方数字放在圆点右侧。
    AddText(dl, ImVec2(left_sep - 22.0f * s, p.y + 12.0f * s), c.text, red_text.c_str(), 19);
    // 时钟在 clock_w 宽度内水平居中，Y 位于顶栏上半部。
    AddTextCenteredIn(dl, cx - clock_w * 0.5f, cx + clock_w * 0.5f, p.y + 7.0f * s, c.text, clock, 20);
    // 阶段名在同一宽度内居中，放在时钟下方。
    AddTextCenteredIn(dl, cx - clock_w * 0.5f, cx + clock_w * 0.5f, p.y + 30.0f * s, c.dim, stage, 10.5f);
    // 蓝方比分转字符串。
    const std::string blue_text = std::to_string(blue_score);
    // 蓝方数字放在右分隔线右侧。
    AddText(dl, ImVec2(right_sep + 14.0f * s, p.y + 12.0f * s), c.text, blue_text.c_str(), 19);
    // 蓝方队色圆点位于比分右侧。
    dl->AddCircleFilled(ImVec2(right_sep + 44.0f * s, p.y + 24.0f * s), 3.0f * s, c.blue);

    // ---------------- 右侧经济、链路三态与返回 ----------------
    // 剩余经济来自 GlobalLogisticsStatus；未收到时显示 0 占位。
    const uint32_t gold = state.global_logistics_status.has_value()
                                  // 三元续行：剩余经济为 0 时的兜底。
                                  ? state.global_logistics_status->remaining_economy() : 0;
    // 经济数值文本缓冲区。
    char gold_text[24];
    // 格式化剩余经济。
    std::snprintf(gold_text, sizeof(gold_text), "%u", gold);
    // 返回按钮固定设计宽度 56*s。
    const float return_w = 56.0f * s;
    // 返回按钮右缘距顶栏右边 14*s。
    const float return_x = q.x - 14.0f * s - return_w;

    // 只有 MQTT 状态为 Connected 才视为链路正常。
    const bool connected = mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected;
    // 雷达“已同步”仅表示 radar_info_to_client optional 有值，不判断内容是否新鲜。
    const bool radar_synced = state.radar_info_to_client.has_value();
    // muted=true 的项在未就绪时用中性灰（雷达只是“还没收到”，不是故障）。
    struct LinkIndicator {
        // 状态短标签。
        const char *label;
        // 是否正常/已收到。
        bool ok;
        // 异常时是否使用中性灰而非红色。
        bool muted;
    };
    // 三个顶栏状态项：MQTT、图传、雷达。
    const LinkIndicator indicators[3] = {
            // 顶部状态指示：MQTT 连接状态。
            {"MQTT", connected, false},
            // 顶部状态指示：图传就绪状态。
            {"图传", video_ready, false},
            // 顶部状态指示：雷达同步状态。
            {"雷达", radar_synced, true},
    };
    // 相邻状态项之间的间距。
    const float indicator_gap = 10.0f * s;
    // 先累加总宽，再整体右对齐到返回按钮左侧。
    float indicators_w = 0.0f;
    // 遍历三个状态项测量宽度。
    for (const auto &indicator : indicators) {
        // 每项由圆点及左间距 6*s、文本宽和项间距组成。
        indicators_w += 6.0f * s + TextSize(indicator.label, 10.5f).x + indicator_gap;
    }
    // 最后一项后面不需要额外 gap，减去一次得到真实总宽。
    indicators_w -= indicator_gap;
    // 状态区右缘距返回按钮 16*s，因此起点再减总宽。
    const float indicators_start_x = return_x - 16.0f * s - indicators_w;
    // 当前绘制 X，从状态区起点开始逐项右移。
    float indicator_x = indicators_start_x;
    // 所有状态圆点使用同一中心线 Y。
    const float indicator_dot_y = p.y + 24.0f * s;
    // 逐项画圆点和标签。
    for (const auto &indicator : indicators) {
        // 正常绿色；异常时 muted 用灰，否则用红。
        const ImU32 dot_color = indicator.ok ? c.green : (indicator.muted ? c.dim : c.red);
        // 圆点中心在 indicator_x+3*s，半径 2.5*s。
        dl->AddCircleFilled(ImVec2(indicator_x + 3.0f * s, indicator_dot_y), 2.5f * s, dot_color);
        // 标签放在圆点右侧 11*s，Y 上移 6*s 使 10.5px 文本垂直居中。
        AddText(dl, ImVec2(indicator_x + 11.0f * s, indicator_dot_y - 6.0f * s), c.text2,
                // 参数续行：指示项标签与字号。
                indicator.label, 10.5f);
        // 按本项实际文本宽度推进到下一项。
        indicator_x += 6.0f * s + TextSize(indicator.label, 10.5f).x + indicator_gap;
    }

    // 经济区宽度由数值、标题文本和它们之间的间距组成。
    const float econ_w = TextSize(gold_text, 14).x + TextSize("剩余经济", 10.5f).x + 10.0f * s;
    // 经济区位于状态指示左侧，再留 20*s。
    const float econ_x = indicators_start_x - 20.0f * s - econ_w;
    // 金色经济数值使用 14px 字号。
    AddText(dl, ImVec2(econ_x, p.y + 15.0f * s), c.gold, gold_text, 14);
    // “剩余经济”标题紧跟数值右侧 5*s，使用小号弱化文字。
    AddText(dl, ImVec2(econ_x + TextSize(gold_text, 14).x + 5.0f * s, p.y + 20.0f * s),
            // 参数续行：剩余经济文本颜色与字号。
            c.dim, "剩余经济", 10.5f);
    // 经济区左侧画竖线，与更左侧的中央比分区域分隔。
    dl->AddLine(ImVec2(econ_x - 12.0f * s, p.y + 10.0f * s),
                // 参数续行：分隔线起点、颜色与线宽。
                ImVec2(econ_x - 12.0f * s, q.y - 10.0f * s), c.border, 1.0f);

    // 指挥手没有上一层页面，返回即退出登录；普通身份只退出指挥台视图。
    const bool commander_exit = is_commander_role();
    // 根据身份生成不同的返回提示，避免误导普通用户以为会断开 MQTT。
    const char *exit_tooltip = commander_exit
            // 三元续行：指挥手退出提示文本。
            ? "指挥手没有上一层：退出指挥台并退出登录，回到身份选择页。"
            // 三元续行：返回上一层提示文本。
            : "返回上一层，保持登录连接（要退出登录请回开局面板的「登录控制」）。";
    // 绘制返回按钮；Y 方向在 48*s 顶栏中放置 28*s 高按钮。
    if (DeckButton("返回", ImVec2(return_x, p.y + 10.0f * s),
                   // 参数续行：返回按钮布局与提示文本。
                   ImVec2(return_w, 28.0f * s), ButtonKind::Ghost, true, exit_tooltip)) {
        // 仅在按钮本帧被点击时执行退出分支。
        if (commander_exit) {
            // 记录退出前的 client_id，便于追踪指挥手会话。
            SPDLOG_INFO("退出指挥台并退出登录（指挥手）client_id={}", mqtt_client.get_client_id());
            // 清除指挥手角色标志。
            set_commander_role(false);
            // 清空 client_id，回到未登录身份选择状态。
            mqtt_client.set_client_id("");
        // 非指挥手身份。
        } else {
            // 只关闭指挥台视图，保留当前登录和连接。
            exit_commander_console();
        }
    }
}

}  // namespace

/**
 * @brief 指挥台总入口：创建全屏窗口并组装顶栏、三栏和中栏内容。
 * @param state 只读比赛快照。
 * @param mqtt_client 顶栏连接状态/退出登录使用的客户端。
 * @param video_texture_ref 现场画面纹理。
 * @param video_size 视频纹理尺寸。
 * @param video_ready 近期视频帧是否可用。
 * @param video_inverted 是否旋转现场预览 180°。
 * @param map_texture_ref 战术地图底图。
 * @param map_texture_size 底图尺寸。
 * @param map_terrain_texture_ref 地形叠加层。
 * @param map_terrain_texture_size 地形层尺寸。
 * @note 中栏先按宽度和高度预算确定地图尺寸，再依次放置 KPI、事件和机制。
 *       窗口禁止装饰、移动、导航和滚动，避免误触改变布局。
 */
void ShowCommanderPanel(const State &state,
                        // 参数续行：MQTT 客户端引用。
                        RoboGo::io::MqttClient &mqtt_client,
                        // 参数续行：视频纹理引用。
                        ImTextureRef video_texture_ref,
                        // 参数续行：视频纹理显示尺寸。
                        const ImVec2 &video_size,
                        // 参数续行：视频是否就绪。
                        bool video_ready,
                        // 参数续行：视频方向是否翻转。
                        bool video_inverted,
                        // 参数续行：地图纹理引用。
                        ImTextureRef map_texture_ref,
                        // 参数续行：地图纹理尺寸。
                        const ImVec2 &map_texture_size,
                        // 参数续行：地形叠加纹理引用。
                        ImTextureRef map_terrain_texture_ref,
                        // 参数续行：地形叠加纹理尺寸。
                        const ImVec2 &map_terrain_texture_size) {
    // 主视口提供位置和尺寸；使用 viewport->Pos 支持非零屏幕原点。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    // 每帧读取 DPI 缩放，所有设计常量都乘这个值。
    const float s = ImGui::GetScale();
    // 一次性计算顶栏和三栏布局，避免子模块各自解释视口。
    const Layout layout = ComputeLayout(viewport->Pos, viewport->Size, s);
    // 获取与主 HUD 同源的颜色快照。
    const Colors colors = MakeColors();
    // 己方颜色：我红则红，否则蓝。
    const ImU32 ours = WeAreRed(state) ? colors.red : colors.blue;
    // 敌方颜色与己方相反。
    const ImU32 theirs = WeAreRed(state) ? colors.blue : colors.red;

    // 下一个 ImGui 窗口覆盖整个主视口，包括其实际屏幕原点。
    ImGui::SetNextWindowPos(viewport->Pos);
    // 窗口尺寸等于视口尺寸。
    ImGui::SetNextWindowSize(viewport->Size);
    // 压入窗口背景色，与 kBg 一致。
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Col(kBg));
    // 窗口内边距设为 0，布局完全由 Layout 和绘制坐标控制。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    // 去掉窗口边框。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    // 无装饰、不可移动、不保存布局、不使用导航、禁用滚动和滚轮滚动；
    // NoBringToFrontOnFocus 避免点击指挥台时改变主窗口/浮层的既定层级。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   // 窗口标志续行：不保存设置、无导航。
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   // 窗口标志续行：无滚动条、无滚轮滚动。
                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                   // 窗口标志续行：不置前聚焦。
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    // 开始指挥台窗口；本实现不处理 Begin 返回 false 的折叠情况，但窗口已禁止装饰和折叠。
    ImGui::Begin("CommanderConsole", nullptr, flags);
    // 获取当前窗口绘制列表，后续全部使用屏幕绝对坐标。
    ImDrawList *dl = ImGui::GetWindowDrawList();

    // 背景先铺一层不透明深色，避免透明区域露出主图传或其他窗口。
    dl->AddRectFilled(layout.origin,
                      // 参数续行：全屏背景矩形右下角与底色。
                      ImVec2(layout.origin.x + layout.size.x, layout.origin.y + layout.size.y), kBg);
    // 从视口顶部到底部，每 4*s 像素画一条极淡水平线，形成扫描线纹理。
    for (float y = layout.origin.y; y < layout.origin.y + layout.size.y; y += 4.0f * s) {
        // 每条线横跨整个视口，线宽 1px，颜色 alpha 极低。
        dl->AddLine(ImVec2(layout.origin.x, y), ImVec2(layout.origin.x + layout.size.x, y), kScanLine, 1.0f);
    }

    // 顶栏：身份、比分、经济、链路和返回。
    DrawTopBar(state, mqtt_client, video_ready, layout, dl, colors, s);
    // 左栏：我方阵容、建筑资源和视频预览。
    DrawLeftColumn(state, video_texture_ref, video_size, video_ready, video_inverted, layout, dl,
                   // 参数续行：配色、双方颜色与缩放。
                   colors, ours, theirs, s);
    // 右栏：敌方阵容、建筑和指令页签。
    DrawRightColumn(state, layout, dl, colors, ours, theirs, s);

    // ---------------- 中栏地图与下方信息区 ----------------
    // 中栏内容起点由 mid_x 和 col_y 决定。
    const ImVec2 mid = At(layout, layout.mid_x, layout.col_y);
    // 场地原始宽高比 280:150。地图矩形必须严格保持这个比例：ShowTacticalMap 里底图是
    // AddImage 到整个矩形、所有建筑/雷达/点击坐标也按 map_width / map_height 分别线性映射，
    // 矩形比例一变，整张场地连同圆形标记就会被一起拉伸（点位不错位，但形状失真）。
    // 布局优先级：地图占满中栏 > 保持 1.87:1 比例 > 下方信息区高度。
    // 地图「变小」靠 ComputeLayout 加宽左右侧栏、压窄中栏来实现，而不是在地图两侧留空带；
    // KPI / 事件 / 机制区同用 mid_w，会跟着一起变窄，整列视觉对齐。
    constexpr float kMapAspect = kMapWidthDm / kMapHeightDm;
    // 地图、KPI、下方区域之间的垂直间距。
    const float gap = 12.0f * s;
    // DrawKpi 内容需要足够高度；下限 80*s 对应标签、数值和底部控制带。
    const float min_kpi_h = 80.0f * s;
    // 事件流/机制卡的最低可用高度。
    const float min_lower_h = 120.0f * s;
    // 高度预算：列高减两个 gap、KPI 下限和下方区下限；极端情况下仍给地图至少 180*s。
    const float map_h_budget = std::max(
            // 参数续行：下方区域高度计算续行。
            layout.col_h - gap * 2.0f - min_kpi_h - min_lower_h, 180.0f * s);
    // 地图宽度取中栏宽与“高度预算允许的最大宽度”的较小值。
    const float map_w = std::min(layout.mid_w, map_h_budget * kMapAspect);
    // 高度始终由宽度除以 280/150 反算，保证比例与坐标映射不变。
    const float map_h = map_w / kMapAspect;
    // 地图在中栏内水平居中；只有宽度受高度预算限制时才会出现左右少量留白。
    const float map_x = mid.x + (layout.mid_w - map_w) * 0.5f;
    // 将 ImGui 光标移到地图左上角，供 InvisibleButton 获取正确矩形。
    ImGui::SetCursorScreenPos(ImVec2(map_x, mid.y));
    // 绘制地图并处理点击；地图尺寸是实际屏幕像素，不再由 ShowTacticalMap 自行推算。
    ShowTacticalMap(state, map_texture_ref, map_texture_size,
                    // 参数续行：地形纹理与尺寸。
                    map_terrain_texture_ref, map_terrain_texture_size,
                    // 参数续行：地图显示宽高。
                    ImVec2(map_w, map_h));
    // 地图右上角的操作提示文本。
    const char *map_hint = "点击地图 = 向全队（含哨兵）下发标记";
    // 测量提示文本以计算背景宽度。
    const ImVec2 hint_size = TextSize(map_hint, 10.5f);
    // 提示右缘距地图右边 24*s，顶部距地图顶边 9*s。
    const ImVec2 hint_p(map_x + map_w - hint_size.x - 24.0f * s, mid.y + 9.0f * s);
    // 画提示条半透明底板，四周留 7*s/3*s 内边距。
    dl->AddRectFilled(ImVec2(hint_p.x - 7.0f * s, hint_p.y - 3.0f * s),
                      // 参数续行：提示文本阴影位置。
                      ImVec2(hint_p.x + hint_size.x + 7.0f * s, hint_p.y + hint_size.y + 3.0f * s),
                      // 参数续行：提示文本阴影颜色与圆角。
                      IM_COL32(8, 10, 14, 160), 5.0f * s);
    // 以低透明度绘制提示文字。
    AddText(dl, hint_p, WithAlpha(0xFFFFFFFFu, 128), map_hint, 10.5f);

    // KPI 顶边位于地图底部加一个 gap。
    const float kpi_y = mid.y + map_h + gap;
    // KPI 顶边到列底部、再扣除 KPI 后 gap 的剩余高度。
    const float remaining = mid.y + layout.col_h - kpi_y - gap;
    // KPI 取剩余高度的 38%，并限制在 80*s 到 100*s。
    const float kpi_h = std::clamp(remaining * 0.38f, min_kpi_h, 100.0f * s);
    // KPI 与中栏同宽，X 使用 mid.x 而非可能居中的 map_x。
    DrawKpi(state, dl, ImVec2(mid.x, kpi_y), layout.mid_w, kpi_h, colors, ours, theirs, s);

    // 下方事件/机制区顶边位于 KPI 底部加 gap。
    const float lower_y = kpi_y + kpi_h + gap;
    // 下方高度取到列底的剩余值，但至少 min_lower_h；矮窗口可能因此超出列区。
    const float lower_h = std::max(mid.y + layout.col_h - lower_y, min_lower_h);
    // 机制卡固定 4 项单列，宽度取中栏的 30%（夹在 240~300*s），不再使用 4×2 分支。
    const float mech_w = std::clamp(layout.mid_w * 0.30f, 240.0f * s, 300.0f * s);
    // 事件区占中栏扣除机制卡和 gap 后的宽度，并保底 160*s。
    const float ev_w = std::max(layout.mid_w - mech_w - gap, 160.0f * s);
    // 事件区相对计算矩形再内缩 4*s/8*s，避免文字贴边。
    DrawEvents(state, dl, ImVec2(mid.x + 4.0f * s, lower_y + 4.0f * s), ev_w - 8.0f * s,
               // 参数续行：下方区域高度、配色与缩放。
               lower_h - 8.0f * s, colors, s);
    // 机制卡位于事件区右侧，X 额外偏移 ev_w+12*s，使用完整 mech_w/lower_h。
    DrawMechanisms(state, mqtt_client, dl, ImVec2(mid.x + ev_w + 12.0f * s, lower_y),
                   // 参数续行：机制卡片宽高、配色与缩放。
                   mech_w, lower_h, colors, s);

    // 结束全屏窗口；此后不能再向该窗口的绘制列表添加本窗口图元。
    ImGui::End();
    // 恢复 WindowPadding 和 WindowBorderSize 两个样式变量。
    ImGui::PopStyleVar(2);
    // 恢复 WindowBg 颜色。
    ImGui::PopStyleColor();
}
