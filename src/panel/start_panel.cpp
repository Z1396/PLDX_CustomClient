// start_panel.cpp：开局面板总装（登录区、指令行、灵敏度、主按钮与视频方向）。
//
// 数据流：每帧读取 State 与 MqttClient 连接状态，先绘制可滚动的登录/赛前指令区，
// 再绘制固定的灵敏度、视频反转和主操作区；按钮经各子模块调用 CommandActions，
// 本文件只负责组合、显隐和布局，不直接解析或发送 protobuf。
// 布局不变量：所有基准尺寸按 1280×800 设计，实际像素统一乘 ImGui::GetScale()；
// 底部高度用上一帧实测值从内容区扣除，内容区可滚动，底部操作行不参与滚动。
// 身份不变量：服务端 RobotStaticStatus 优先，未到达时使用登录时记录的编号；
// 只有显式点击“进入比赛/进入指挥台”才切换模式，普通赛前指令不改变输入模式。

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

using RoboGo::panel::detail::ShowAmmoAssemblyDeployRow;  // 排布弹药兑换与装配面板。
using RoboGo::panel::detail::ShowDartRow;  // 按身份排布飞镖控制面板。
using RoboGo::panel::detail::ShowMarkerPerformanceRow;  // 排布地图标记与性能选择面板。
using RoboGo::panel::detail::ShowRecoverReviveRow;  // 排布远程回血与复活面板。
using RoboGo::panel::detail::ShowSentryRow;  // 按身份排布哨兵控制面板。
using RoboGo::panel::detail::ShowVideoInvertRow;  // 绘制 UDP 画面反转开关并返回点击事件。

// 本文件私有的样式工厂与身份可见性、灵敏度和主按钮辅助函数。
namespace {

/**
 * @brief 构造"进入比赛/登录"主按钮样式。2027 UI 改版：绿色高饱和实心 + 2px 亮绿描边改为主题 Primary（低饱和青绿 + 0.5px 中性描边），颜色与形状统一由
 *        MakeButtonStyle 按 ButtonVariant::Primary 提供，这里不再额外压栈。
 */
ScopedStyle MakeEnterGameButtonStyle() {
    // 返回样式对象（析构时自动弹栈）
    return MakeButtonStyle(kEnterGameButtonStyle);
}

/**
 * @brief 构造开局面板窗口样式（三级表面中的 surface1 + 12px 圆角 + 18px 内边距）。
 */
ScopedStyle MakeStartPanelWindowStyle() {
    // 使用近不透明的一级表面色、卡片圆角和 18px 基准内边距。
    return MakeWindowStyle(RoboGo::ui::V(RoboGo::ui::WithAlpha(RoboGo::ui::kSurface1, 235)),
                           RoboGo::ui::kRadiusCard, ImVec2(18.0f, 18.0f));  // 第二行参数：卡片圆角和 18×18 基准像素内边距。
}

/**
 * @brief 依据当前 robot_id 计算开局面板各子面板的可见性（不同兵种可用指令不同）。
 * @note 思路：除兵种专属面板外，还要避免"同一功能在多个面板里重复出现"导致版面溢出——哨兵的补弹/回血/复活都走 SentryCtrlCommand，已在"哨兵控制"面板里，就不再显示通用的弹药/回血/复活面板。
 */
StartPanelVisibility GetStartPanelVisibility(const State &state) {
    // 取当前已登录 robot_id
    uint32_t current_robot_id = GetCurrentRobotId(state);
    // 待填充的可见性集合
    StartPanelVisibility visibility;
    // 指挥手不是机器人
    if (is_commander_role()) {
        // 全 false：弹药/回血/复活/哨兵/飞镖都在指挥台里
        return visibility;
    }
    // 是否为哨兵（功能最全，面板最容易挤爆）
    const bool is_sentry = IsOneOf(current_robot_id, 7, 107);
    // 哨兵控制面板（7/107）
    visibility.show_sentry_panel = is_sentry;
    // 重装/步兵可兑换弹药（哨兵见哨兵控制面板）
    visibility.show_ammo_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);
    // 同上可远程回血
    visibility.show_recover_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);
    // 同上可复活
    visibility.show_revive_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);
    // 2027 重装专用装配（模块化 42mm）
    visibility.show_assembly_panel = IsOneOf(current_robot_id, 1, 101);
    // 哨兵/飞镖可地图标记
    visibility.show_marker_panel = IsOneOf(current_robot_id, 7, 8, 107, 108);
    // 重装/步兵性能选项
    visibility.show_robot_performance_options = IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);
    // 哨兵控制方式（自动/半自动）
    visibility.show_sentry_performance_option = is_sentry;
    // 任一存在则显示性能面板
    visibility.show_performance_panel = visibility.show_robot_performance_options || visibility.show_sentry_performance_option;
    // 飞镖为独立系统（8/108）
    visibility.show_dart_panel = IsOneOf(current_robot_id, 8, 108);
    // 重装（沿用 is_hero 变量名）
    visibility.is_hero = IsOneOf(current_robot_id, 1, 101);
    // 返回填充好的可见性集合
    return visibility;
}

/**
 * @brief 渲染鼠标灵敏度滑块行，并把改动实时写回全局设置。
 */
void ShowMouseSensitivityRow() {
    // 顶部留白
    ImGui::Dummy(ImVec2(0.0f, kMouseSensitivityTopGap * ImGui::GetScale()));

    // 不可滚动子窗口
    ScopedChildWindow mouse_sensitivity_row("MouseSensitivityRow",
                                            // 单行高（之前给两行，多出的空白把下面的 UDP 行推远了）
                                            ImVec2(0, RoboGo::panel::EstimateLineHeight()),
                                            // 无边框
                                            false,
                                            // 禁止滚动条（只需两行固定高）
                                            ImGuiWindowFlags_NoScrollbar);

    // 作用域：金色标签样式
    {
        // 金色标签样式
        ScopedStyle label_style = MakeTextColorStyle(ImVec4(1.0f, 0.8f, 0.3f, 1.0f));
        // 标签从行首开始
        ImGui::SetCursorPosX(0);
        // 渲染标签
        ImGui::Text("鼠标灵敏度");
    }   // 结束标签作用域（样式自动弹出）

    // 灵敏度滑块样式
    ScopedStyle slider_style = MakeMouseSensitivitySliderStyle();

    // 读取全局灵敏度
    float mouse_sensitivity = get_mouse_sensitivity();
    // 滑块从标签右侧开始
    ImGui::SameLine(ImGui::CalcTextSize("鼠标灵敏度").x + 10 * ImGui::GetScale());
    // 宽度撑满剩余（负值为填满）
    ImGui::SetNextItemWidth(-10 * ImGui::GetScale());
    // 滑块范围 0.1~5.0
    if (ImGui::SliderFloat("##mouse_sensitivity", &mouse_sensitivity, 0.1f, 5.0f, "%.2f")) {
        // 改动实时写回全局
        set_mouse_sensitivity(mouse_sensitivity);
    }
}

/**
 * @brief 渲染底部主操作按钮：已登录显示"进入比赛"，否则显示"登录"。
 * @note 思路：按钮改为在正常布局流中居中（原来是 SetCursorPos 绝对定位到窗口底部），这样"进入比赛"永远排在内容区之后，不会再被上面的功能面板压住。
 */
void ShowPrimaryActionButton(RoboGo::io::MqttClient &mqtt_client) {
    // 按钮宽度（随缩放）
    float button_width = 200 * ImGui::GetScale();
    // 按钮高度
    float button_height = kPrimaryActionButtonHeight * ImGui::GetScale();
    // 取连接状态
    const auto connection_state = mqtt_client.get_connection_state();
    // 是否已登录
    const bool is_logged_in = connection_state == RoboGo::io::MqttClient::ConnectionState::Connected;

    // 水平居中：按当前行剩余宽度算出左侧偏移，剩余宽度为负（窗口极窄）时不偏移，保证按钮仍可点。
    // 居中所需左偏移
    const float center_offset = (ImGui::GetContentRegionAvail().x - button_width) * 0.5f;
    // 只有放得下才偏移
    if (center_offset > 0.0f) {
        // 左移（在行首基础上加偏移）
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_offset);
    }

    // 已登录且身份是指挥手
    if (is_logged_in && is_commander_role()) {
        // 绿色按钮样式
        ScopedStyle enter_game_button_style = MakeEnterGameButtonStyle();
        // 点击打开指挥台
        if (ImGui::Button("进入指挥台", ImVec2(button_width, button_height))) {
            // 打开指挥台（不进入比赛模式，鼠标保持可见）
            enter_commander_console();
        }
        // 已处理，结束
        return;
    }

    // 已登录：显示"进入比赛"
    if (is_logged_in) {
        // 绿色按钮样式
        ScopedStyle enter_game_button_style = MakeEnterGameButtonStyle();
        // 点击进入比赛
        if (ImGui::Button("进入比赛", ImVec2(button_width, button_height))) {
            // 切换到比赛模式
            enter_game_mode();
        }
        // 副按钮：任何身份都能进指挥台看全局。
        // 为什么不再限制成"指挥手"才能进：指挥台显示的是广播数据，规则里也没有"指挥手"这个编号，
        // 把它绑在 8 号上会让换身份（比如以后改用 7 号）时指挥台直接失效。
        // 位置仍在开局面板（非比赛模式），不会出现"开车时误点导致键鼠停发"。
        // 与主按钮一样水平居中
        if (center_offset > 0.0f) {
            // 复用主按钮的左偏移
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_offset);
        }
        // 2027 UI 改版：主按钮的 Primary 样式作用域覆盖整个 if 块，副按钮会跟着变成绿色实心。
        // 这里显式压一层 Secondary（幽灵按钮），保证一屏只有一个实心主操作。
        ScopedStyle secondary_button_style = MakeButtonStyle(kCompactOptionButtonStyle);
        // 次要入口
        if (ImGui::Button("进入指挥台", ImVec2(button_width, 24.0f * ImGui::GetScale()))) {
            // 打开指挥台
            enter_commander_console();
        }
        // 已处理，结束
        return;
    }   // 结束已登录分支

    // 登录也用绿色样式
    ScopedStyle login_button_style = MakeEnterGameButtonStyle();
    // 点击登录
    if (ImGui::Button("登录", ImVec2(button_width, button_height))) {
        // 校验地址并连接（忽略返回值）
        (void) SubmitLoginSelection(mqtt_client);
    }
}

}  // namespace


/**
 * @brief 开局面板总入口。组织登录区、各赛前指令行、鼠标灵敏度与底部主按钮。仅当未进入比赛时由主窗口调用。
 */
bool StartPanel(const State &state, RoboGo::io::MqttClient &mqtt_client, bool udp_video_inverted) {
    // 联调时可自动登录（未设环境变量则无副作用）
    ApplyDevAutoLogin(mqtt_client);
    // 无导航/装饰/移动/保存
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    // 半透明背景样式
    ScopedStyle window_style = MakeStartPanelWindowStyle();
    // 开窗口（被裁剪则跳过）
    if (!ImGui::Begin("StartPanel", nullptr, window_flags)) {
        // 内容区不可见时仍需配对 End
        ImGui::End();
        // 本帧不渲染直接返回（无翻转请求）
        return false;
    }

    // 是否已登录
    const bool is_logged_in = mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected;
    // 底部固定区（灵敏度 + UDP 反转 + 主按钮）占多高，直接决定内容区还剩多少。
    // 以前是拍一个公式估，估多了内容被白挤、估少了主按钮被窗口裁——改成用上一帧的实测值自校准（首帧才用保守估计）。
    // 上一帧底部固定区的实测高度
    static float measured_footer_height = 0.0f;
    // 首帧兜底估计
    const float footer_height_guess = RoboGo::panel::EstimateLineHeight() * 3.0f + (kPrimaryActionButtonHeight + 26.0f) * ImGui::GetScale();
    // 稳态用实测值
    const float footer_height = measured_footer_height > 0.0f ? measured_footer_height : footer_height_guess;

    // 作用域：可滚动的内容区（登录区 + 各兵种功能面板）
    {
        // 当前剩余高度
        const float available_height = ImGui::GetContentRegionAvail().y;
        // 扣掉底部固定区
        const float content_height = std::max(available_height - footer_height,
                                              // 保底高度，避免窗口过小时内容区被压成 0
                                              120.0f * ImGui::GetScale());
        // 不画滚动条（滚轮仍可滚）：面板横向尚有富余，声明条只会弄脏界面
        ScopedChildWindow content_area("StartPanelContent", ImVec2(0, content_height), false, ImGuiWindowFlags_NoScrollbar);

        // 注：这里以前有一句"小幅溢出就把滚动偏移清零"的钳制，本意是防顶部被顶出去，
        // 但它每帧都会把用户刚滚出的位移拽回去，表现为滚轮一滚界面就抽搐、内容还看不全。
        // 已删除——放得下时本就不会有滚动量，放不下时应当让用户正常滚。

        // 先渲染登录/队伍选择区域。
        ShowTeamRobotSelection(mqtt_client);

        // 已登录后按当前兵种可见性渲染各赛前指令行。
        if (is_logged_in) {
            // 计算当前兵种可见性
            const StartPanelVisibility visibility = GetStartPanelVisibility(state);
            // 弹药/装配行
            ShowAmmoAssemblyDeployRow(state, visibility);
            // 回血/复活行
            ShowRecoverReviveRow(state, visibility);
            // 标记/性能行
            ShowMarkerPerformanceRow(state, visibility);
            // 哨兵控制行
            ShowSentryRow(state, visibility);
            // 飞镖控制行（此前定义了却从未调用，飞镖号登录后看不到面板）
            ShowDartRow(state, visibility.show_dart_panel);
        }   // 结束已登录分支
    }   // 结束内容区作用域（子窗口析构即 EndChild）

    // 底部固定区：灵敏度、UDP 画面反转与"进入比赛/登录"主按钮，始终可见、不会被内容压住。
    // 记录底部固定区起始位置（窗口内相对坐标）
    const float footer_top_y = ImGui::GetCursorPosY();
    // 灵敏度滑块行
    ShowMouseSensitivityRow();
    // UDP 反转开关行
    const bool video_invert_requested = ShowVideoInvertRow(udp_video_inverted);
    // 主操作按钮
    ShowPrimaryActionButton(mqtt_client);
    // 首帧或异常时（起点为 0）不采样
    if (footer_top_y > 0.0f) {
        // 实测高度，供下一帧给内容区让位
        measured_footer_height = ImGui::GetCursorPosY() - footer_top_y;
    }

    // 与 StartPanel 的 Begin 配对，即使内容区提前返回也已在上方单独配对 End。
    ImGui::End();
    // 返回本帧是否请求翻转
    return video_invert_requested;
}
