// start_panel_assembly_panel.cpp：2027 重装装配面板。
//
// 数据流：AssemblyPanelState 保存难度文本，TechCoreMotionStateSync 提供核心状态、
// 难度上限和剩余时间；三个按钮分别发送开始兑换、确认装配和取消装配。
// 不变量：只有核心状态与难度同时满足条件才允许开始/确认，取消仅在流程中可用；
// 面板宽度由行布局分配，基准 1280×800，间距与尺寸遵循统一 DPI 缩放。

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

// 开局各子面板共享的内部实现命名空间。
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
                                     // 协议难度固定为 1~4 档。
                                     assembly_difficulty <= 4 &&
                                     // 上限为 0 表示尚未给出限制，否则不得超过服务器值。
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
        // 恢复后续控件的禁用状态。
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
        // 恢复后续控件的禁用状态。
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
        // 结束取消按钮的禁用作用域。
        ImGui::EndDisabled();
    }
}


/**
 * @brief 渲染远程回血面板。
 * @note 思路：依据经济反馈决定按钮可用性，点击发送 CommonCommand(cmd 6)。
 */

}  // namespace RoboGo::panel::detail
