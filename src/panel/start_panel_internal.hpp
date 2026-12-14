// start_panel_internal.hpp：StartPanel 子模块共享的内部状态、样式与函数声明。
//
// 目的：把开局面板拆成登录、经济/装配等独立翻译单元后，仍共享同一份
// 选择态/输入态与视觉样式，不引入额外的全局单例。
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
inline uint32_t logged_in_robot_id = 0;

// 登录面板可选身份（2027：重装 / 步兵3 / 步兵4 / 指挥手）。
inline constexpr std::array<const char *, 4> kLoginRobotNames = {
        RoboGo::app::robot_registry::kRobotTypes[0].standalone,
        RoboGo::app::robot_registry::kRobotTypes[2].standalone,
        RoboGo::app::robot_registry::kRobotTypes[3].standalone,
        "指挥手"};
inline constexpr int kCommanderLoginSlot = 3;
inline constexpr float kLoginStatusGap = 4.0f;
inline constexpr float kLoginSectionGap = 8.0f;
inline constexpr float kLoginMqttInputTopMargin = 4.0f;
inline constexpr float kPrimaryActionButtonHeight = 30.0f;
inline constexpr float kLoginTeamButtonHeight = kPrimaryActionButtonHeight;
inline constexpr float kLoginRobotButtonHeight = kPrimaryActionButtonHeight;
inline constexpr float kLoginPanelBottomPadding = 12.0f;
inline constexpr float kMouseSensitivityTopGap = 8.0f;
inline constexpr std::string_view kDefaultMqttPort = "3333";

inline uint32_t GetCurrentRobotId(const State &state) {
    if (state.robot_static_status.has_value()) {
        return state.robot_static_status->robot_id();
    }
    return logged_in_robot_id;
}

template <typename... Ids>
bool IsOneOf(const uint32_t robot_id, Ids... ids) {
    return ((robot_id == static_cast<uint32_t>(ids)) || ...);
}

// 开局面板中各子面板的可见性集合，由当前 robot_id 决定。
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
struct ButtonFeedback {
    std::string valid_tooltip;
    const char *disabled_reason = nullptr;
};

struct TeamRobotSelectionState {
    // 0=红队，1=蓝队
    int selected_team = 0;
    // kLoginRobotNames 下标
    int selected_robot = 0;
};

struct MqttServerAddressState {
    std::string input = "127.0.0.1:3333";
    std::string error_message;
    bool initialized = false;
};

struct AmmoPanelState {
    std::string ammo_str = "10";
};

struct AssemblyPanelState {
    std::string difficulty_str = "3";
};

struct DartPanelState {
    uint32_t target_id = 1;
    bool open = false;
};

struct PerformancePanelState {
    uint32_t shooter = std::numeric_limits<uint32_t>::max();
    uint32_t chassis = std::numeric_limits<uint32_t>::max();
    uint32_t sentry_control = std::numeric_limits<uint32_t>::max();
    std::chrono::steady_clock::time_point last_handled_remote_sync =
            std::chrono::steady_clock::time_point::min();
    std::chrono::steady_clock::time_point ignore_remote_sync_until =
            std::chrono::steady_clock::time_point::min();
};

// 跨文件共用的按钮样式。
inline const ButtonStyle kPrimaryButtonStyle = {
        ImVec4(0.2f, 0.6f, 1.0f, 0.8f), ImVec4(0.3f, 0.7f, 1.0f, 1.0f),
        ImVec4(0.1f, 0.5f, 0.9f, 1.0f)};
inline const ButtonStyle kCompactOptionButtonStyle = {
        ImVec4(0.16f, 0.2f, 0.26f, 0.95f), ImVec4(0.2f, 0.24f, 0.31f, 1.0f),
        ImVec4(0.12f, 0.16f, 0.22f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f};
inline const ButtonStyle kSelectedRedRobotButtonStyle = {
        ImVec4(0.84f, 0.26f, 0.26f, 0.9f), ImVec4(0.92f, 0.34f, 0.34f, 1.0f),
        ImVec4(0.74f, 0.18f, 0.18f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
inline const ButtonStyle kSelectedBlueRobotButtonStyle = {
        ImVec4(0.2f, 0.6f, 1.0f, 0.9f), ImVec4(0.28f, 0.68f, 1.0f, 1.0f),
        ImVec4(0.14f, 0.5f, 0.92f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
inline const ButtonStyle kSelectedRedTeamButtonStyle = {
        ImVec4(0.88f, 0.28f, 0.28f, 0.92f), ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
        ImVec4(0.78f, 0.2f, 0.2f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
inline const ButtonStyle kSelectedBlueTeamButtonStyle = {
        ImVec4(0.18f, 0.52f, 0.98f, 0.92f), ImVec4(0.26f, 0.6f, 1.0f, 1.0f),
        ImVec4(0.12f, 0.42f, 0.9f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        ButtonVariant::Selected};
inline const ButtonStyle kAssemblyButtonStyle = {
        ImVec4(0.3f, 0.8f, 1.0f, 0.8f), ImVec4(0.4f, 0.9f, 1.0f, 1.0f),
        ImVec4(0.2f, 0.7f, 0.9f, 1.0f)};
inline const ButtonStyle kRecoverButtonStyle = {
        ImVec4(1.0f, 0.3f, 0.3f, 0.8f), ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
        ImVec4(0.9f, 0.2f, 0.2f, 1.0f)};
inline const ButtonStyle kReviveButtonStyle = {
        ImVec4(1.0f, 1.0f, 0.3f, 0.8f), ImVec4(1.0f, 1.0f, 0.4f, 1.0f),
        ImVec4(0.9f, 0.9f, 0.2f, 1.0f)};
inline const ButtonStyle kMarkerButtonStyle = {
        ImVec4(1.0f, 0.6f, 0.2f, 0.8f), ImVec4(1.0f, 0.7f, 0.3f, 1.0f),
        ImVec4(0.9f, 0.5f, 0.1f, 1.0f)};
inline const ButtonStyle kDartButtonStyle = {
        ImVec4(1.0f, 0.4f, 0.8f, 0.8f), ImVec4(1.0f, 0.5f, 0.9f, 1.0f),
        ImVec4(0.9f, 0.3f, 0.7f, 1.0f)};
inline const ButtonStyle kEnterGameButtonStyle = {
        ImVec4(0.0f, 0.8f, 0.4f, 0.9f), ImVec4(0.0f, 1.0f, 0.5f, 1.0f),
        ImVec4(0.0f, 0.6f, 0.3f, 1.0f), ImVec2(0.0f, 0.0f), 8.0f,
        ButtonVariant::Primary};
inline const ButtonStyle kLogoutButtonStyle = {
        ImVec4(0.78f, 0.30f, 0.28f, 1.0f), ImVec4(0.86f, 0.36f, 0.34f, 1.0f),
        ImVec4(0.66f, 0.24f, 0.22f, 1.0f), ImVec2(10.0f, 6.0f),
        RoboGo::ui::kRadiusControl, ButtonVariant::Danger};

// 登录模块（定义在 start_panel_login.cpp）。
TeamRobotSelectionState &GetTeamRobotSelectionState();
MqttServerAddressState &GetMqttServerAddressState(RoboGo::io::MqttClient &mqtt_client);
const char *GetLoginConnectionStateText(RoboGo::io::MqttClient::ConnectionState connection_state);
ImVec4 GetLoginConnectionStateColor(RoboGo::io::MqttClient::ConnectionState connection_state);
std::string TrimAsciiWhitespace(std::string_view text);
bool ParseMqttServerEndpoint(const std::string &input, std::string &host, std::string &port,
                             std::string &error_message);
bool SubmitLoginSelection(RoboGo::io::MqttClient &mqtt_client);
float GetLoginPanelHeight(RoboGo::io::MqttClient::ConnectionState connection_state);
void ShowLoginStatus(RoboGo::io::MqttClient::ConnectionState connection_state);
void ShowLoginTeamSelection(TeamRobotSelectionState &selection_state);
void ShowLoginRobotSelection(TeamRobotSelectionState &selection_state);
void ShowMqttServerEndpointInput(RoboGo::io::MqttClient &mqtt_client);
void ShowLogoutPanel(RoboGo::io::MqttClient &mqtt_client);
void ShowTeamRobotSelection(RoboGo::io::MqttClient &mqtt_client);
void ApplyDevAutoLogin(RoboGo::io::MqttClient &mqtt_client);

// 弹药/飞镖/性能面板状态与选择控件（定义在 start_panel_login_state.cpp，供 start_panel.cpp 使用）。
AmmoPanelState &GetAmmoPanelState();
DartPanelState &GetDartPanelState(const State &state);
PerformancePanelState &GetPerformancePanelState(const State &state);
void SendPerformanceSelection(PerformancePanelState &performance_state);
bool ShowLabeledRadioPair(const char *label, float first_option_x, float second_option_x,
                          const char *first_option_label, uint32_t first_value,
                          const char *second_option_label, uint32_t second_value,
                          uint32_t &selected_value);
bool ShowCompactSelectionButton(const char *label, bool is_selected, const ButtonStyle &selected_style,
                                const ImVec2 &size);

// 装配浮层（定义在 start_panel_assembly.cpp）。
AssemblyPanelState &GetAssemblyPanelState();
bool ShowAssemblyOverlayImpl(const State &state, RoboGo::io::MqttClient &mqtt_client);

// 按钮/经济反馈（定义在 start_panel_common.cpp）。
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
bool ShowVideoInvertRow(bool udp_video_inverted);

}  // namespace RoboGo::panel::detail
