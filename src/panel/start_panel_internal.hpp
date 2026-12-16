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

// 按钮视觉样式类型，内部各面板共用同一套布局工具。
using RoboGo::panel::ButtonStyle;
// 按钮语义层级，决定 Primary/Selected/Danger 等主题映射。
using RoboGo::panel::ButtonVariant;

// 登录时选择的本机 robot_id；服务器 RobotStaticStatus 到达前作为兜底。
// 只在登录成功时写入一次，之后以服务端下发值为准（见 GetCurrentRobotId）。
inline uint32_t logged_in_robot_id = 0;

// 登录面板可选身份（2027：重装 / 步兵3 / 步兵4 / 指挥手）。
// 数组下标即 TeamRobotSelectionState::selected_robot 的取值，下标 3 为指挥手。
inline constexpr std::array<const char *, 4> kLoginRobotNames = {
        RoboGo::app::robot_registry::kRobotTypes[0].standalone,  // 登录槽位 0：注册表中的重装名称。
        RoboGo::app::robot_registry::kRobotTypes[2].standalone,  // 登录槽位 1：注册表中的步兵 3 名称。
        RoboGo::app::robot_registry::kRobotTypes[3].standalone,  // 登录槽位 2：注册表中的步兵 4 名称。
        "指挥手"};  // 登录槽位 3：指挥手，使用独立角色标志。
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
inline constexpr float kLoginRobotButtonHeight = kPrimaryActionButtonHeight;  // 机器人按钮高度与主操作按钮一致。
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
    // 服务端静态状态是权威身份，到达后优先使用。
    if (state.robot_static_status.has_value()) {
        // 返回协议中的实际 robot_id，包含红蓝方编号。
        return state.robot_static_status->robot_id();
    }
    // 尚未收到权威状态时，使用本次登录选择的身份；未登录则为 0。
    return logged_in_robot_id;
}

// 折叠表达式：robot_id 等于任一给定编号即返回 true，用于可见性判断的编号白名单。
template <typename... Ids>
bool IsOneOf(const uint32_t robot_id, Ids... ids) {  // ids 为编译期展开的候选编号包。
    // 一元折叠展开为逐编号相等判断，任一命中即为 true。
    return ((robot_id == static_cast<uint32_t>(ids)) || ...);
}

// 开局面板中各子面板的可见性集合，由当前 robot_id 决定（见 start_panel.cpp 的 GetStartPanelVisibility）。
// show_ammo/recover/revive：经济与救援面板（非哨兵的地面兵种）；
// show_assembly：装配面板（仅重装）；show_marker：地图标记面板（哨兵/飞镖）；
// show_dart：飞镖面板；is_hero 沿用旧命名，实际表示重装（robot_id 1/101）；
// show_performance_panel 由 show_robot_performance_options 与 show_sentry_performance_option 取或得到。
struct StartPanelVisibility {
    // 是否显示弹药兑换与远程兑换。
    bool show_ammo_panel = false;
    // 是否显示远程回血。
    bool show_recover_panel = false;
    // 是否显示免费确认复活与金币立即复活。
    bool show_revive_panel = false;
    // 是否显示重装装配控制。
    bool show_assembly_panel = false;
    // 是否显示地图标记入口和哨兵包含项。
    bool show_marker_panel = false;
    // 是否显示整个性能选择容器。
    bool show_performance_panel = false;
    // 是否显示飞镖目标、闸门和发射控制。
    bool show_dart_panel = false;
    // 是否显示哨兵专属控制。
    bool show_sentry_panel = false;
    // 是否为重装（1/101）；旧名称 hero 同时控制弹药计价与性能文案。
    bool is_hero = false;
    // 是否显示发射机构与底盘性能选项。
    bool show_robot_performance_options = false;
    // 是否显示哨兵自动/半自动选项。
    bool show_sentry_performance_option = false;
};

// 按钮反馈：可用时的提示，以及禁用原因（nullptr 表示可用）。
// valid_tooltip 仅在可用时展示（如价格说明）；disabled_reason 非空时按钮置灰并作为禁用提示。
struct ButtonFeedback {
    // 按钮可用时悬停展示的说明，例如预计金币消耗。
    std::string valid_tooltip;
    // 非空表示禁用按钮并把该字符串作为禁用原因；nullptr 表示可用。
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
    // 输入框原文，允许暂时为空或非法，编辑时不做强制规范化。
    std::string input = "127.0.0.1:3333";
    // 最近一次解析或连接提示之外的地址校验错误；空串表示无解析错误。
    std::string error_message;
    // 是否已用 MqttClient 当前 endpoint 初始化，避免每帧覆盖用户输入。
    bool initialized = false;
};

// 弹药兑换输入框的文本状态（用字符串保存，输入过程为空/非法时也能给出反馈）。
struct AmmoPanelState {
    // 允许发弹量的十进制文本，默认 10；合法性在每帧解析时重新判定。
    std::string ammo_str = "10";
};

// 装配难度输入框文本（默认 "3" 档；合法区间由调用方校验）。
struct AssemblyPanelState {
    // 装配难度文本，默认 3；实际发送前校验 1~4 和服务器上限。
    std::string difficulty_str = "3";
};

// 飞镖面板状态：target_id 为可打击目标编号（1~5，见 start_panel_sections.cpp 的 kDartTargetNames），
// open 为闸门开关的本地选择（下发后以服务端 DartSelectTargetStatus 为准）。
struct DartPanelState {
    // 当前目标编号，协议与界面均使用 1~5。
    uint32_t target_id = 1;
    // 本地闸门意图；收到远端同步后会被实际开关状态覆盖。
    bool open = false;
};

// 性能设置面板状态：三个选择值用 uint32 max 表示「未选择」；
// last_handled_remote_sync 用于去重已采纳的远端同步，ignore_remote_sync_until 在本地下发后短暂忽略回流，
// 避免刚下发的选项被旧数据覆盖。
struct PerformancePanelState {
    // 发射机构选项；uint32 最大值表示尚未选择/同步。
    uint32_t shooter = std::numeric_limits<uint32_t>::max();
    // 底盘选项；uint32 最大值表示尚未选择/同步。
    uint32_t chassis = std::numeric_limits<uint32_t>::max();
    // 哨兵控制选项；uint32 最大值表示尚未选择/同步。
    uint32_t sentry_control = std::numeric_limits<uint32_t>::max();
    // 已处理的最新远端同步时间戳，用于拒绝重复或旧消息。
    std::chrono::steady_clock::time_point last_handled_remote_sync =
            // 最小时间点保证首条有效同步一定更新。
            std::chrono::steady_clock::time_point::min();
    // 本地下发后的远端回流抑制截止时间，此前不采用远端选项覆盖。
    std::chrono::steady_clock::time_point ignore_remote_sync_until =
            // 最小时间点表示初始不处于抑制期。
            std::chrono::steady_clock::time_point::min();
};

// 跨文件共用的按钮样式：常态/悬停/按下三色，可选内边距、圆角与层级（ButtonVariant）。
// 登录等主操作按钮（蓝）。
inline const ButtonStyle kPrimaryButtonStyle = {
        // 常态蓝、悬停浅蓝。
        ImVec4(0.2f, 0.6f, 1.0f, 0.8f), ImVec4(0.3f, 0.7f, 1.0f, 1.0f),
        // 按下时使用深蓝。
        ImVec4(0.1f, 0.5f, 0.9f, 1.0f)};
// 紧凑选项按钮（深灰底、小内边距）。
inline const ButtonStyle kCompactOptionButtonStyle = {
        // 常态深灰、悬停稍亮。
        ImVec4(0.16f, 0.2f, 0.26f, 0.95f), ImVec4(0.2f, 0.24f, 0.31f, 1.0f),
        // 按下进一步压暗。
        ImVec4(0.12f, 0.16f, 0.22f, 1.0f),
        // 水平/垂直内边距与 7px 基准圆角。
        ImVec2(10.0f, 6.0f), 7.0f};
// 登录页选中的红方机器人（Selected 层级）。
inline const ButtonStyle kSelectedRedRobotButtonStyle = {
        // 红方选中态的常态与悬停色。
        ImVec4(0.84f, 0.26f, 0.26f, 0.9f), ImVec4(0.92f, 0.34f, 0.34f, 1.0f),
        // 按下时的暗红色。
        ImVec4(0.74f, 0.18f, 0.18f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        // 声明为 Selected 层级，交由主题补充选中语义。
        ButtonVariant::Selected};
// 登录页选中的蓝方机器人（Selected 层级）。
inline const ButtonStyle kSelectedBlueRobotButtonStyle = {
        // 蓝方选中态的常态与悬停色。
        ImVec4(0.2f, 0.6f, 1.0f, 0.9f), ImVec4(0.28f, 0.68f, 1.0f, 1.0f),
        // 按下时的深蓝色。
        ImVec4(0.14f, 0.5f, 0.92f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        // 与红方身份按钮使用相同 Selected 层级。
        ButtonVariant::Selected};
// 登录页选中的红方队伍（Selected 层级）。
inline const ButtonStyle kSelectedRedTeamButtonStyle = {
        // 红队按钮常态与悬停色，略区别于身份按钮。
        ImVec4(0.88f, 0.28f, 0.28f, 0.92f), ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
        // 红队按钮按下色。
        ImVec4(0.78f, 0.2f, 0.2f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        // Selected 层级保留统一选中描边/状态。
        ButtonVariant::Selected};
// 登录页选中的蓝方队伍（Selected 层级）。
inline const ButtonStyle kSelectedBlueTeamButtonStyle = {
        // 蓝队按钮常态与悬停色。
        ImVec4(0.18f, 0.52f, 0.98f, 0.92f), ImVec4(0.26f, 0.6f, 1.0f, 1.0f),
        // 蓝队按钮按下色。
        ImVec4(0.12f, 0.42f, 0.9f, 1.0f), ImVec2(10.0f, 6.0f), 7.0f,
        // Selected 层级与红队一致。
        ButtonVariant::Selected};
// 装配确认按钮（青色）。
inline const ButtonStyle kAssemblyButtonStyle = {
        // 青色常态与悬停色。
        ImVec4(0.3f, 0.8f, 1.0f, 0.8f), ImVec4(0.4f, 0.9f, 1.0f, 1.0f),
        // 青色按下色。
        ImVec4(0.2f, 0.7f, 0.9f, 1.0f)};
// 回血按钮（红色）。
inline const ButtonStyle kRecoverButtonStyle = {
        // 红色常态与悬停色。
        ImVec4(1.0f, 0.3f, 0.3f, 0.8f), ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
        // 深红按下色。
        ImVec4(0.9f, 0.2f, 0.2f, 1.0f)};
// 复活按钮（黄色）。
inline const ButtonStyle kReviveButtonStyle = {
        // 黄色常态与悬停色。
        ImVec4(1.0f, 1.0f, 0.3f, 0.8f), ImVec4(1.0f, 1.0f, 0.4f, 1.0f),
        // 暗黄按下色。
        ImVec4(0.9f, 0.9f, 0.2f, 1.0f)};
// 地图标记按钮（橙色）。
inline const ButtonStyle kMarkerButtonStyle = {
        // 橙色常态与悬停色。
        ImVec4(1.0f, 0.6f, 0.2f, 0.8f), ImVec4(1.0f, 0.7f, 0.3f, 1.0f),
        // 深橙按下色。
        ImVec4(0.9f, 0.5f, 0.1f, 1.0f)};
// 飞镖发射按钮（品红）。
inline const ButtonStyle kDartButtonStyle = {
        // 品红常态与悬停色。
        ImVec4(1.0f, 0.4f, 0.8f, 0.8f), ImVec4(1.0f, 0.5f, 0.9f, 1.0f),
        // 深品红按下色。
        ImVec4(0.9f, 0.3f, 0.7f, 1.0f)};
// 进入比赛主按钮（绿色、Primary 层级、8px 圆角）。
inline const ButtonStyle kEnterGameButtonStyle = {
        // 绿色常态与高亮悬停色。
        ImVec4(0.0f, 0.8f, 0.4f, 0.9f), ImVec4(0.0f, 1.0f, 0.5f, 1.0f),
        // 深绿按下色。
        ImVec4(0.0f, 0.6f, 0.3f, 1.0f), ImVec2(0.0f, 0.0f), 8.0f,
        // Primary 层级由主题统一主按钮边框等细节。
        ButtonVariant::Primary};
// 退出登录按钮（红色、Danger 层级、主题圆角）。
inline const ButtonStyle kLogoutButtonStyle = {
        // 低饱和红常态与悬停色。
        ImVec4(0.78f, 0.30f, 0.28f, 1.0f), ImVec4(0.86f, 0.36f, 0.34f, 1.0f),
        // 更深的按下色。
        ImVec4(0.66f, 0.24f, 0.22f, 1.0f), ImVec2(10.0f, 6.0f),
        // 使用控件主题圆角与 Danger 层级。
        RoboGo::ui::kRadiusControl, ButtonVariant::Danger};

// 登录模块（定义在 start_panel_login.cpp）。
// 登录选择态为进程级单例，首次调用时构造。
// 返回进程内唯一的队伍/身份选择状态。
TeamRobotSelectionState &GetTeamRobotSelectionState();
// 地址输入状态：首次调用时用 MqttClient 当前 endpoint 填充，缺省 127.0.0.1:3333。
// 返回地址输入状态；首次访问时从 MQTT 客户端当前 endpoint 初始化。
MqttServerAddressState &GetMqttServerAddressState(RoboGo::io::MqttClient &mqtt_client);
// 连接状态 → 中文文案 / 状态色（登录状态行使用）。
// 将空闲/连接中/已连接/失败映射为登录状态中文文案。
const char *GetLoginConnectionStateText(RoboGo::io::MqttClient::ConnectionState connection_state);
// 将同一连接状态映射为灰/黄/绿/红提示色。
ImVec4 GetLoginConnectionStateColor(RoboGo::io::MqttClient::ConnectionState connection_state);
// 去掉首尾 ASCII 空白，供地址输入解析前预处理。
std::string TrimAsciiWhitespace(std::string_view text);
// 解析 host:port；失败时把原因写入 error_message 并返回 false。
// 解析并规范化 host/port；支持可选 tcp:// 与 [IPv6]:port，失败返回 false 并写错误。
bool ParseMqttServerEndpoint(const std::string &input, std::string &host, std::string &port,
                             std::string &error_message);  // error_message 同时作为失败原因出参。
// 应用登录选择：持久化地址、设置 MQTT 端点与 client_id、写入 logged_in_robot_id 与指挥手角色；成功返回 true。
bool SubmitLoginSelection(RoboGo::io::MqttClient &mqtt_client);
// 按连接状态估算登录子面板所需高度（已连接时只显示退出按钮，更矮）。
// 按文本行、按钮、间距和 DPI 估算登录表单高度，作为实测前的首帧兜底。
float GetLoginPanelHeight(RoboGo::io::MqttClient::ConnectionState connection_state);
// 绘制“连接状态”标签和带颜色的当前状态文案。
void ShowLoginStatus(RoboGo::io::MqttClient::ConnectionState connection_state);
// 绘制红/蓝队等宽选择按钮，并把点击结果写回 selection_state。
void ShowLoginTeamSelection(TeamRobotSelectionState &selection_state);
// 绘制当前队伍下的身份按钮，并把选中槽位写回 selection_state。
void ShowLoginRobotSelection(TeamRobotSelectionState &selection_state);
// 绘制地址输入、本地/比赛快捷切换及解析或连接错误提示。
void ShowMqttServerEndpointInput(RoboGo::io::MqttClient &mqtt_client);
// 已登录后的退出按钮与队伍/机器人信息展示。
// 绘制已连接状态下的退出登录按钮；清空 client_id 触发断开。
void ShowLogoutPanel(RoboGo::io::MqttClient &mqtt_client);
// 绘制登录区容器，并按上一帧实测内容高度避免固定高度裁切末行。
void ShowTeamRobotSelection(RoboGo::io::MqttClient &mqtt_client);
// 开发模式自动登录：仅首次生效，读取环境变量 ROBOGO_DEV_ROBOT_ID（未设置则跳过）。
void ApplyDevAutoLogin(RoboGo::io::MqttClient &mqtt_client);

// 弹药/飞镖/性能面板状态与选择控件（定义在 start_panel_login_state.cpp，供 start_panel.cpp 使用）。
// 性能选择变化时由 SendPerformanceSelection 统一下发，并在 5s 内忽略远端回流。
// 返回进程内唯一的弹药输入状态。
AmmoPanelState &GetAmmoPanelState();
// 返回飞镖状态，并用本帧远端目标/闸门同步更新本地值。
DartPanelState &GetDartPanelState(const State &state);
// 返回性能选择状态，按时间戳和本地静默窗口处理远端同步。
PerformancePanelState &GetPerformancePanelState(const State &state);
// 将 shooter/chassis/sentry_control 打包为性能指令并标记 5 秒回流抑制。
void SendPerformanceSelection(PerformancePanelState &performance_state);
// 单行「标签 + 两个互斥选项」控件；返回 true 表示本帧选项发生变化。
bool ShowLabeledRadioPair(const char *label, float first_option_x, float second_option_x,
                          const char *first_option_label, uint32_t first_value,  // 第一个选项的显示文案和协议值参数。
                          const char *second_option_label, uint32_t second_value,  // 第二个选项的显示文案。
                          uint32_t &selected_value);  // 第二个选项值及当前选中值引用。
// 紧凑选择按钮；返回是否被点击。选中时套用 selected_style。
bool ShowCompactSelectionButton(const char *label, bool is_selected, const ButtonStyle &selected_style,
                                const ImVec2 &size);  // size 由登录区等宽布局计算。

// 装配浮层（定义在 start_panel_assembly.cpp）。
// 返回 true 表示浮层本帧仍打开；关闭动作由内部处理。
// 返回开局输入框和比赛浮层共享的装配难度状态。
AssemblyPanelState &GetAssemblyPanelState();
// 处理重装 F1 浮层、键盘选档和装配指令，返回浮层是否打开。
bool ShowAssemblyOverlayImpl(const State &state, RoboGo::io::MqttClient &mqtt_client);

// 按钮/经济反馈（定义在 start_panel_common.cpp）。
// ButtonWithTooltip 在禁用时用 disable_reason 置灰并提示；其余 Get*Feedback 只做条件判定、不绘制。
// 绘制可禁用按钮；禁用时显示原因，可用时显示价格等提示，返回本帧点击。
bool ButtonWithTooltip(const char *label, const std::string &valid_tooltip,
                       const char *disable_reason);  // disable_reason 为空时按钮可用。
// 绘制标签和十进制输入框，并输出整串解析结果与合法性。
void IntegerInputText(const char *label, std::string *str, bool *is_valid, long long *value);
// 构造带禁用原因的反馈。
ButtonFeedback MakeDisabledFeedback(const char *reason);
// 构造“将消耗 N 金币”的可用反馈。
ButtonFeedback MakePriceFeedback(uint32_t price);
// 检查经济状态是否存在且余额足够支付 price。
ButtonFeedback GetEconomyFeedback(const State &state, uint32_t price);
// 校验本地弹药兑换的补给区 Buff、发量与兵种计价。
ButtonFeedback GetAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo,
                                       bool is_hero);  // is_hero 决定 42mm/17mm 指令与计价分支。
// 校验远程弹药兑换的发量倍数与经济负担。
ButtonFeedback GetRemoteAmmoExchangeFeedback(const State &state, bool is_valid_ammo,
                                             long long ammo, bool is_hero);  // ammo 为解析后的发弹量，is_hero 影响倍数规则。
// 根据比赛倒计时计算远程回血价格并检查经济。
ButtonFeedback GetRecoverFeedback(const State &state);
// 检查复活待定、读条完成和免费复活资格。
ButtonFeedback GetConfirmReviveFeedback(const State &state);
// 检查金币复活资格、费用和当前经济。
ButtonFeedback GetInstantReviveFeedback(const State &state);
// 检查飞镖同步是否存在以及闸门是否已开启。
ButtonFeedback GetDartLaunchFeedback(const State &state);

// 赛前指令面板（定义在 start_panel_sections.cpp / start_panel_rows.cpp）。
// 绘制飞镖目标、闸门开关和确认发射控件。
void ShowDartPanel(const State &state, float panel_width);
// 用单行容器承载飞镖面板，并按身份决定是否可见。
void ShowDartRow(const State &state, bool show_dart_panel);
// 绘制哨兵状态、回执和补给/复活/姿态/强化按钮。
void ShowSentryPanel(const State &state, float panel_width);
// 用单行容器承载哨兵面板。
void ShowSentryRow(const State &state, const StartPanelVisibility &visibility);
// 绘制弹药输入、本地/远程兑换及禁用原因。
void ShowAmmoPanel(const State &state, float panel_width, bool is_hero);
// 绘制重装难度输入、核心状态和开始/确认/取消按钮。
void ShowAssemblyPanel(const State &state, float panel_width);
// 绘制远程回血按钮及经济禁用提示。
void ShowRecoverPanel(const State &state, float panel_width);
// 绘制免费确认复活和金币立即复活按钮。
void ShowRevivePanel(const State &state, float panel_width);
// 绘制地图标记模式开关和是否包含哨兵的选项。
void ShowMarkerPanel(float panel_width);
// 绘制发射机构、底盘和哨兵性能单选项，变化时立即下发。
void ShowPerformancePanel(const State &state, float panel_width, bool is_hero,
                          bool show_robot_performance_options,  // 控制发射机构/底盘选项是否绘制。
                          bool show_sentry_performance_option);  // 控制哨兵自动/半自动选项是否绘制。
// 将弹药和装配面板按可见性组合成一行。
void ShowAmmoAssemblyDeployRow(const State &state, const StartPanelVisibility &visibility);
// 将回血和复活面板按可见性组合成一行。
void ShowRecoverReviveRow(const State &state, const StartPanelVisibility &visibility);
// 将地图标记和性能面板按可见性组合成一行。
void ShowMarkerPerformanceRow(const State &state, const StartPanelVisibility &visibility);
// 返回本帧是否点击了 UDP 画面反转开关（由调用方翻转方向并写日志）。
bool ShowVideoInvertRow(bool udp_video_inverted);

}  // namespace RoboGo::panel::detail
