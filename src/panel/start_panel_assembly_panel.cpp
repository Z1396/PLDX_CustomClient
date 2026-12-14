// start_panel_assembly_panel.cpp：2027 重装装配面板。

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
 * @brief 渲染装配控制面板（输入难度 + 取消/确认装配按钮）。
 * @note 思路：难度输入框；取消/确认按钮依据技术核心状态（basic_state）禁用；确认时把难度随 AssemblyCommand 下发。
 */
void ShowAssemblyPanel(const State &state, float panel_width) {
    // 青蓝色标题子面板
    ScopedTitledPanel assembly_panel("AssemblyPanel", panel_width, "装配控制", ImVec4(0.3f, 0.8f, 1.0f, 1.0f));

    // 取全局装配面板状态
    AssemblyPanelState &assembly_panel_state = GetAssemblyPanelState();
    // 难度输入是否合法
    bool is_valid_assembly_difficulty = false;
    // 解析出的难度等级
    long long assembly_difficulty;
    // 作用域：输入框样式
    {
        // 输入框样式
        ScopedStyle input_style = MakeInputStyle();
        // 渲染并解析难度
        IntegerInputText("请输入装配难度：", &assembly_panel_state.difficulty_str, &is_valid_assembly_difficulty, &assembly_difficulty);
    }   // 结束作用域（样式自动弹出）

    // 与按钮区留白
    ImGui::Spacing();

    // 2027 协议 2.2.21 AssemblyCommand.operation：0=开始兑换、1=确认装配、2=取消装配（2026 的"0=取消"写法已废止）。
    // 2027 协议 TechCoreMotionStateSync.basic_state：1=初始位置(空闲)、2=运动中、3=已到达对应位姿。
    // 是否已收到科技核心状态同步
    const bool has_core_state = state.tech_core_motion_state_sync.has_value();
    // 0 表示未知
    const uint32_t core_basic_state = has_core_state ? state.tech_core_motion_state_sync->basic_state() : 0;
    // 当前可选最高难度
    const uint32_t max_difficulty = has_core_state ? state.tech_core_motion_state_sync->maximum_difficulty_level() : 0;
    // 核心在初始位：允许"开始兑换"
    const bool core_idle = core_basic_state == 1;
    // 流程进行中(运动中/已到位)：允许"取消装配"
    const bool core_in_progress = core_basic_state == 2 || core_basic_state == 3;
    // 核心已到位：允许"确认装配"
    const bool core_ready = core_basic_state == 3;
    // 难度合法性：解析成功、在 1~4 范围内，且不超过服务器给出的最高可选难度。
    const bool difficulty_in_range = is_valid_assembly_difficulty && assembly_difficulty >= 1 &&
                                     assembly_difficulty <= 4 &&
                                     (max_difficulty == 0 || assembly_difficulty <= static_cast<long long>(max_difficulty));
    // 作用域：核心状态提示
    {
        // 默认文案
        const char *core_state_text = "未知";
        // 按协议枚举翻译
        switch (core_basic_state) {
            // 1 = 初始位置
            case 1: core_state_text = "初始位"; break;
            // 2 = 运动中
            case 2: core_state_text = "运动中"; break;
            // 3 = 已到达位姿
            case 3: core_state_text = "已到位"; break;
            // 0/其它 = 未同步
            default: break;
        }
        // 状态/难度/剩余时长压在同一行：面板高度是按行数换来的，多占一行会把下面的三个按钮挤出可视区。
        // 基础部分
        std::string core_line = std::string("核心: ") + core_state_text + "   上限 " + std::to_string(max_difficulty);
        // 四级装配期间服务器才给剩余时长
        if (has_core_state && state.tech_core_motion_state_sync->remain_time_all() > 0) {
            // 追加总剩余
            core_line += "   剩余 " + std::to_string(state.tech_core_motion_state_sync->remain_time_all()) + "s";
        }
        // 一行输出，避免额外占高
        ImGui::TextUnformatted(core_line.c_str());
    }

    // 与按钮区留白
    ImGui::Spacing();

    // 作用域：装配按钮样式
    {
        // 装配按钮样式
        ScopedStyle assembly_button_style = MakeButtonStyle(kAssemblyButtonStyle);

        // 开始兑换(operation=0)：核心空闲且难度合法才可点。注意这不是"取消"，点下去会启动装配流程。
        // 不满足条件时禁用
        ImGui::BeginDisabled(!core_idle || !difficulty_in_range);
        // 开始兑换（operation 0）
        if (ImGui::Button("开始兑换")) {
            // operation 0 = 开始兑换，带难度
            RoboGo::io::CommandActions::Default().Assembly(static_cast<uint32_t>(assembly_difficulty), 0);
        }
        ImGui::EndDisabled();

        // 确认装配同行
        ImGui::SameLine();

        // 确认装配(operation=1)：核心已到位才可点。
        // 不满足条件时禁用
        ImGui::BeginDisabled(!core_ready || !difficulty_in_range);
        // 确认装配（operation 1）
        if (ImGui::Button("确认装配")) {
            // operation 1 = 确认，携带输入解析出的难度
            RoboGo::io::CommandActions::Default().Assembly(static_cast<uint32_t>(assembly_difficulty), 1);
        }
        ImGui::EndDisabled();

        // 取消装配同行
        ImGui::SameLine();

        // 取消装配(operation=2)：只有流程进行中才可点，难度参数无意义填 0。
        // 未开始装配时禁用取消
        ImGui::BeginDisabled(!core_in_progress);
        // 取消装配（operation 2）
        if (ImGui::Button("取消装配")) {
            // operation 2 = 取消装配
            RoboGo::io::CommandActions::Default().Assembly(0, 2);
        }
        ImGui::EndDisabled();
    }
}


/**
 * @brief 渲染远程回血面板。
 * @note 思路：依据经济反馈决定按钮可用性，点击发送 CommonCommand(cmd 6)。
 */

}  // namespace RoboGo::panel::detail
