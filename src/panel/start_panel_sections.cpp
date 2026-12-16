// start_panel_sections.cpp：飞镖、哨兵、弹药与装配面板。
//
// 数据流：飞镖目标/闸门由远端同步覆盖本地意图；哨兵状态与回执只读展示；
// 弹药输入经经济和 Buff 反馈校验后发送 CommonCommand，具体编号按兵种区分。
// 布局不变量：面板宽度由行布局分配，哨兵按钮在窄宽度下保留最小可点宽度；
// 所有基准尺寸按 1280×800 设计并乘 GetScale()，状态文本压缩行数以避开底部区域。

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
using RoboGo::panel::detail::GetCurrentRobotId;  // 引用开局内部共享声明。
using RoboGo::panel::detail::IsOneOf;  // 判断编号是否命中兵种白名单。
using RoboGo::panel::detail::AssemblyPanelState;  // 装配难度输入状态类型。
using RoboGo::panel::detail::GetAssemblyPanelState;  // 取得进程级装配输入状态。
using RoboGo::panel::detail::logged_in_robot_id;  // 登录时记录的本车编号兜底值。
using RoboGo::panel::detail::StartPanelVisibility;  // 各兵种功能面板的可见性集合。
using RoboGo::panel::detail::ButtonFeedback;  // 按钮可用提示与禁用原因。
using RoboGo::panel::detail::TeamRobotSelectionState;  // 队伍与身份选择状态类型。
using RoboGo::panel::detail::MqttServerAddressState;  // MQTT 地址输入及错误状态类型。
using RoboGo::panel::detail::AmmoPanelState;  // 弹药输入状态类型。
using RoboGo::panel::detail::DartPanelState;  // 飞镖目标与闸门状态类型。
using RoboGo::panel::detail::PerformancePanelState;  // 性能选项及远端同步状态类型。
using RoboGo::panel::detail::kPrimaryButtonStyle;  // 通用主按钮视觉样式。
using RoboGo::panel::detail::kCompactOptionButtonStyle;  // 未选中的紧凑选项按钮样式。
using RoboGo::panel::detail::kSelectedRedRobotButtonStyle;  // 红方身份按钮选中样式。
using RoboGo::panel::detail::kSelectedBlueRobotButtonStyle;  // 蓝方身份按钮选中样式。
using RoboGo::panel::detail::kSelectedRedTeamButtonStyle;  // 红方队伍按钮选中样式。
using RoboGo::panel::detail::kSelectedBlueTeamButtonStyle;  // 蓝方队伍按钮选中样式。
using RoboGo::panel::detail::kAssemblyButtonStyle;  // 装配操作按钮样式。
using RoboGo::panel::detail::kRecoverButtonStyle;  // 回血操作按钮样式。
using RoboGo::panel::detail::kReviveButtonStyle;  // 复活操作按钮样式。
using RoboGo::panel::detail::kMarkerButtonStyle;  // 地图标记按钮样式。
using RoboGo::panel::detail::kDartButtonStyle;  // 飞镖操作按钮样式。
using RoboGo::panel::detail::kEnterGameButtonStyle;  // 进入比赛与登录主按钮样式。
using RoboGo::panel::detail::kLogoutButtonStyle;  // 退出登录危险操作样式。
using RoboGo::panel::detail::kPrimaryActionButtonHeight;  // 主操作按钮的基准高度。
using RoboGo::panel::detail::kMouseSensitivityTopGap;  // 灵敏度行上方的基准间距。
using RoboGo::panel::detail::ShowTeamRobotSelection;  // 绘制登录表单或已登录信息区。
using RoboGo::panel::detail::ApplyDevAutoLogin;  // 执行仅开发环境启用的自动登录。
using RoboGo::panel::detail::SubmitLoginSelection;  // 校验地址并提交登录身份和连接参数。
using RoboGo::panel::detail::GetAmmoPanelState;  // 取得弹药输入的共享状态。
using RoboGo::panel::detail::GetDartPanelState;  // 取得并同步飞镖面板状态。
using RoboGo::panel::detail::GetPerformancePanelState;  // 取得并同步性能选择状态。
using RoboGo::panel::detail::SendPerformanceSelection;  // 发送性能选择并抑制短时远端回流。
using RoboGo::panel::detail::ShowLabeledRadioPair;  // 绘制带固定横坐标的双单选选项。

namespace RoboGo::panel::detail {  // 以下函数属于开局面板共享 detail 实现。

/**
 * @brief 渲染飞镖控制面板（目标选择 + 闸门开关 + 确认发射）。
 * @note 思路：5 个目标单选按钮排成两行；切换目标即时下发；开/关闸门与确认发射分别发送 DartCommand。
 *       发射**不再**顺带标记"进入比赛"——进入比赛只由显式的"进入比赛"按钮负责，避免点一下飞镖就把 HUD 顶掉。
 */
void ShowDartPanel(const State &state, float panel_width) {
    // 粉色标题子面板
    ScopedTitledPanel dart_panel("DartPanel", panel_width, "飞镖控制", ImVec4(1.0f, 0.4f, 0.8f, 1.0f));
    // 文本对齐到内边距
    ImGui::AlignTextToFramePadding();

    // 取（并同步远端）飞镖面板状态
    DartPanelState &dart_panel_state = GetDartPanelState(state);

    // "目标:" 标签宽度 + 偏移
    float offset_from_start_x = ImGui::CalcTextSize("目标:").x + 10 * ImGui::GetScale();
    // 渲染标签
    ImGui::Text("目标:");
    // 单选按钮从标签右侧开始
    ImGui::SameLine(offset_from_start_x);
    // 记录首行单选按钮起始 X
    float target_row_start_x = ImGui::GetCursorPosX();
    // 记录首行起始 Y
    float target_row_start_y = ImGui::GetCursorPosY();
    // 两行之间的小间距
    float compact_row_gap = 2.0f * ImGui::GetScale();

    // 遍历 5 个目标
    for (uint32_t i = 0; i < kDartTargetNames.size(); i++) {
        // 第 4 个起换到第二行
        if (i == 3) {
            // 下移一行
            ImGui::SetCursorPosY(target_row_start_y + ImGui::GetFrameHeight() + compact_row_gap);
            // 回到行首 X
            ImGui::SetCursorPosX(target_row_start_x);
        // 同一行内后续项
        } else if (i != 0) {
            // 与上一个间隔 10px
            ImGui::SameLine(0, 10);
        }
        // 单选：是否选中该目标
        if (ImGui::RadioButton(kDartTargetNames[i], dart_panel_state.target_id == (i + 1))) {
            // 更新本地目标（1 基）
            dart_panel_state.target_id = i + 1;
            // 切换目标即时下发
            RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, false);
        }
    }

    // 与目标行留白
    ImGui::Spacing();

    // 飞镖按钮样式
    ScopedStyle dart_button_style = MakeButtonStyle(kDartButtonStyle);

    // 按钮文案随闸门状态切换
    if (ImGui::Button(dart_panel_state.open ? "关闭闸门" : "开启闸门")) {
        // 本地翻转闸门意图
        dart_panel_state.open = !dart_panel_state.open;
        // 下发闸门开关
        RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, false);
    }

    // 确认发射与闸门按钮同行
    ImGui::SameLine();

    // 计算确认发射可用性反馈
    ButtonFeedback launch_feedback = GetDartLaunchFeedback(state);
    // 悬停提示/禁用
    if (ButtonWithTooltip("确认发射", launch_feedback.valid_tooltip, launch_feedback.disabled_reason)) {
        // 确认发射（不再顺带切比赛模式）
        RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, true);
    }
}


/**
 * @brief 渲染飞镖面板（2027 起本行仅保留飞镖）。
 */
void ShowDartRow(const State &state, bool show_dart_panel) {
    // 行布局工具
    ShowPanelRow("DartRow", 6.0f, {
            // 飞镖面板渲染回调
            {.visible = show_dart_panel, .render = [&](float width) { ShowDartPanel(state, width); }},
    });  // 结束飞镖行参数列表。
}

/**
 * @brief 渲染哨兵控制面板（状态显示 + 补给/复活/姿态三组按钮）。
 * @note 思路：原先 11 个按钮挤成"一行 5 个 + 一行 6 个"，在半个面板宽度下直接横向溢出、还会压到窗口底部的"进入比赛"按钮上。现在按功能分两行、按钮宽度按可用宽度自适应均分。
 */
void ShowSentryPanel(const State &state, float panel_width) {
    // 紫色标题子面板
    ScopedTitledPanel sentry_panel("SentryPanel", panel_width, "哨兵控制", ImVec4(0.9f, 0.6f, 1.0f, 1.0f));

    // 状态与回执压成一行：面板高度是按行数换来的，多一行就会把下面的按钮挤出可视区。
    // 待显示的状态文本
    std::string status_line;
    // 已收到哨兵状态
    if (state.sentry_status_sync.has_value()) {
        // 取状态引用
        const auto &sync = *state.sentry_status_sync;
        // 姿态中文名
        const char *posture = sync.posture_id() == 1 ? "进攻" : sync.posture_id() == 2 ? "防御" : sync.posture_id() == 3 ? "移动" : "未知";
        status_line = std::string("姿态: ") + posture +  // 先拼接姿态文本。
                      std::string("  弱化: ") + (sync.is_weakened() ? "是" : "否") +  // 追加弱化状态“是/否”。
                      // 姿态/弱化/强化
                      std::string("  强化: ") + (sync.is_powered() ? "是" : "否");
    // 尚未同步
    } else {
        // 占位文案
        status_line = "哨兵状态: 等待同步";
    }
    // 有上一指令回执
    if (state.sentry_ctrl_result.has_value()) {
        status_line += std::string("   上一条 ") + std::to_string(state.sentry_ctrl_result->command_id()) +  // 追加上一条哨兵指令的 command_id。
                       // 指令号→结果码
                       "→" + std::to_string(state.sentry_ctrl_result->result_code());
    }
    // 有真实状态时用普通色，否则灰色
    if (state.sentry_status_sync.has_value()) {
        // 状态行
        ImGui::Text("%s", status_line.c_str());
    // 无状态
    } else {
        // 灰色占位
        ImGui::TextDisabled("%s", status_line.c_str());
    }

    // 与按钮区留白
    ImGui::Spacing();
    // 复用主按钮样式
    ScopedStyle sentry_style = MakeButtonStyle(kPrimaryButtonStyle);

    // 按钮间距
    const float item_spacing = ImGui::GetStyle().ItemSpacing.x;
    // 本行可用宽度
    const float available_width = ImGui::GetContentRegionAvail().x;
    // 一行按 6 个按钮均分；窄面板下保底 72px（宁可换行也不把按钮压成点不动的细条）。
    const float button_width = std::max(72.0f * ImGui::GetScale(), (available_width - item_spacing * 5.0f) / 6.0f);
    // 统一按钮尺寸（高度自适应）
    const ImVec2 button_size(button_width, 0.0f);

    // 第一行：补给与复活（对应 SentryCtrlCommand 1 / 3 / 4 / 5 / 6）。
    // 补血点补弹
    if (ImGui::Button("补弹", button_size)) RoboGo::io::CommandActions::Default().Sentry(1);
    ImGui::SameLine();  // 补弹后下一个按钮同行。
    // 远程补弹
    if (ImGui::Button("远程补弹", button_size)) RoboGo::io::CommandActions::Default().Sentry(3);
    ImGui::SameLine();  // 远程补弹后下一个按钮同行。
    // 远程回血
    if (ImGui::Button("远程回血", button_size)) RoboGo::io::CommandActions::Default().Sentry(4);
    ImGui::SameLine();  // 远程回血后下一个按钮同行。
    // 确认复活
    if (ImGui::Button("确认复活", button_size)) RoboGo::io::CommandActions::Default().Sentry(5);
    ImGui::SameLine();  // 确认复活后下一个按钮同行。
    // 花金币立即复活
    if (ImGui::Button("金币复活", button_size)) RoboGo::io::CommandActions::Default().Sentry(6);

    // 第二行：姿态与强化姿态（对应 SentryCtrlCommand 7~12）。
    // 切换进攻姿态
    if (ImGui::Button("进攻", button_size)) RoboGo::io::CommandActions::Default().Sentry(7);
    ImGui::SameLine();  // 进攻后下一个按钮同行。
    // 切换防御姿态
    if (ImGui::Button("防御", button_size)) RoboGo::io::CommandActions::Default().Sentry(8);
    ImGui::SameLine();  // 防御后下一个按钮同行。
    // 切换移动姿态
    if (ImGui::Button("移动", button_size)) RoboGo::io::CommandActions::Default().Sentry(9);
    ImGui::SameLine();  // 移动后下一个按钮同行。
    // 强化进攻
    if (ImGui::Button("强化进攻", button_size)) RoboGo::io::CommandActions::Default().Sentry(10);
    ImGui::SameLine();  // 强化进攻后下一个按钮同行。
    // 强化防御
    if (ImGui::Button("强化防御", button_size)) RoboGo::io::CommandActions::Default().Sentry(11);
    ImGui::SameLine();  // 强化防御后下一个按钮同行。
    // 强化移动
    if (ImGui::Button("强化移动", button_size)) RoboGo::io::CommandActions::Default().Sentry(12);
}

/**
 * @brief 把哨兵面板单独排成一行。
 */
void ShowSentryRow(const State &state, const StartPanelVisibility &visibility) {
    // 行布局（标题 + 状态 + 两行按钮）
    ShowPanelRow("SentryRow", 5.0f, {
            // 哨兵面板回调
            {.visible = visibility.show_sentry_panel, .render = [&](float width) { ShowSentryPanel(state, width); }},
    });  // 结束哨兵行参数列表。
}

/**
 * @brief 渲染弹药兑换面板（输入允许发弹量 + 兑换/远程兑换按钮）。
 * @note 思路：数字输入框解析发量；两按钮依据补给区/经济/英雄计价反馈决定是否可用，兑换发送 CommonCommand(cmd 1/2)，远程兑换发送 cmd 5。
 */
void ShowAmmoPanel(const State &state, float panel_width, bool is_hero) {
    // 绿色标题子面板
    ScopedTitledPanel ammo_panel("AmmoPanel", panel_width, "弹药兑换", ImVec4(0.3f, 1.0f, 0.3f, 1.0f));

    // 取全局弹药面板状态
    AmmoPanelState &ammo_panel_state = GetAmmoPanelState();
    // 输入是否合法
    bool is_valid_ammo;
    // 解析出的发弹量
    long long ammo;
    // 作用域：输入框样式
    {
        // 输入框样式
        ScopedStyle input_style = MakeInputStyle();
        // 渲染并解析输入
        IntegerInputText("请输入允许发弹量：", &ammo_panel_state.ammo_str, &is_valid_ammo, &ammo);
    }   // 结束作用域（样式自动弹出）

    // 与按钮区留白
    ImGui::Spacing();

    // 本地兑换反馈
    ButtonFeedback ammo_feedback = GetAmmoExchangeFeedback(state, is_valid_ammo, ammo, is_hero);
    // 远程兑换反馈
    ButtonFeedback remote_ammo_feedback = GetRemoteAmmoExchangeFeedback(state, is_valid_ammo, ammo, is_hero);

    // 作用域：按钮样式
    {
        // 主按钮样式
        ScopedStyle ammo_button_style = MakeButtonStyle(kPrimaryButtonStyle);
        // 本地兑换
        if (ButtonWithTooltip("兑换允许发弹量", ammo_feedback.valid_tooltip, ammo_feedback.disabled_reason)) {
            // 重装42mm用cmd2 / 步兵哨兵17mm用cmd1（2027修正）
            RoboGo::io::CommandActions::Default().Common(is_hero ? 2 : 1, static_cast<uint32_t>(ammo));
        }
        // 远程兑换同行
        ImGui::SameLine();
        // 远程兑换按钮（提示/禁用由反馈决定）
        if (ButtonWithTooltip("远程兑换", remote_ammo_feedback.valid_tooltip, remote_ammo_feedback.disabled_reason)) {
            // 远程兑换指令 cmd5
            RoboGo::io::CommandActions::Default().Common(5);
        }
    }
    // 把禁用原因直接写在按钮下面：灰按钮点击没反应时，操作手不必悬停或翻文档就知道卡在哪。
    // 只占一行（优先报本地兑换的原因），面板行高按 5 行预留，正好容得下。
    // 本地兑换不可用
    if (ammo_feedback.disabled_reason != nullptr) {
        // 直接给出原因
        ImGui::TextDisabled("兑换允许发弹量不可用：%s", ammo_feedback.disabled_reason);
    // 本地可用但远程不可用
    } else if (remote_ammo_feedback.disabled_reason != nullptr) {
        // 给出远程兑换的原因
        ImGui::TextDisabled("远程兑换不可用：%s", remote_ammo_feedback.disabled_reason);
    }   // 结束禁用原因判断
}


}  // namespace RoboGo::panel::detail
