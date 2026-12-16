// commander_panel_tabs.cpp：指挥指令区的哨兵 / 飞镖 / 空中三个页签。
//
// 布局：三个页签共用 3 列网格，行高 29*s、间距 6*s；哨兵为 3×3 指令加第四行
// 复活按钮，飞镖为 5 个选靶、闸门和发射，空中为位置文本与两个禁用占位按钮。
// 数据流：按钮通过 CommandActions 调用既有指令发送入口；飞镖目标和闸门还在
// 函数内保存 UI 态，并在收到 DartSelectTargetStatusSync 时被服务端状态覆盖。
// 权限/状态条件：本文件不额外检查角色、连接或金币，哨兵按钮始终可点，实际发送
// 由下层连接、校验和指令策略处理；飞镖“确认发射”仅在 open==2 时启用；
// 空中协议没有可用下行控制，按钮始终禁用且回调为空。
#include "commander_panel_internal.hpp"
// GridButton/SoftBadge/kModeThemes：网格指令和“仅监视”徽标。
#include "commander_panel_controls.hpp"

// ImGui 绘制与文本接口。
#include "imgui.h"
// CommandActions：Sentry/Dart 指令统一出口。
#include "io/command_actions.hpp"
// HUD 文本辅助。
#include "ui/hud_primitives.hpp"

// std::snprintf：空中位置和闸门状态格式化。
#include <cstdio>

namespace RoboGo::panel::detail {

// HUD 左对齐文本。
using RoboGo::ui::hud::AddText;
// HUD 色板类型。
using RoboGo::ui::hud::Colors;
// HUD 文本尺寸测量，用于右对齐徽标。
using RoboGo::ui::hud::TextSize;

/**
 * @brief 绘制哨兵页签：9 个姿态/补给指令，以及确认复活和金币复活。
 * @param dl 绘制列表；当前按钮由 ImGui 绘制，本参数未直接使用。
 * @param p 网格左上角屏幕坐标。
 * @param width 网格总宽度。
 * @param c HUD 色板；当前未直接使用。
 * @param s DPI 缩放。
 * @note Cmd.id 原样作为 SentryCtrlCommand 的 command_id 传给 CommandActions::Sentry。
 *       这里不根据状态禁用按钮，也不在 UI 层重复实现权限、金币或冷却判断。
 */
void DrawSentryTab(ImDrawList *dl, ImVec2 p, float width, const Colors &c, float s) {
    // 每个按钮高度 29*s。
    const float row_h = 29.0f * s;
    // 行间距和列间距均为 6*s。
    const float gap = 6.0f * s;
    // 一条哨兵指令：界面文案 + 协议 command_id（见 SentryCtrlCommand）。
    struct Cmd {
        // 按钮显示文本。
        const char *label;
        // 发送时使用的原始指令编号。
        uint32_t id;
    };
    // 前三行共 9 条指令，数组顺序决定网格行优先顺序。
    const Cmd cmds[9] = {
            // 第一行：进攻、防御、移动。
            {"进攻", 7}, {"防御", 8}, {"移动", 9},
            // 第二行：强化进攻、强化防御、强化移动。
            {"强化进攻", 10}, {"强化防御", 11}, {"强化移动", 12},
            // 第三行：远程补弹、远程回血、普通补弹。
            {"远程补弹", 3}, {"远程回血", 4}, {"补弹", 1},
    };
    // 遍历 9 条指令。
    for (int i = 0; i < 9; ++i) {
        // i/3 为行号，i%3 为列号；每条占 1 列。
        GridButton(cmds[i].label, p, width, row_h, gap, 3, i / 3, i % 3, 1,
                   // 参数续行：按钮布局与空提示。
                   ButtonKind::Ghost, true, nullptr,
                   // 按值捕获 i，避免回调执行时引用循环变量；点击时读取当前 cmds[i].id。
                   [&, i]() { RoboGo::io::CommandActions::Default().Sentry(cmds[i].id); });
    }
    // 第四行第 0 列：确认复活，command_id=5，主操作配色。
    GridButton("确认复活", p, width, row_h, gap, 3, 3, 0, 1,
               // 参数续行：主按钮与 5 号哨兵指令回调。
               ButtonKind::Primary, true, nullptr, [&]() { RoboGo::io::CommandActions::Default().Sentry(5); });
    // 第四行第 1 列起跨 2 列：金币复活，command_id=6，危险/谨慎操作配色。
    GridButton("金币复活", p, width, row_h, gap, 3, 3, 1, 2,
               // 参数续行：危险按钮与 6 号哨兵指令回调。
               ButtonKind::Danger, true, nullptr, [&]() { RoboGo::io::CommandActions::Default().Sentry(6); });
    // 显式标记未直接使用的绘制列表和色板，保持共享函数签名。
    (void) dl; (void) c;
}

/**
 * @brief 绘制飞镖选靶、闸门开关和确认发射。
 * @param state 提供 DartSelectTargetStatusSync；有值时覆盖本地目标和闸门 UI 态。
 * @param dl 绘制列表，用于底部闸门状态文本。
 * @param p 网格左上角。
 * @param width 网格宽度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 目标按钮点击会立即发送一次 Dart(target_id, gate_open, false)；
 *       闸门按钮先翻转本地 gate_open 再发送；确认发射仅在服务端 open==2 时可用，
 *       点击发送 launch_confirm=true。是否实际可发仍由下层校验/连接状态决定。
 */
void DrawDartTab(const State &state, ImDrawList *dl, ImVec2 p, float width, const Colors &c, float s) {
    // 五个目标名称，数组下标 0~4 对应 target_id 1~5。
    static const char *kTargets[5] = {"前哨站", "基地固定", "随机固定", "随机移动", "末端移动"};
    // 本地选中的 target_id，初始为 1；收到同步消息后按服务端值更新。
    static uint32_t target_id = 1;
    // 本地闸门开关意图，初始 false；open!=0 的同步状态会映射为 true。
    static bool gate_open = false;
    // 仅在收到飞镖选靶/闸门同步时覆盖本地 UI 态；无消息时保留上次本地选择。
    if (state.dart_select_target_status_sync.has_value()) {
        // 服务端 target_id 原样保存，不把未知值强行改成 1。
        target_id = state.dart_select_target_status_sync->target_id();
        // open!=0 即把 gate_open 置 true，用于下一次 Dart 请求的 open 参数；
        // 能否确认发射仍单独由下面的 gate_state==2 判断。
        gate_open = state.dart_select_target_status_sync->open() != 0;
    }
    // gate_state 保留原始 open 数值用于显示和发射条件；无同步消息时按 0 处理。
    const int gate_state = state.dart_select_target_status_sync.has_value()
                                   // 三元续行：飞镖目标状态存在时取 open。
                                   ? static_cast<int>(state.dart_select_target_status_sync->open()) : 0;

    // 按钮行高和间距与哨兵页一致。
    const float row_h = 29.0f * s;
    // 网格按钮间距（按 DPI 缩放）。
    const float gap = 6.0f * s;
    // 绘制 5 个目标按钮。
    for (int i = 0; i < 5; ++i) {
        // 数组下标 i 对应协议 target_id=i+1。
        const bool selected = target_id == static_cast<uint32_t>(i + 1);
        // 前三个位于第 0 行，后两个位于第 1 行第 0、1 列。
        GridButton(kTargets[i], p, width, row_h, gap, 3, i / 3, i % 3, 1,
                   // 参数续行：选中/未选中按钮样式与可用状态。
                   selected ? ButtonKind::TabOn : ButtonKind::Ghost, true, nullptr,
                   // lambda 参数续行：捕获 i。
                   [&, i]() {
                       // 先更新本地选中目标，使下一帧按钮高亮；本次回调也使用新 ID。
                       target_id = static_cast<uint32_t>(i + 1);
                       // 发送选靶/闸门状态，launch_confirm=false 表示不是发射确认。
                       RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, false);
                   // lambda 结束：页签点击回调。
                   });
    }
    // 第 2 行第 0 列、跨 1 列：根据本地 gate_open 显示开启或关闭动作。
    GridButton(gate_open ? "关闭闸门" : "开启闸门", p, width, row_h, gap, 3, 2, 0, 1,
               // 参数续行：按钮样式与可用状态。
               ButtonKind::Ghost, true, nullptr,
               // lambda 开始：页签点击回调。
               [&]() {
                   // 翻转本地闸门意图；服务端同步到达后可能再次校正。
                   gate_open = !gate_open;
                   // 发送新的 open 值，launch_confirm=false。
                   RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, false);
               // lambda 结束：页签点击回调。
               });
    // 只有原始 open==2（已开启）才允许确认发射；open==1 开启中、0 关闭均禁用。
    const bool can_launch = gate_state == 2;
    // 第 2 行第 1 列起跨 2 列放置确认发射。
    GridButton("确认发射", p, width, row_h, gap, 3, 2, 1, 2,
               // 参数续行：危险按钮样式与可用条件。
               ButtonKind::Danger, can_launch,
               // 禁用时说明具体原因；启用时提示确认发射。
               can_launch ? "确认发射飞镖" : "闸门尚未完全开启，暂时无法发射",
               // lambda 开始：发射回调。
               [&]() {
                   // 仅在按钮可点击时触发：携带当前目标、闸门状态和 launch_confirm=true。
                   RoboGo::io::CommandActions::Default().Dart(target_id, gate_open, true);
               // lambda 结束：发射回调。
               });

    // 底部闸门文本缓冲区。
    char gate_text[64];
    // open==2 已开启，==1 开启中，其余显示已关闭。
    std::snprintf(gate_text, sizeof(gate_text), "闸门 %s",
                  // 参数续行：闸门状态文本。
                  gate_state == 2 ? "已开启" : gate_state == 1 ? "开启中" : "已关闭");
    // 文本位于第三行网格之后（row_h+gap 的 3 倍）再向下 8*s。
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + (row_h + gap) * 3.0f + 8.0f * s), c.dim, gate_text, 11);
}

/**
 * @brief 绘制空中系统监视页签。
 * @param state 雷达信息；当 repeated 条目至少 12 个时读取索引 10 的位置。
 * @param dl 绘制列表。
 * @param p 内容左上角。
 * @param width 区域宽度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 位置读取沿用既有 radar.robots_info(10) 槽位，不在这里映射机器人 ID。
 *       X/Y 任一非 0 即认为 found，与战术地图“两者同时为 0 才跳过”的判断不同。
 *       “紧急停桨/召回”仅为禁用占位，不绑定任何真实下行协议。
 */
void DrawAirTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                // 参数续行：配色与缩放。
                const Colors &c, float s) {
    // 与其他页签一致的网格尺寸。
    const float row_h = 29.0f * s;
    // 网格按钮间距（按 DPI 缩放）。
    const float gap = 6.0f * s;
    // 是否读取到非零位置。
    bool found = false;
    // 待显示的场地 X/Y，默认 0。
    float map_x = 0.0f, map_y = 0.0f;
    // 仅在雷达消息存在时读取。
    if (state.radar_info_to_client.has_value()) {
        // 雷达消息只读引用。
        const auto &radar = *state.radar_info_to_client;
        // 至少 12 个条目才能安全访问索引 10。
        if (radar.robots_info_size() >= 12) {
            // 旧 12 项布局中的空中槽位，保持既有数据约定。
            const auto &info = radar.robots_info(10);
            // 任一坐标非 0 即视为有位置；两者都为 0 时保持未找到。
            if (info.target_pos_x() != 0 || info.target_pos_y() != 0) {
                // 标记已找到。
                found = true;
                // 保存 X 用于文本显示。
                map_x = static_cast<float>(info.target_pos_x());
                // 保存 Y 用于文本显示。
                map_y = static_cast<float>(info.target_pos_y());
            }
        }
    }
    // 状态文本缓冲区。
    char status[96];
    // 找到位置时显示坐标，否则明确提示未获取。
    if (found) std::snprintf(status, sizeof(status), "在场 · 坐标 %.0f, %.0f", map_x, map_y);
    // 未获取到位置时的状态占位文本。
    else std::snprintf(status, sizeof(status), "未获取到空中系统位置");
    // 状态文本位于页签顶部；找到用绿色，否则用弱化灰。
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + 2.0f * s), found ? c.green : c.dim, status, 11.5f);
    // 右对齐“仅监视”徽标：X 为右边界减文字宽和左右内边距 18*s。
    SoftBadge(dl, ImVec2(p.x + width - TextSize("仅监视", 9).x - 18.0f * s, p.y),
              // 参数续行：模式名称、主题色与缩放。
              "仅监视", kModeThemes[2].accent, s);

    // 第 1 行第 0 列：紧急停桨，始终禁用，空回调不会执行。
    GridButton("紧急停桨", p, width, row_h, gap, 3, 1, 0, 1, ButtonKind::Ghost, false,
               // 参数续行：无下行指令说明与空回调。
               "2027 协议未提供空中系统下行指令；紧急停桨只能由遥控器执行。", []() {});
    // 第 1 行第 1 列起跨 2 列：召回，始终禁用并说明全自动。
    GridButton("召回", p, width, row_h, gap, 3, 1, 1, 2, ButtonKind::Ghost, false,
               // 参数续行：全自动说明与空回调。
               "2027 协议未提供空中系统下行指令；空中系统按规则全自动行动。", []() {});
    // 第二行网格下方补充说明；“6 号”是既有界面文案，本函数不据此发送任何指令。
    AddText(dl, ImVec2(p.x + 2.0f * s, p.y + (row_h + gap) * 2.0f + 10.0f * s), c.dim,
            // 参数续行：哨兵状态说明与字号。
            "6 号全自动，仅做状态监视", 11);
}

}  // namespace RoboGo::panel::detail
