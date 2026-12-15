// start_panel_internal.hpp：StartPanel 子模块共享的内部状态、样式与函数声明。
//
// 目的：把开局面板拆成登录、经济/装配等独立翻译单元后，仍共享同一份
// 选择态/输入态与视觉样式，不引入额外的全局单例。
// 约定：常量均为 1280 基准下的像素值，使用处自行乘 ImGui::GetScale()；
//       登录选择态等可变状态通过 Get*State() 访问（实例定义在各子 cpp 中）。
#pragma once

#include <pch.hpp>
#include "app/robot_registry.hpp"
#include "io/mqtt_client.hpp"
#include "main_window.hpp"
#include "panel/panel_layout.hpp"
// kRadiusControl
#include "ui/theme.hpp"

namespace RoboGo::panel::detail {

using RoboGo::panel::ButtonStyle;
using RoboGo::panel::ButtonVariant;

// 登录时选择的本机 robot_id；服务器 RobotStaticStatus 到达前作为兜底。
// 只在登录成功时写入一次，之后以服务端下发值为准（见 GetCurrentRobotId）。
inline uint32_t logged_in_robot_id = 0;

// 登录面板可选身份（2027：重装 / 步兵3 / 步兵4 / 指挥手）。
// 数组下标即 TeamRobotSelectionState::selected_robot 的取值，下标 3 为指挥手。
inline constexpr std::array<const char *, 4> kLoginRobotNames = {
        RoboGo::app::robot_registry::kRobotTypes[0].standalone,
        RoboGo::app::robot_registry::kRobotTypes[2].standalone,
        RoboGo::app::robot_registry::kRobotTypes[3].standalone,
        "指挥手"};
// 指挥手在 kLoginRobotNames 中的下标，登录时据此切换指挥手角色。
inline constexpr int kCommanderLoginSlot = 3;
// MQTT 地址输入框与下方队伍选择之间的垂直间距（基准像素）。
inline constexpr float kLoginStatusGap = 4.0f;
// 各区块（连接状态/地址/队伍/机器人）之间的垂直间距（基准像素）。
inline constexpr float kLoginSectionGap = 8.0f;
// 「MQTT 服务端」标题与地址输入框之间的顶部留白（基准像素）。
inline constexpr float kLoginMqttInputTopMargin = 4.0f;
// 主操作按钮（登录/进入比赛等）高度（基准像素），登录页按钮沿用同值。
inline constexpr float kPrimaryActionButtonHeight = 30.0f;
// 登录页队伍/机器人按钮高度，与主操作按钮齐平。
inline constexpr float kLoginTeamButtonHeight = kPrimaryActionButtonHeight;
inline constexpr float kLoginRobotButtonHeight = kPrimaryActionButtonHeight;
// 登录面板内容区底部的额外留白（基准像素）。
inline constexpr float kLoginPanelBottomPadding = 12.0f;
// 鼠标灵敏度滑块与其上方内容的间隔（基准像素）。
inline constexpr float kMouseSensitivityTopGap = 8.0f;
// 输入框未写端口时使用的默认 MQTT 端口（字符串，原样拼进 host:port）。
inline constexpr std::string_view kDefaultMqttPort = "3333";

/**
 * @brief 取当前本机 robot_id。
 * @return RobotStaticStatus 到达后以其为准，否则回退到登录时选择的 logged_in_robot_id。
 * @note 该值决定各子面板可见性（见 GetStartPanelVisibility）；服务端数据到达后可能从登录值"跳变"到真实编号。
 */
inline uint32_t GetCurrentRobotId(const State &state) {
    if (state.robot_static_status.has_value()) {
        return state.robot_static_status->robot_id();
    }
    return logged_in_robot_id;
}

// 折叠表达式：robot_id 等于任一给定编号即返回 true，用于可见性判断的编号白名单。
template <typename... Ids>
bool IsOneOf(const uint32_t robot_id, Ids... ids) {
    return ((robot_id == static_cast<uint32_t>(ids)) || ...);
}

// 开局面板中各子面板的可见性集合，由当前 robot_id 决定（见 start_panel.cpp 的 GetStartPanelVisibility）。
// show_ammo/recover/revive：经济与救援面板（非哨兵的地面兵种）；
// show_assembly：装配面板（仅重装）；show_marker：地图标记面板（哨兵/飞镖）；
// show_dart：飞镖面板；is_hero 沿用旧命名，实际表示重装（robot_id 1/101）；
// show_performance_panel 由 show_robot_performance_options 与 show_sentry_performance_option 取或得到。
struct StartPanelVisibility {
    bool show_ammo_panel = false;
    bool show_recover_panel = false;
    bool show_revive_panel = false;
    bool show_assembly_panel = false;
    bool show_marker_panel = false;
    bool show_performance_panel = false;
    bool show_dart_panel = false;
    bool show_sentry_panel = false;
    bool is_hero = false;
    bool show_robot_performance_options = false;
    bool show_sentry_performance_option = false;
};

// 按钮反馈：可用时的提示，以及禁用原因（nullptr 表示可用）。
// valid_tooltip 仅在可用时展示（如价格说明）；disabled_reason 非空时按钮置灰并作为禁用提示。
struct ButtonFeedback {
    std::string valid_tooltip;
    const char *disabled_reason = nullptr;
};

// 登录面板的队伍/机器人选择态；selected_robot 是 kLoginRobotNames 下标，与 robot_id 不是同一编号体系。
struct TeamRobotSelectionState {
    // 0=红队，1=蓝队
    int selected_team = 0;
    // kLoginRobotNames 下标
    int selected_robot = 0;
};

// MQTT 地址输入框状态：input 为用户原始输入（host:port），error_message 为解析失败原因；
// initialized=false 表示尚未用配置/默认值填充过，首次显示时补全。
struct MqttServerAddressState {
    std::string input = "127.0.0.1:3333";
    std::string error_message;
    bool initialized = false;
};

// 弹药兑换输入框的文本状态（用字符串保存，输入过程为空/非法时也能给出反馈）。
struct AmmoPanelState {
    std::string ammo_str = "10";
};

// 装配难度输入框文本（默认 "3" 档；合法区间由调用方校验）。
struct AssemblyPanelState {
    std::string difficulty_str = "3";
};

// 飞镖面板状态：target_id 为可打击目标编号（1~5，见 start_panel_sections.cpp 的 kDartTargetNames），
// open 为闸门开关的本地选择（下发后以服务端 DartSelectTargetStatus 为准）。
struct DartPanelState {
    uint32_t target_id = 1;
    bool open = false;
};

// 性能设置面板状态：三个选择值用 uint32 max 表示「未选择」；
// last_handled_remote_sync 用于去重已采纳的远端同步，ignore_remote_sync_until 在本地下发后短暂忽略回流，
// 避免刚下发的选项被旧数据覆盖。
struct PerformancePanelState {
    uint32_t shooter = std::numeric_limits<uint32_t>::max();
    uint32_t chassis = std::numeric_limits<uint32_t>::max();
    uint32_t sentry_control = std::numeric_limits<uint32_t>::max();
    std::chrono::steady_clock::time_point last_handled_remote_sync =
            std::chrono::steady_clock::time_point::min();
    std::chrono::steady_clock::time_point ignore_remote_sync_until =
            std::chrono::steady_clock::time_point::min();
};

// 跨文件共用的按钮样式：常态/悬停/按下三色，可选内边距、圆角与层级（ButtonVariant）。
// 登录等主操作按钮（蓝）。
inline const ButtonStyle kPrimaryButtonStyle = {
        ImVec4(0.2f, 0.6f, 1.0f, 0.8f), ImVec4(0.3f, 0.7f, 1.0f, 1.0f),
        ImVec4(0.1f, 0.5f, 0.9f, 1.0f)};
// 紧凑选项按钮（深灰底、小内边距）。
inline const ButtonStyle kCompactOptionButtonStyle = {
        ImVec4(0.16f, 0.2f, 0.26f, 0.95f), ImVec4(0.2f, 0.24f, 0.31f, 1.0f),
        ImVec4(0.12f, 0.16f, 0.22f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f};
// 登录页选中的红方机器人（Selected 层级）。
inline const ButtonStyle kSelectedRedRobotButtonStyle = {
        ImVec4(0.84f, 0.26f, 0.26f, 0.9f), ImVec4(0.92f, 0.34f, 0.34f, 1.0f),
        ImVec4(0.74f, 0.18f, 0.18f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
// 登录页选中的蓝方机器人（Selected 层级）。
inline const ButtonStyle kSelectedBlueRobotButtonStyle = {
        ImVec4(0.2f, 0.6f, 1.0f, 0.9f), ImVec4(0.28f, 0.68f, 1.0f, 1.0f),
        ImVec4(0.14f, 0.5f, 0.92f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
// 登录页选中的红方队伍（Selected 层级）。
inline const ButtonStyle kSelectedRedTeamButtonStyle = {
        ImVec4(0.88f, 0.28f, 0.28f, 0.92f), ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
        ImVec4(0.78f, 0.2f, 0.2f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
// 登录页选中的蓝方队伍（Selected 层级）。
inline const ButtonStyle kSelectedBlueTeamButtonStyle = {
        ImVec4(0.18f, 0.52f, 0.98f, 0.92f), ImVec4(0.26f, 0.6f, 1.0f, 1.0f),
        ImVec4(0.12f, 0.42f, 0.9f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
// 装配确认按钮（青色）。
inline const ButtonStyle kAssemblyButtonStyle = {
        ImVec4(0.3f, 0.8f, 1.0f, 0.8f), ImVec4(0.4f, 0.9f, 1.0f, 1.0f),
        ImVec4(0.2f, 0.7f, 0.9f, 1.0f)};
// 回血按钮（红色）。
inline const ButtonStyle kRecoverButtonStyle = {
        ImVec4(1.0f, 0.3f, 0.3f, 0.8f), ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
        ImVec4(0.9f, 0.2f, 0.2f, 1.0f)};
// 复活按钮（黄色）。
inline const ButtonStyle kReviveButtonStyle = {
        ImVec4(1.0f, 1.0f, 0.3f, 0.8f), ImVec4(1.0f, 1.0f, 0.4f, 1.0f),
        ImVec4(0.9f, 0.9f, 0.2f, 1.0f)};
// 地图标记按钮（橙色）。
inline const ButtonStyle kMarkerButtonStyle = {
        ImVec4(1.0f, 0.6f, 0.2f, 0.8f), ImVec4(1.0f, 0.7f, 0.3f, 1.0f),
        ImVec4(0.9f, 0.5f, 0.1f, 1.0f)};
// 飞镖发射按钮（品红）。
inline const ButtonStyle kDartButtonStyle = {
        ImVec4(1.0f, 0.4f, 0.8f, 0.8f), ImVec4(1.0f, 0.5f, 0.9f, 1.0f),
        ImVec4(0.9f, 0.3f, 0.7f, 1.0f)};
// 进入比赛主按钮（绿色、Primary 层级、8px 圆角）。
inline const ButtonStyle kEnterGameButtonStyle = {
        ImVec4(0.0f, 0.8f, 0.4f, 0.9f), ImVec4(0.0f, 1.0f, 0.5f, 1.0f),
        ImVec4(0.0f, 0.6f, 0.3f, 1.0f), ImVec2(0.0f, 0.0f), 8.0f,
        ButtonVariant::Primary};
// 退出登录按钮（红色、Danger 层级、主题圆角）。
inline const ButtonStyle kLogoutButtonStyle = {
        ImVec4(0.78f, 0.30f, 0.28f, 1.0f), ImVec4(0.86f, 0.36f, 0.34f, 1.0f),
        ImVec4(0.66f, 0.24f, 0.22f, 1.0f), ImVec2(10.0f, 6.0f),
        RoboGo::ui::kRadiusControl, ButtonVariant::Danger};

// 登录模块（定义在 start_panel_login.cpp）。
// 登录选择态为进程级单例，首次调用时构造。
TeamRobotSelectionState &GetTeamRobotSelectionState();
// 地址输入状态：首次调用时用 MqttClient 当前 endpoint 填充，缺省 127.0.0.1:3333。
MqttServerAddressState &GetMqttServerAddressState(RoboGo::io::MqttClient &mqtt_client);
// 连接状态 → 中文文案 / 状态色（登录状态行使用）。
const char *GetLoginConnectionStateText(RoboGo::io::MqttClient::ConnectionState connection_state);
ImVec4 GetLoginConnectionStateColor(RoboGo::io::MqttClient::ConnectionState connection_state);
// 去掉首尾 ASCII 空白，供地址输入解析前预处理。
std::string TrimAsciiWhitespace(std::string_view text);
// 解析 host:port；失败时把原因写入 error_message 并返回 false。
bool ParseMqttServerEndpoint(const std::string &input, std::string &host, std::string &port,
                             std::string &error_message);
// 应用登录选择：持久化地址、设置 MQTT 端点与 client_id、写入 logged_in_robot_id 与指挥手角色；成功返回 true。
bool SubmitLoginSelection(RoboGo::io::MqttClient &mqtt_client);
// 按连接状态估算登录子面板所需高度（已连接时只显示退出按钮，更矮）。
float GetLoginPanelHeight(RoboGo::io::MqttClient::ConnectionState connection_state);
void ShowLoginStatus(RoboGo::io::MqttClient::ConnectionState connection_state);
void ShowLoginTeamSelection(TeamRobotSelectionState &selection_state);
void ShowLoginRobotSelection(TeamRobotSelectionState &selection_state);
void ShowMqttServerEndpointInput(RoboGo::io::MqttClient &mqtt_client);
// 已登录后的退出按钮与队伍/机器人信息展示。
void ShowLogoutPanel(RoboGo::io::MqttClient &mqtt_client);
void ShowTeamRobotSelection(RoboGo::io::MqttClient &mqtt_client);
// 开发模式自动登录：仅首次生效，读取环境变量 ROBOGO_DEV_ROBOT_ID（未设置则跳过）。
void ApplyDevAutoLogin(RoboGo::io::MqttClient &mqtt_client);

// 弹药/飞镖/性能面板状态与选择控件（定义在 start_panel_login_state.cpp，供 start_panel.cpp 使用）。
// 性能选择变化时由 SendPerformanceSelection 统一下发，并在 5s 内忽略远端回流。
AmmoPanelState &GetAmmoPanelState();
DartPanelState &GetDartPanelState(const State &state);
PerformancePanelState &GetPerformancePanelState(const State &state);
void SendPerformanceSelection(PerformancePanelState &performance_state);
// 单行「标签 + 两个互斥选项」控件；返回 true 表示本帧选项发生变化。
bool ShowLabeledRadioPair(const char *label, float first_option_x, float second_option_x,
                          const char *first_option_label, uint32_t first_value,
                          const char *second_option_label, uint32_t second_value,
                          uint32_t &selected_value);
// 紧凑选择按钮；返回是否被点击。选中时套用 selected_style。
bool ShowCompactSelectionButton(const char *label, bool is_selected, const ButtonStyle &selected_style,
                                const ImVec2 &size);

// 装配浮层（定义在 start_panel_assembly.cpp）。
// 返回 true 表示浮层本帧仍打开；关闭动作由内部处理。
AssemblyPanelState &GetAssemblyPanelState();
bool ShowAssemblyOverlayImpl(const State &state, RoboGo::io::MqttClient &mqtt_client);

// 按钮/经济反馈（定义在 start_panel_common.cpp）。
// ButtonWithTooltip 在禁用时用 disable_reason 置灰并提示；其余 Get*Feedback 只做条件判定、不绘制。
bool ButtonWithTooltip(const char *label, const std::string &valid_tooltip,
                       const char *disable_reason);
void IntegerInputText(const char *label, std::string *str, bool *is_valid, long long *value);
ButtonFeedback MakeDisabledFeedback(const char *reason);
ButtonFeedback MakePriceFeedback(uint32_t price);
ButtonFeedback GetEconomyFeedback(const State &state, uint32_t price);
ButtonFeedback GetAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo,
                                       bool is_hero);
ButtonFeedback GetRemoteAmmoExchangeFeedback(const State &state, bool is_valid_ammo,
                                             long long ammo, bool is_hero);
ButtonFeedback GetRecoverFeedback(const State &state);
ButtonFeedback GetConfirmReviveFeedback(const State &state);
ButtonFeedback GetInstantReviveFeedback(const State &state);
ButtonFeedback GetDartLaunchFeedback(const State &state);

// 赛前指令面板（定义在 start_panel_sections.cpp / start_panel_rows.cpp）。
void ShowDartPanel(const State &state, float panel_width);
void ShowDartRow(const State &state, bool show_dart_panel);
void ShowSentryPanel(const State &state, float panel_width);
void ShowSentryRow(const State &state, const StartPanelVisibility &visibility);
void ShowAmmoPanel(const State &state, float panel_width, bool is_hero);
void ShowAssemblyPanel(const State &state, float panel_width);
void ShowRecoverPanel(const State &state, float panel_width);
void ShowRevivePanel(const State &state, float panel_width);
void ShowMarkerPanel(float panel_width);
void ShowPerformancePanel(const State &state, float panel_width, bool is_hero,
                          bool show_robot_performance_options,
                          bool show_sentry_performance_option);
void ShowAmmoAssemblyDeployRow(const State &state, const StartPanelVisibility &visibility);
void ShowRecoverReviveRow(const State &state, const StartPanelVisibility &visibility);
void ShowMarkerPerformanceRow(const State &state, const StartPanelVisibility &visibility);
// 返回本帧是否点击了 UDP 画面反转开关（由调用方翻转方向并写日志）。
bool ShowVideoInvertRow(bool udp_video_inverted);

}  // namespace RoboGo::panel::detail
