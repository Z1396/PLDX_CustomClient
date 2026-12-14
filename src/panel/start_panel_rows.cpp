// start_panel_rows.cpp：回血、复活、地图标记、性能面板与行排布，以及视频方向开关。

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_stdlib.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
#include "start_panel.hpp"
#include "start_panel_internal.hpp"
// 应用级配置：登录成功后把 MQTT 地址持久化，下次启动免手输
#include "app/config.hpp"
// 无异常整数解析（from_chars + std::expected）
#include "app/number_parser.hpp"
// 标记模式开关（is_marker_mode/enter_marker_mode 等）的声明
#include "keyboard_mouse_state_manager.hpp"
// spdlog 日志宏（SPDLOG_INFO/DEBUG/WARN/ERROR）
#include "logging/logging.hpp"
// UI 动作门面（不再直接依赖 command_sender）
#include "io/command_actions.hpp"
// 面板布局与样式工具（ScopedStyle、ShowPanelRow、ButtonStyle 等）
#include "panel_layout.hpp"
// 2027 统一视觉令牌
#include "ui/theme.hpp"
// 集中机器人 ID / 槽位枚举常量（kLoginRobotIds 等）
#include "app/robot_registry.hpp"
// 匿名命名空间：以下常量与辅助函数仅本翻译单元可见

// 开局面板内部实现：包含样式常量、各子面板绘制与赛前指令发送逻辑。

// 按钮样式结构体（常态/悬停/按下三色 + 内边距 + 圆角 + 层级）
using RoboGo::panel::ButtonStyle;
// 按钮层级（Secondary / Selected / Primary / Danger）
using RoboGo::panel::ButtonVariant;
// 绘制带颜色的面板标题（文字 + 分隔线 + 间距）
using RoboGo::panel::DrawPanelTitle;
// 按 ButtonStyle 构造按钮样式
using RoboGo::panel::MakeButtonStyle;
// 构造输入框样式
using RoboGo::panel::MakeInputStyle;
// 构造鼠标灵敏度滑块样式
using RoboGo::panel::MakeMouseSensitivitySliderStyle;
// 构造仅修改文字颜色的样式
using RoboGo::panel::MakeTextColorStyle;
// 构造窗口背景/圆角/内边距样式
using RoboGo::panel::MakeWindowStyle;
// RAII 子窗口封装（构造 BeginChild、析构 EndChild）
using RoboGo::panel::ScopedChildWindow;
// RAII 样式栈封装（析构统一 Pop）
using RoboGo::panel::ScopedStyle;
// 带标题的命名子面板
using RoboGo::panel::ScopedTitledPanel;
// 一行多面板横向排布工具
using RoboGo::panel::ShowPanelRow;

// 集中定义的机器人 ID 表（见 app/robot_registry.hpp）
using RoboGo::app::robot_registry::kLoginRobotIds;

// 飞镖可打击目标名（与 target_id 1~5 一一对应）。
constexpr std::array<const char *, 5> kDartTargetNames = {
        // target_id 1：前哨站
        "前哨站",
        // target_id 2：基地固定目标
        "基地固定目标",
        // target_id 3：基地随机固定目标
        "基地随机固定目标",
        // target_id 4：基地随机移动目标
        "基地随机移动目标",
        // target_id 5：基地末端移动目标
        "基地末端移动目标",
};

// 补给区 Buff 的 buff_type 编号（弹药兑换需处于该 Buff 内）。
constexpr uint32_t kAmmoExchangeBuffType = 6;

/**
 * @brief 通用的 protobuf 控制消息发布器。
 * @note 思路：序列化消息后通过 MQTT 发布；序列化失败记错误日志。
 * @note 注意：这里**不再**顺手调用 enter_game_mode()。原实现让"点任意指令按钮"都等于进入比赛模式，后果是开局面板被准星 HUD 取代、鼠标被平台层捕获，操作手会突然发现"界面没了、
 *        鼠标也没了"，而且会在准备阶段就开始向机器人发键鼠包。进入比赛只保留显式的"进入比赛"按钮。
 */

/**
 * @brief 获取当前已登录机器人的 robot_id，未登录返回 0。本进程登录时使用的 robot_id。为什么要这个：原来只看 state.robot_static_status（服务器下发的消息）
 *        ，而那条消息要等 MQTT 连上并推送后才有——开局那一刻拿不到身份，装配浮层、哨兵面板这类"按身份决定可见性"的功能就会在最需要的时候失效。登录动作本身就知道身份，这里存一份，
 *        作为服务器消息到达前的兜底。
 */
using RoboGo::panel::detail::GetCurrentRobotId;
using RoboGo::panel::detail::IsOneOf;
using RoboGo::panel::detail::AssemblyPanelState;
using RoboGo::panel::detail::GetAssemblyPanelState;
using RoboGo::panel::detail::logged_in_robot_id;
using RoboGo::panel::detail::StartPanelVisibility;
using RoboGo::panel::detail::ButtonFeedback;
using RoboGo::panel::detail::TeamRobotSelectionState;
using RoboGo::panel::detail::MqttServerAddressState;
using RoboGo::panel::detail::AmmoPanelState;
using RoboGo::panel::detail::DartPanelState;
using RoboGo::panel::detail::PerformancePanelState;
using RoboGo::panel::detail::kPrimaryButtonStyle;
using RoboGo::panel::detail::kCompactOptionButtonStyle;
using RoboGo::panel::detail::kSelectedRedRobotButtonStyle;
using RoboGo::panel::detail::kSelectedBlueRobotButtonStyle;
using RoboGo::panel::detail::kSelectedRedTeamButtonStyle;
using RoboGo::panel::detail::kSelectedBlueTeamButtonStyle;
using RoboGo::panel::detail::kAssemblyButtonStyle;
using RoboGo::panel::detail::kRecoverButtonStyle;
using RoboGo::panel::detail::kReviveButtonStyle;
using RoboGo::panel::detail::kMarkerButtonStyle;
using RoboGo::panel::detail::kDartButtonStyle;
using RoboGo::panel::detail::kEnterGameButtonStyle;
using RoboGo::panel::detail::kLogoutButtonStyle;
using RoboGo::panel::detail::kPrimaryActionButtonHeight;
using RoboGo::panel::detail::kMouseSensitivityTopGap;
using RoboGo::panel::detail::ShowTeamRobotSelection;
using RoboGo::panel::detail::ApplyDevAutoLogin;
using RoboGo::panel::detail::SubmitLoginSelection;
using RoboGo::panel::detail::GetAmmoPanelState;
using RoboGo::panel::detail::GetDartPanelState;
using RoboGo::panel::detail::GetPerformancePanelState;
using RoboGo::panel::detail::SendPerformanceSelection;
using RoboGo::panel::detail::ShowLabeledRadioPair;

namespace RoboGo::panel::detail {

/**
 * @brief 渲染远程回血面板。
 * @note 思路：依据经济反馈决定按钮可用性，点击发送 CommonCommand(cmd 6)。
 */
void ShowRecoverPanel(const State &state, float panel_width) {
    // 红色标题子面板
    ScopedTitledPanel recover_panel("RecoverPanel", panel_width, "远程回血", ImVec4(1.0f, 0.3f, 0.3f, 1.0f));

    // 计算回血可用性反馈
    ButtonFeedback recover_feedback = GetRecoverFeedback(state);
    // 作用域：回血按钮样式
    {
        // 回血按钮样式
        ScopedStyle recover_button_style = MakeButtonStyle(kRecoverButtonStyle);
        // 悬停提示/禁用
        if (ButtonWithTooltip("远程回血", recover_feedback.valid_tooltip, recover_feedback.disabled_reason)) {
            // 远程回血指令 cmd6
            RoboGo::io::CommandActions::Default().Common(6);
        }
    }
}

/**
 * @brief 渲染复活控制面板（确认复活 / 兑换立即复活两个按钮）。
 * @note 思路：两按钮依据复活状态反馈分别决定是否可用，点击发送 CommonCommand(cmd 3 / 4)。
 */
void ShowRevivePanel(const State &state, float panel_width) {
    // 黄色标题子面板
    ScopedTitledPanel revive_panel("RevivePanel", panel_width, "复活控制", ImVec4(1.0f, 1.0f, 0.3f, 1.0f));

    // 确认复活反馈
    ButtonFeedback confirm_feedback = GetConfirmReviveFeedback(state);
    // 立即复活反馈
    ButtonFeedback instant_feedback = GetInstantReviveFeedback(state);
    // 作用域：复活按钮样式
    {
        // 复活按钮样式
        ScopedStyle revive_button_style = MakeButtonStyle(kReviveButtonStyle);
        // 免费确认复活
        if (ButtonWithTooltip("确认复活", confirm_feedback.valid_tooltip, confirm_feedback.disabled_reason)) {
            // 确认复活指令 cmd3
            RoboGo::io::CommandActions::Default().Common(3);
        }

        // 立即复活同行
        ImGui::SameLine();

        // 花金币立即复活
        if (ButtonWithTooltip("兑换立即复活", instant_feedback.valid_tooltip, instant_feedback.disabled_reason)) {
            // 立即复活指令 cmd4
            RoboGo::io::CommandActions::Default().Common(4);
        }
    }
}

/**
 * @brief 渲染地图标记面板（进入/退出标记模式 + 是否包含哨兵）。
 * @note 思路：依据全局 marker 模式状态切换按钮文案；提供"包含哨兵"开关写入全局设置。
 */
void ShowMarkerPanel(float panel_width) {
    // 橙色标题子面板
    ScopedTitledPanel marker_panel("MarkerPanel", panel_width, "地图标记", ImVec4(1.0f, 0.6f, 0.2f, 1.0f));

    // 作用域：标记按钮样式
    {
        // 标记按钮样式
        ScopedStyle marker_button_style = MakeButtonStyle(kMarkerButtonStyle);
        // 当前已在标记模式
        if (is_marker_mode()) {
            // 提供退出按钮
            if (ImGui::Button("退出地图点位标记模式")) {
                // 退出标记模式
                exit_marker_mode();
            }
        // 未在标记模式
        } else {
            // 提供进入按钮
            if (ImGui::Button("开始标记地图点位")) {
                // 进入标记模式
                enter_marker_mode();
            }
        }
    }

    // 取"是否包含哨兵"开关
    bool include_sentry = is_marker_mode_include_sentry();
    // 标记模式进行中：补一句操作说明
    if (is_marker_mode()) {
        // 明确下一步该点哪里
        ImGui::TextDisabled("在小地图上左键点击即可下发坐标");
    }
    // 与上方留白
    ImGui::Spacing();
    // 单选：包含哨兵
    if (ImGui::RadioButton("包含哨兵", include_sentry)) {
        // 写入全局设置
        set_marker_mode_include_sentry(true);
    }
    // 与下一选项同行
    ImGui::SameLine();
    // 单选：不包含哨兵
    if (ImGui::RadioButton("不包含哨兵", !include_sentry)) {
        // 写入全局设置
        set_marker_mode_include_sentry(false);
    }   // 结束不包含哨兵判断

    // 底部留白
    ImGui::Spacing();
}

/**
 * @brief 渲染性能选择面板（发射机构/底盘/哨兵的模式单选）。
 * @note 思路：英雄与普通机器人选项文案不同；任一选项改变即下发 RobotPerformanceSelectionCommand。
 */
void ShowPerformancePanel(const State &state,
                          // 本面板被行布局工具分配的宽度
                          float panel_width,
                          // 是否英雄（决定选项文案与取值）
                          bool is_hero,
                          // 是否显示发射机构/底盘选项
                          bool show_robot_performance_options,
                          // 是否显示哨兵控制选项
                          bool show_sentry_performance_option) {
    // 青蓝标题子面板
    ScopedTitledPanel performance_panel("PerformancePanel", panel_width, "性能选择", ImVec4(0.3f, 0.8f, 1.0f, 1.0f));
    // 文本对齐内边距
    ImGui::AlignTextToFramePadding();

    // 是否发生了选项改变（需下发）
    bool is_send = false;
    // 取（同步远端）性能状态
    PerformancePanelState &performance_panel_state = GetPerformancePanelState(state);

    // 标签后偏移（选项起始 X）
    float offset_from_start_x1 = ImGui::CalcTextSize("发射机构:").x + 10 * ImGui::GetScale();
    // 第二个选项偏移（右移 150px）
    float offset_from_start_x2 = offset_from_start_x1 + 150 * ImGui::GetScale();
    // 显示机器人性能选项
    if (show_robot_performance_options) {
        // 英雄：近战/远程优先
        if (is_hero) {
            // 英雄发射机构：3=近战优先 / 4=远程优先（按位或累积是否改变）
            is_send |= ShowLabeledRadioPair("发射机构:", offset_from_start_x1, offset_from_start_x2, "近战优先##shooter3", 3, "远程优先##shooter4", 4, performance_panel_state.shooter);
        // 普通战车：冷却/爆发优先
        } else {
            // 普通战车：1=冷却优先 / 2=爆发优先
            is_send |= ShowLabeledRadioPair("发射机构:", offset_from_start_x1, offset_from_start_x2, "冷却优先##shooter1", 1, "爆发优先##shooter2", 2, performance_panel_state.shooter);
        }

        // 英雄底盘选项
        if (is_hero) {
            // 英雄底盘：3=近战优先 / 4=远程优先
            is_send |= ShowLabeledRadioPair("底盘:", offset_from_start_x1, offset_from_start_x2, "近战优先##chassis3", 3, "远程优先##chassis4", 4, performance_panel_state.chassis);
        // 普通战车底盘选项
        } else {
            // 普通战车底盘：1=血量优先 / 2=功率优先
            is_send |= ShowLabeledRadioPair("底盘:", offset_from_start_x1, offset_from_start_x2, "血量优先##chassis1", 1, "功率优先##chassis2", 2, performance_panel_state.chassis);
        }
    }

    // 显示哨兵性能选项
    if (show_sentry_performance_option) {
        // 哨兵：0=自动 / 1=半自动
        is_send |= ShowLabeledRadioPair("哨兵:", offset_from_start_x1, offset_from_start_x2, "自动##sentry0", 0, "半自动##sentry1", 1, performance_panel_state.sentry_control);
    }

    // 任一选项改变
    if (is_send) {
        // 下发性能选择并忽略短暂远端同步
        SendPerformanceSelection(performance_panel_state);
    }
}

/**
 * @brief 把弹药/装配两个面板排成一行（按可见性隐藏空位）。
 */
// 可见性集合，决定哪些面板参与排布
void ShowAmmoAssemblyDeployRow(const State &state, const StartPanelVisibility &visibility) {
    // 两个面板横向排一行（行高 5 倍：装配面板多了"核心状态"一行）
    ShowPanelRow("AmmoAssemblyDeployRow", 5.0f, {
            // 弹药兑换面板回调（is_hero 影响计价方式）
            {.visible = visibility.show_ammo_panel, .render = [&](float width) { ShowAmmoPanel(state, width, visibility.is_hero); }},
            // 装配控制面板回调
            {.visible = visibility.show_assembly_panel, .render = [&](float width) { ShowAssemblyPanel(state, width); }},
    });
}

/**
 * @brief 把回血/复活两个面板排成一行（按可见性隐藏空位）。
 */
// 可见性集合
void ShowRecoverReviveRow(const State &state, const StartPanelVisibility &visibility) {
    // 回血/复活两个面板排一行（行高 3 倍）
    ShowPanelRow("RecoverReviveRow", 3.0f, {
            // 远程回血面板回调
            {.visible = visibility.show_recover_panel, .render = [&](float width) { ShowRecoverPanel(state, width); }},
            // 复活控制面板回调
            {.visible = visibility.show_revive_panel, .render = [&](float width) { ShowRevivePanel(state, width); }},
    });
}

/**
 * @brief 把地图标记/性能选择两个面板排成一行（按可见性隐藏空位）。
 */
// 可见性集合
void ShowMarkerPerformanceRow(const State &state, const StartPanelVisibility &visibility) {
    // 标记/性能两个面板排一行（标记面板在标记模式下会多一行操作说明，按 5 行预留）
    ShowPanelRow("MarkerPerformanceRow", 5.0f, {
            // 地图标记面板回调（不需要 state）
            {.visible = visibility.show_marker_panel, .render = [&](float width) { ShowMarkerPanel(width); }},
            // 性能选择面板回调开始
            {.visible = visibility.show_performance_panel, .render = [&](float width) {
                 // 状态数据
                 ShowPerformancePanel(state,
                                      // 分配到的面板宽度
                                      width,
                                      // 是否英雄
                                      visibility.is_hero,
                                      // 是否显示发射机构/底盘选项
                                      visibility.show_robot_performance_options,
                                      // 是否显示哨兵选项
                                      visibility.show_sentry_performance_option);
             }},
    });
}

/**
 * @brief 绘制「UDP 画面反转」开关行（标题 + 拨动开关 + 状态文字）。
 * @note 思路：原来用一个 SmallButton 显示「开/关」，深色面板上几乎与背景同色，看不出是可点控件；改为常见设置项的样式——金色标题右侧紧跟胶囊形拨动开关（轨道 + 圆形滑块，
 *        开启绿色靠右、关闭深灰靠左），开关右边再用文字复述当前状态。标题+开关+状态整体作为点击热区，悬停时该区域淡高亮并弹提示。控件跟随标题左对齐（而不是贴窗口右边缘）：登录控制面板右下角会被小地图面板压住，
 *        右对齐会被盖掉。
 * @return 本帧是否点了开关（由调用方翻转实际方向并写日志）。
 */
bool ShowVideoInvertRow(bool udp_video_inverted) {
    // 全局缩放
    const float scale = ImGui::GetScale();
    // 行高至少放得下开关
    const float row_height = std::max(ImGui::GetFrameHeight(), 24.0f * scale);
    // 轨道宽度
    const float track_width = 40.0f * scale;
    // 轨道高度
    const float track_height = 20.0f * scale;
    // 胶囊形圆角
    const float track_rounding = track_height * 0.5f;

    // 左侧标题
    const char *title_text = "UDP 画面反转";
    // 右侧状态复述
    const char *state_text = udp_video_inverted ? "已开启" : "已关闭";
    // 标题宽度
    const float title_width = ImGui::CalcTextSize(title_text).x;
    // 状态文字宽度
    const float state_width = ImGui::CalcTextSize(state_text).x;
    // 标题与开关的间距
    const float title_gap = 14.0f * scale;
    // 开关与状态文字的间距
    const float state_gap = 10.0f * scale;
    // 整块控件宽度
    const float control_width = title_width + title_gap + track_width + state_gap + state_width;

    // 行左上角（屏幕坐标）
    const ImVec2 row_pos = ImGui::GetCursorScreenPos();
    // 只把"标题+开关+状态"这一块当热区：点标题也能切换，但不会把整行空白都变成按钮。
    // 按下并抬起才算一次点击，不会拖拽误触
    const bool toggle_requested = ImGui::InvisibleButton("##udp_invert_toggle", ImVec2(control_width, row_height));
    // 鼠标是否落在控件块上
    const bool hovered = ImGui::IsItemHovered();

    // 本窗口绘制列表
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    // 悬停：整块淡高亮，明确"这里能点"
    if (hovered) {
        // 左上角
        draw_list->AddRectFilled(row_pos,
                                 // 右下角
                                 ImVec2(row_pos.x + control_width, row_pos.y + row_height),
                                 // 极淡白
                                 IM_COL32(255, 255, 255, 16),
                                 // 圆角
                                 5.0f * scale,
                                 // 无特殊标志
                                 ImDrawFlags_None);
    }

    // 文字垂直居中
    const float text_y = row_pos.y + (row_height - ImGui::GetTextLineHeight()) * 0.5f;

    // 左侧标题
    // 行首
    draw_list->AddText(ImVec2(row_pos.x, text_y),
                       // 与灵敏度标签同款金色
                       IM_COL32(255, 204, 77, 255),
                       // 标题文字
                       title_text);

    // 拨动开关：紧跟标题，垂直居中
    // 轨道左边界
    const ImVec2 track_min(row_pos.x + title_width + title_gap,
                           // 轨道上边界
                           row_pos.y + (row_height - track_height) * 0.5f);
    // 轨道右/下边界
    const ImVec2 track_max(track_min.x + track_width, track_min.y + track_height);
    // 开：绿色
    const ImU32 track_color = udp_video_inverted
                                      ? (hovered ? IM_COL32(58, 202, 120, 255) : IM_COL32(42, 176, 98, 255))
                                      // 关：深灰蓝
                                      : (hovered ? IM_COL32(62, 74, 92, 255) : IM_COL32(46, 56, 70, 255));
    // 轨道底色
    draw_list->AddRectFilled(track_min, track_max, track_color, track_rounding, ImDrawFlags_None);
    // 描边：深色底上勾出边界
    draw_list->AddRect(track_min,
                       track_max,
                       udp_video_inverted ? IM_COL32(102, 228, 158, 255) : IM_COL32(100, 114, 138, 255),
                       track_rounding,
                       1.0f * scale,
                       ImDrawFlags_None);

    // 滑块半径
    const float knob_radius = track_height * 0.5f - 3.0f * scale;
    // 开：贴右
    const float knob_center_x = udp_video_inverted
                                        ? track_max.x - 3.0f * scale - knob_radius
                                        // 关：贴左
                                        : track_min.x + 3.0f * scale + knob_radius;
    // 滑块圆心
    draw_list->AddCircleFilled(ImVec2(knob_center_x, track_min.y + track_height * 0.5f),
                               // 半径
                               knob_radius,
                               // 近白
                               IM_COL32(238, 243, 250, 255),
                               // 分段数（够圆滑）
                               24);

    // 状态文字：开关右侧，把"开/关"用文字再说一遍，单看滑块也不至于误读
    // 紧接开关右边
    draw_list->AddText(ImVec2(track_max.x + state_gap, text_y),
                       // 开：浅绿
                       udp_video_inverted ? IM_COL32(124, 222, 166, 255)
                                          // 关：灰蓝
                                          : IM_COL32(148, 160, 180, 255),
                       state_text);

    // 返回本帧是否请求翻转
    return toggle_requested;
}


}  // namespace RoboGo::panel::detail
