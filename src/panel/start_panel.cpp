// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_stdlib.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
#include "start_panel.hpp"
#include "start_panel_internal.hpp"
#include "app/config.hpp"   // 应用级配置：登录成功后把 MQTT 地址持久化，下次启动免手输
#include "app/number_parser.hpp"   // 无异常整数解析（from_chars + std::expected）
#include "keyboard_mouse_state_manager.hpp"   // 标记模式开关（is_marker_mode/enter_marker_mode 等）的声明
#include "logging/logging.hpp"   // spdlog 日志宏（SPDLOG_INFO/DEBUG/WARN/ERROR）
#include "io/command_actions.hpp"  // UI 动作门面（不再直接依赖 command_sender）
#include "panel_layout.hpp"   // 面板布局与样式工具（ScopedStyle、ShowPanelRow、ButtonStyle 等）
#include "ui/theme.hpp"        // 2027 统一视觉令牌
#include "app/robot_registry.hpp"  // 集中机器人 ID / 槽位枚举常量（kLoginRobotIds 等）
namespace {   // 匿名命名空间：以下常量与辅助函数仅本翻译单元可见

// 开局面板内部实现：包含样式常量、各子面板绘制与赛前指令发送逻辑。

using RoboGo::panel::ButtonStyle;                       // 按钮样式结构体（常态/悬停/按下三色 + 内边距 + 圆角 + 层级）
using RoboGo::panel::ButtonVariant;                     // 按钮层级（Secondary / Selected / Primary / Danger）
using RoboGo::panel::DrawPanelTitle;                     // 绘制带颜色的面板标题（文字 + 分隔线 + 间距）
using RoboGo::panel::MakeButtonStyle;                    // 按 ButtonStyle 构造按钮样式
using RoboGo::panel::MakeInputStyle;                     // 构造输入框样式
using RoboGo::panel::MakeMouseSensitivitySliderStyle;    // 构造鼠标灵敏度滑块样式
using RoboGo::panel::MakeTextColorStyle;                 // 构造仅修改文字颜色的样式
using RoboGo::panel::MakeWindowStyle;                    // 构造窗口背景/圆角/内边距样式
using RoboGo::panel::ScopedChildWindow;                  // RAII 子窗口封装（构造 BeginChild、析构 EndChild）
using RoboGo::panel::ScopedStyle;                        // RAII 样式栈封装（析构统一 Pop）
using RoboGo::panel::ScopedTitledPanel;                  // 带标题的命名子面板
using RoboGo::panel::ShowPanelRow;                       // 一行多面板横向排布工具

using RoboGo::app::robot_registry::kLoginRobotIds;  // 集中定义的机器人 ID 表（见 app/robot_registry.hpp）

// 飞镖可打击目标名（与 target_id 1~5 一一对应）。
constexpr std::array<const char *, 5> kDartTargetNames = {
        "前哨站",   // target_id 1：前哨站
        "基地固定目标",   // target_id 2：基地固定目标
        "基地随机固定目标",   // target_id 3：基地随机固定目标
        "基地随机移动目标",   // target_id 4：基地随机移动目标
        "基地末端移动目标",   // target_id 5：基地末端移动目标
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

/**
 * @brief 判断当前机器人当前是否处于指定类型的激活 Buff 中（用于按钮可用性判断）。
 * @note 注意：现场 Buff 的 robot_id 存在三种写法，必须都认，否则会出现「官方选手端能买、自定义终端一直灰」的假阴性：1) 与登录 ID 完全一致（3 / 103）；2)
 *        红蓝编号混用（登录 103，Buff 发 3，或反过来）；3) 区域型 Buff 用 0 表示「不绑定具体机器人」。
 */
bool HasActiveBuff(const State &state, uint32_t buff_type) {
    const uint32_t current_robot_id = GetCurrentRobotId(state);       // 取当前 robot_id
    const auto belongs_to_us = [current_robot_id](uint32_t buff_robot_id) {
        if (buff_robot_id == 0) {                                     // 区域型 Buff：不绑定具体机器人
            return true;
        }
        if (current_robot_id == 0) {                                  // 未登录时无法判断归属
            return false;
        }
        return buff_robot_id == current_robot_id                      // 精确匹配
               || (buff_robot_id % 100) == (current_robot_id % 100);  // 红蓝编号混用兜底
    };
    // 遍历当前生效的 Buff 列表，是否存在"属于我方且该类型"的激活 Buff。
    return std::ranges::any_of(state.active_buffs, [buff_type, &belongs_to_us](const BuffWithTimestamp &buff_entry) {
        return buff_entry.buff.buff_type() == buff_type && belongs_to_us(buff_entry.buff.robot_id());
    });
}

/**
 * @brief 带标签的纯数字输入框，并同步解析出整数值与合法性标志。
 * @note 思路：先渲染标签与输入框，再用 strtoll 解析整串；末尾指针指向 '\0' 表示整串均为数字则合法。
 */
void IntegerInputText(const char *label, std::string *str, bool *is_valid, long long *value) {
    ImGui::AlignTextToFramePadding();                                // 文本垂直对齐到输入框内边距，视觉更整齐
    ImGui::Text("%s", label);                                        // 渲染标签文字
    ImGui::SameLine();                                               // 让输入框紧跟在标签之后（同一行）
    ImGui::InputText("", str, ImGuiInputTextFlags_CharsDecimal);     // 仅允许十进制字符的输入框，绑定到 str
    char *endPtr;                                                    // strtoll 解析结束后的尾指针
    *value = std::strtoll(str->c_str(), &endPtr, 10);                // 以十进制解析整串为 long long
    *is_valid = *endPtr == '\0';                                     // 尾指针指向 '\0' 表示整串全是数字，合法
}

/**
 * @brief 渲染带禁用状态与悬停提示的按钮。
 * @note 思路：当 disable_reason 非空时禁用按钮；悬停时若有禁用原因则显示原因，否则显示有效提示文案；返回是否被点击。
 */
bool ButtonWithTooltip(const char *label, const std::string &valid_tooltip, const char *disable_reason) {
    ImGui::BeginDisabled(disable_reason != nullptr);                  // 存在禁用原因时禁用按钮（置灰不可点）
    bool is_clicked = ImGui::Button(label);                          // 渲染按钮并记录本次点击
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {        // 鼠标悬停在该按钮上
        if (disable_reason != nullptr) {                             // 禁用态：显示被禁用的原因
            ImGui::SetTooltip("%s", disable_reason);   // 禁用态：显示不可用的原因
        } else if (!valid_tooltip.empty()) {                         // 可用态：显示有效提示文案
            ImGui::SetTooltip("%s", valid_tooltip.c_str());   // 可用态：显示有效提示文案
        }
    }
    return is_clicked;                                               // 返回该按钮本次是否被点击
}   // 结束 ButtonWithTooltip（返回本次是否点击）


/**
 * @brief 构造一个"因某原因被禁用"的按钮反馈。
 */
ButtonFeedback MakeDisabledFeedback(const char *reason) {
    ButtonFeedback feedback;                                         // 默认构造（valid_tooltip 为空）
    feedback.disabled_reason = reason;                               // 记录禁用原因
    return feedback;                                                 // 返回仅含禁用原因的反馈
}

/**
 * @brief 构造一个提示"将消耗 N 金币"的有效按钮反馈。
 */
ButtonFeedback MakePriceFeedback(uint32_t price) {
    ButtonFeedback feedback;                                         // 默认构造（disabled_reason 为空=可用）
    feedback.valid_tooltip = "将消耗" + std::to_string(price) + "金币"; // 拼接"将消耗 N 金币"提示文案
    return feedback;                                                 // 返回含有效提示的反馈
}

/**
 * @brief 根据当前经济判断是否买得起指定价格的指令，返回相应反馈。
 * @note 思路：无经济信息则禁用；剩余经济不足则禁用；否则给出消耗金币提示。
 */
ButtonFeedback GetEconomyFeedback(const State &state, uint32_t price) {
    if (!state.global_logistics_status.has_value()) {                // 尚未收到全局后勤（经济）状态
        return MakeDisabledFeedback("无法获取当前经济");             // 无数据则禁用
    }
    if (state.global_logistics_status->remaining_economy() < price) { // 剩余经济不足以支付该指令价格
        return MakeDisabledFeedback("当前经济不足");                 // 经济不足则禁用
    }   // 结束经济不足判断
    return MakePriceFeedback(price);                                 // 买得起：返回消耗金币提示
}

/**
 * @brief 计算"兑换允许发弹量"按钮的可用性反馈。
 * @note 思路：必须在补给区 Buff 内、输入合法；重装按 10 金币/发计价，其他机器人要求发量为 10 的倍数再计价。
 */
ButtonFeedback GetAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo, bool is_hero) {
    if (!HasActiveBuff(state, kAmmoExchangeBuffType)) {              // 必须处于补给区 Buff 内
        return MakeDisabledFeedback("不在补给区内（未收到可兑换 Buff）");  // 不在补给区则禁用
    }
    if (!is_valid_ammo) {                                           // 输入的发弹量含非法字符
        return MakeDisabledFeedback("输入含非法字符");         // 非法输入则禁用
    }
    if (is_hero) {                                                  // 重装按 10 金币/发计价
        return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 10));   // 重装按 10 金币/发换算总价后走经济判断
    }
    if (ammo % 10 != 0) {                                           // 非重装要求发量为 10 的倍数
        return MakeDisabledFeedback("必须是 10 的倍数");   // 非重装且不是 10 的倍数则禁用
    }
    return GetEconomyFeedback(state, static_cast<uint32_t>(ammo));  // 普通机器人按 1 金币/发计价
}

/**
 * @brief 计算"远程兑换"按钮的可用性反馈。
 * @note 思路：输入合法前提下，英雄要求发量为 10 倍数且按 15 金币/发计价，其他机器人要求 100 倍数并按 1.5 倍计价。
 */
ButtonFeedback GetRemoteAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo, bool is_hero) {
    if (!is_valid_ammo) {                                           // 输入的发弹量含非法字符
        return MakeDisabledFeedback("输入含非法字符");         // 非法输入则禁用
    }
    if (is_hero) {                                                  // 重装：发量 10 倍数，按 15 金币/发
        if (ammo % 10 != 0) {   // 英雄同样要求发量为 10 的倍数
            return MakeDisabledFeedback("必须是 10 的倍数");   // 非 10 倍数则禁用
        }
        return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 15));   // 英雄按 15 金币/发换算总价
    }
    if (ammo % 100 != 0) {                                          // 非英雄要求发量为 100 的倍数
        return MakeDisabledFeedback("必须是 100 的倍数");   // 非英雄要求 100 的倍数
    }
    return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 1.5)); // 普通机器人按 1.5 倍计价
}

/**
 * @brief 计算"远程回血"按钮的可用性反馈。
 * @note 思路：依据剩余比赛时间动态计算回血价格，再走经济判断。
 * @note 【方向提醒】按下面的公式，剩余时间越少 price 越大，实际是"越接近结束越贵"。若设计意图是
 *       "越晚越便宜"，需要把 420 后面的减号改成加号——当前实现与口头描述相反，改逻辑前先确认规则口径。
 */
ButtonFeedback GetRecoverFeedback(const State &state) {
    if (!state.game_status.has_value()) {                           // 尚未收到比赛状态
        return MakeDisabledFeedback("无法获取比赛状态");            // 无数据则禁用
    }
    // 依据剩余比赛时间动态定价：420 为基准，每剩余 1 分钟减 20，再与 50 相加。
    // 结果：剩余越多价格越低，越接近结束价格越高（与"越晚越便宜"的直觉相反，见函数头说明）。
    uint32_t price = static_cast<uint32_t>(50 + std::ceil(420 - state.game_status->stage_countdown_sec() / 60 * 20));
    return GetEconomyFeedback(state, price);                         // 走经济判断返回反馈
}

/**
 * @brief 计算"确认复活"按钮的可用性反馈。
 * @note 思路：需处于复活待定状态、读条已完成且可免费复活才允许。
 */
ButtonFeedback GetConfirmReviveFeedback(const State &state) {
    if (!state.robot_respawn_status.has_value()) {                   // 尚未收到复活状态
        return MakeDisabledFeedback("无法获取复活状态");            // 无数据则禁用
    }
    const auto &respawn_status = *state.robot_respawn_status;        // 取复活状态引用
    if (!respawn_status.is_pending_respawn()) {                      // 机器人当前不在复活待定状态
        return MakeDisabledFeedback("机器人不在复活状态");   // 不在复活待定状态则禁用
    }
    if (respawn_status.total_respawn_progress() > 0 &&               // 存在读条进度且尚未读满
        respawn_status.current_respawn_progress() < respawn_status.total_respawn_progress()) {   // 读条未满：当前进度小于总进度
        return MakeDisabledFeedback("复活读条未完成");              // 读条未完成则禁用
    }
    if (!respawn_status.can_free_respawn()) {                        // 不可免费复活
        return MakeDisabledFeedback("无法免费复活");   // 不可免费复活则禁用
    }
    return {};                                                       // 满足条件：可用（无提示）
}

/**
 * @brief 计算"兑换立即复活"按钮的可用性反馈。
 * @note 思路：需可花金币复活，再按复活所需金币走经济判断。
 */
ButtonFeedback GetInstantReviveFeedback(const State &state) {
    if (!state.robot_respawn_status.has_value()) {                   // 尚未收到复活状态
        return MakeDisabledFeedback("无法获取复活状态");            // 无数据则禁用
    }
    const auto &respawn_status = *state.robot_respawn_status;        // 取复活状态引用
    if (!respawn_status.can_pay_for_respawn()) {                     // 不支持花金币复活
        return MakeDisabledFeedback("无法花费金币复活");   // 不支持花金币复活则禁用
    }
    uint32_t price = respawn_status.gold_cost_for_respawn();         // 取复活所需金币
    return GetEconomyFeedback(state, price);                         // 走经济判断返回反馈
}

/**
 * @brief 计算"确认发射（飞镖）"按钮的可用性反馈。
 * @note 思路：需能获取飞镖状态，且闸门已开启（open==2）。
 */
ButtonFeedback GetDartLaunchFeedback(const State &state) {
    if (!state.dart_select_target_status_sync.has_value()) {         // 尚未收到飞镖同步状态
        return MakeDisabledFeedback("无法获取飞镖状态");            // 无数据则禁用
    }
    if (state.dart_select_target_status_sync->open() != 2) {         // 闸门未开启（open==2 表示已开）
        return MakeDisabledFeedback("闸门未开启");   // 闸门未开启（open 不等于 2）则禁用
    }
    return {};                                                       // 闸门已开：可用
}

// 思路：需未在进行中且有可用免费时长。

// 思路：需未在进行中；若仍有免费时长提示优先使用免费，否则提示发起付费。


// 思路：需当前发射机构处于"可解除锁定"状态（shooter_status==2）才允许。

/**
 * @brief 构造"进入比赛/登录"主按钮样式。2027 UI 改版：绿色高饱和实心 + 2px 亮绿描边改为主题 Primary（低饱和青绿 + 0.5px 中性描边），颜色与形状统一由
 *        MakeButtonStyle 按 ButtonVariant::Primary 提供，这里不再额外压栈。
 */
ScopedStyle MakeEnterGameButtonStyle() {
    return MakeButtonStyle(kEnterGameButtonStyle);   // 返回样式对象（析构时自动弹栈）
}

/**
 * @brief 构造开局面板窗口样式（三级表面中的 surface1 + 12px 圆角 + 18px 内边距）。
 */
ScopedStyle MakeStartPanelWindowStyle() {
    return MakeWindowStyle(RoboGo::ui::V(RoboGo::ui::WithAlpha(RoboGo::ui::kSurface1, 235)),
                           RoboGo::ui::kRadiusCard, ImVec2(18.0f, 18.0f));
}

/**
 * @brief 依据当前 robot_id 计算开局面板各子面板的可见性（不同兵种可用指令不同）。
 * @note 思路：除兵种专属面板外，还要避免"同一功能在多个面板里重复出现"导致版面溢出——哨兵的补弹/回血/复活都走 SentryCtrlCommand，已在"哨兵控制"面板里，就不再显示通用的弹药/回血/复活面板。
 */
StartPanelVisibility GetStartPanelVisibility(const State &state) {
    uint32_t current_robot_id = GetCurrentRobotId(state);            // 取当前已登录 robot_id
    StartPanelVisibility visibility;                                  // 待填充的可见性集合
    if (is_commander_role()) {                                        // 指挥手不是机器人
        return visibility;                                            // 全 false：弹药/回血/复活/哨兵/飞镖都在指挥台里
    }
    const bool is_sentry = IsOneOf(current_robot_id, 7, 107);          // 是否为哨兵（功能最全，面板最容易挤爆）
    visibility.show_sentry_panel = is_sentry;                          // 哨兵控制面板（7/107）
    visibility.show_ammo_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);        // 重装/步兵可兑换弹药（哨兵见哨兵控制面板）
    visibility.show_recover_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105);  // 同上可远程回血
    visibility.show_revive_panel = !is_sentry && IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105); // 同上可复活
    visibility.show_assembly_panel = IsOneOf(current_robot_id, 1, 101); // 2027 重装专用装配（模块化 42mm）
    visibility.show_marker_panel = IsOneOf(current_robot_id, 7, 8, 107, 108);  // 哨兵/飞镖可地图标记
    visibility.show_robot_performance_options = IsOneOf(current_robot_id, 1, 3, 4, 5, 101, 103, 104, 105); // 重装/步兵性能选项
    visibility.show_sentry_performance_option = is_sentry;             // 哨兵控制方式（自动/半自动）
    visibility.show_performance_panel = visibility.show_robot_performance_options || visibility.show_sentry_performance_option; // 任一存在则显示性能面板
    visibility.show_dart_panel = IsOneOf(current_robot_id, 8, 108);   // 飞镖为独立系统（8/108）
    visibility.is_hero = IsOneOf(current_robot_id, 1, 101);           // 重装（沿用 is_hero 变量名）
    return visibility;   // 返回填充好的可见性集合
}

/**
 * @brief 渲染飞镖控制面板（目标选择 + 闸门开关 + 确认发射）。
 * @note 思路：5 个目标单选按钮排成两行；切换目标即时下发；开/关闸门与确认发射分别发送 DartCommand。
 *       发射**不再**顺带标记"进入比赛"——进入比赛只由显式的"进入比赛"按钮负责，避免点一下飞镖就把 HUD 顶掉。
 */
void ShowDartPanel(const State &state, float panel_width) {
    ScopedTitledPanel dart_panel("DartPanel", panel_width, "飞镖控制", ImVec4(1.0f, 0.4f, 0.8f, 1.0f)); // 粉色标题子面板
    ImGui::AlignTextToFramePadding();                                // 文本对齐到内边距

    DartPanelState &dart_panel_state = GetDartPanelState(state);      // 取（并同步远端）飞镖面板状态

    float offset_from_start_x = ImGui::CalcTextSize("目标:").x + 10 * ImGui::GetScale(); // "目标:" 标签宽度 + 偏移
    ImGui::Text("目标:");                                            // 渲染标签
    ImGui::SameLine(offset_from_start_x);                            // 单选按钮从标签右侧开始
    float target_row_start_x = ImGui::GetCursorPosX();                // 记录首行单选按钮起始 X
    float target_row_start_y = ImGui::GetCursorPosY();                // 记录首行起始 Y
    float compact_row_gap = 2.0f * ImGui::GetScale();                // 两行之间的小间距

    for (uint32_t i = 0; i < kDartTargetNames.size(); i++) {         // 遍历 5 个目标
        if (i == 3) {                                                // 第 4 个起换到第二行
            ImGui::SetCursorPosY(target_row_start_y + ImGui::GetFrameHeight() + compact_row_gap); // 下移一行
            ImGui::SetCursorPosX(target_row_start_x);                // 回到行首 X
        } else if (i != 0) {                                         // 同一行内后续项
            ImGui::SameLine(0, 10);                                  // 与上一个间隔 10px
        }
        if (ImGui::RadioButton(kDartTargetNames[i], dart_panel_state.target_id == (i + 1))) { // 单选：是否选中该目标
            dart_panel_state.target_id = i + 1;                      // 更新本地目标（1 基）
            RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, false); // 切换目标即时下发
        }
    }

    ImGui::Spacing();                                                // 与目标行留白

    ScopedStyle dart_button_style = MakeButtonStyle(kDartButtonStyle); // 飞镖按钮样式

    if (ImGui::Button(dart_panel_state.open ? "关闭闸门" : "开启闸门")) { // 按钮文案随闸门状态切换
        dart_panel_state.open = !dart_panel_state.open;              // 本地翻转闸门意图
        RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, false); // 下发闸门开关
    }

    ImGui::SameLine();                                               // 确认发射与闸门按钮同行

    ButtonFeedback launch_feedback = GetDartLaunchFeedback(state);    // 计算确认发射可用性反馈
    if (ButtonWithTooltip("确认发射", launch_feedback.valid_tooltip, launch_feedback.disabled_reason)) { // 悬停提示/禁用
        RoboGo::io::CommandActions::Default().Dart(dart_panel_state.target_id, dart_panel_state.open, true); // 确认发射（不再顺带切比赛模式）
    }
}


/**
 * @brief 渲染飞镖面板（2027 起本行仅保留飞镖）。
 */
void ShowDartRow(const State &state, bool show_dart_panel) {
    ShowPanelRow("DartRow", 6.0f, {   // 行布局工具
            {.visible = show_dart_panel, .render = [&](float width) { ShowDartPanel(state, width); }},   // 飞镖面板渲染回调
    });
}

/**
 * @brief 渲染哨兵控制面板（状态显示 + 补给/复活/姿态三组按钮）。
 * @note 思路：原先 11 个按钮挤成"一行 5 个 + 一行 6 个"，在半个面板宽度下直接横向溢出、还会压到窗口底部的"进入比赛"按钮上。现在按功能分两行、按钮宽度按可用宽度自适应均分。
 */
void ShowSentryPanel(const State &state, float panel_width) {
    ScopedTitledPanel sentry_panel("SentryPanel", panel_width, "哨兵控制", ImVec4(0.9f, 0.6f, 1.0f, 1.0f)); // 紫色标题子面板

    // 状态与回执压成一行：面板高度是按行数换来的，多一行就会把下面的按钮挤出可视区。
    std::string status_line;                                           // 待显示的状态文本
    if (state.sentry_status_sync.has_value()) {                        // 已收到哨兵状态
        const auto &sync = *state.sentry_status_sync;                  // 取状态引用
        const char *posture = sync.posture_id() == 1 ? "进攻" : sync.posture_id() == 2 ? "防御" : sync.posture_id() == 3 ? "移动" : "未知"; // 姿态中文名
        status_line = std::string("姿态: ") + posture +
                      std::string("  弱化: ") + (sync.is_weakened() ? "是" : "否") +
                      std::string("  强化: ") + (sync.is_powered() ? "是" : "否");   // 姿态/弱化/强化
    } else {                                                           // 尚未同步
        status_line = "哨兵状态: 等待同步";                            // 占位文案
    }
    if (state.sentry_ctrl_result.has_value()) {                        // 有上一指令回执
        status_line += std::string("   上一条 ") + std::to_string(state.sentry_ctrl_result->command_id()) +
                       "→" + std::to_string(state.sentry_ctrl_result->result_code());   // 指令号→结果码
    }
    if (state.sentry_status_sync.has_value()) {                        // 有真实状态时用普通色，否则灰色
        ImGui::Text("%s", status_line.c_str());                        // 状态行
    } else {                                                           // 无状态
        ImGui::TextDisabled("%s", status_line.c_str());                // 灰色占位
    }

    ImGui::Spacing();                                                  // 与按钮区留白
    ScopedStyle sentry_style = MakeButtonStyle(kPrimaryButtonStyle);   // 复用主按钮样式

    const float item_spacing = ImGui::GetStyle().ItemSpacing.x;        // 按钮间距
    const float available_width = ImGui::GetContentRegionAvail().x;    // 本行可用宽度
    // 一行按 6 个按钮均分；窄面板下保底 72px（宁可换行也不把按钮压成点不动的细条）。
    const float button_width = std::max(72.0f * ImGui::GetScale(), (available_width - item_spacing * 5.0f) / 6.0f);
    const ImVec2 button_size(button_width, 0.0f);                      // 统一按钮尺寸（高度自适应）

    // 第一行：补给与复活（对应 SentryCtrlCommand 1 / 3 / 4 / 5 / 6）。
    if (ImGui::Button("补弹", button_size)) RoboGo::io::CommandActions::Default().Sentry(1);      // 补血点补弹
    ImGui::SameLine();
    if (ImGui::Button("远程补弹", button_size)) RoboGo::io::CommandActions::Default().Sentry(3);  // 远程补弹
    ImGui::SameLine();
    if (ImGui::Button("远程回血", button_size)) RoboGo::io::CommandActions::Default().Sentry(4);  // 远程回血
    ImGui::SameLine();
    if (ImGui::Button("确认复活", button_size)) RoboGo::io::CommandActions::Default().Sentry(5);  // 确认复活
    ImGui::SameLine();
    if (ImGui::Button("金币复活", button_size)) RoboGo::io::CommandActions::Default().Sentry(6);  // 花金币立即复活

    // 第二行：姿态与强化姿态（对应 SentryCtrlCommand 7~12）。
    if (ImGui::Button("进攻", button_size)) RoboGo::io::CommandActions::Default().Sentry(7);      // 切换进攻姿态
    ImGui::SameLine();
    if (ImGui::Button("防御", button_size)) RoboGo::io::CommandActions::Default().Sentry(8);      // 切换防御姿态
    ImGui::SameLine();
    if (ImGui::Button("移动", button_size)) RoboGo::io::CommandActions::Default().Sentry(9);      // 切换移动姿态
    ImGui::SameLine();
    if (ImGui::Button("强化进攻", button_size)) RoboGo::io::CommandActions::Default().Sentry(10); // 强化进攻
    ImGui::SameLine();
    if (ImGui::Button("强化防御", button_size)) RoboGo::io::CommandActions::Default().Sentry(11); // 强化防御
    ImGui::SameLine();
    if (ImGui::Button("强化移动", button_size)) RoboGo::io::CommandActions::Default().Sentry(12); // 强化移动
}

/**
 * @brief 把哨兵面板单独排成一行。
 */
void ShowSentryRow(const State &state, const StartPanelVisibility &visibility) {
    ShowPanelRow("SentryRow", 5.0f, {                                  // 行布局（标题 + 状态 + 两行按钮）
            {.visible = visibility.show_sentry_panel, .render = [&](float width) { ShowSentryPanel(state, width); }}, // 哨兵面板回调
    });
}

/**
 * @brief 渲染弹药兑换面板（输入允许发弹量 + 兑换/远程兑换按钮）。
 * @note 思路：数字输入框解析发量；两按钮依据补给区/经济/英雄计价反馈决定是否可用，兑换发送 CommonCommand(cmd 1/2)，远程兑换发送 cmd 5。
 */
void ShowAmmoPanel(const State &state, float panel_width, bool is_hero) {
    ScopedTitledPanel ammo_panel("AmmoPanel", panel_width, "弹药兑换", ImVec4(0.3f, 1.0f, 0.3f, 1.0f)); // 绿色标题子面板

    AmmoPanelState &ammo_panel_state = GetAmmoPanelState();          // 取全局弹药面板状态
    bool is_valid_ammo;                                             // 输入是否合法
    long long ammo;                                                 // 解析出的发弹量
    {   // 作用域：输入框样式
        ScopedStyle input_style = MakeInputStyle();                  // 输入框样式
        IntegerInputText("请输入允许发弹量：", &ammo_panel_state.ammo_str, &is_valid_ammo, &ammo); // 渲染并解析输入
    }   // 结束作用域（样式自动弹出）

    ImGui::Spacing();                                               // 与按钮区留白

    ButtonFeedback ammo_feedback = GetAmmoExchangeFeedback(state, is_valid_ammo, ammo, is_hero); // 本地兑换反馈
    ButtonFeedback remote_ammo_feedback = GetRemoteAmmoExchangeFeedback(state, is_valid_ammo, ammo, is_hero); // 远程兑换反馈

    {   // 作用域：按钮样式
        ScopedStyle ammo_button_style = MakeButtonStyle(kPrimaryButtonStyle); // 主按钮样式
        if (ButtonWithTooltip("兑换允许发弹量", ammo_feedback.valid_tooltip, ammo_feedback.disabled_reason)) { // 本地兑换
            RoboGo::io::CommandActions::Default().Common(is_hero ? 2 : 1, static_cast<uint32_t>(ammo)); // 重装42mm用cmd2 / 步兵哨兵17mm用cmd1（2027修正）
        }
        ImGui::SameLine();                                           // 远程兑换同行
        if (ButtonWithTooltip("远程兑换", remote_ammo_feedback.valid_tooltip, remote_ammo_feedback.disabled_reason)) {   // 远程兑换按钮（提示/禁用由反馈决定）
            RoboGo::io::CommandActions::Default().Common(5);                       // 远程兑换指令 cmd5
        }
    }
    // 把禁用原因直接写在按钮下面：灰按钮点击没反应时，操作手不必悬停或翻文档就知道卡在哪。
    // 只占一行（优先报本地兑换的原因），面板行高按 5 行预留，正好容得下。
    if (ammo_feedback.disabled_reason != nullptr) {                   // 本地兑换不可用
        ImGui::TextDisabled("兑换允许发弹量不可用：%s", ammo_feedback.disabled_reason);   // 直接给出原因
    } else if (remote_ammo_feedback.disabled_reason != nullptr) {     // 本地可用但远程不可用
        ImGui::TextDisabled("远程兑换不可用：%s", remote_ammo_feedback.disabled_reason);   // 给出远程兑换的原因
    }   // 结束禁用原因判断
}

/**
 * @brief 渲染装配控制面板（输入难度 + 取消/确认装配按钮）。
 * @note 思路：难度输入框；取消/确认按钮依据技术核心状态（basic_state）禁用；确认时把难度随 AssemblyCommand 下发。
 */
void ShowAssemblyPanel(const State &state, float panel_width) {
    ScopedTitledPanel assembly_panel("AssemblyPanel", panel_width, "装配控制", ImVec4(0.3f, 0.8f, 1.0f, 1.0f)); // 青蓝色标题子面板

    AssemblyPanelState &assembly_panel_state = GetAssemblyPanelState(); // 取全局装配面板状态
    bool is_valid_assembly_difficulty = false;                      // 难度输入是否合法
    long long assembly_difficulty;                                  // 解析出的难度等级
    {   // 作用域：输入框样式
        ScopedStyle input_style = MakeInputStyle();                  // 输入框样式
        IntegerInputText("请输入装配难度：", &assembly_panel_state.difficulty_str, &is_valid_assembly_difficulty, &assembly_difficulty); // 渲染并解析难度
    }   // 结束作用域（样式自动弹出）

    ImGui::Spacing();                                               // 与按钮区留白

    // 2027 协议 2.2.21 AssemblyCommand.operation：0=开始兑换、1=确认装配、2=取消装配（2026 的"0=取消"写法已废止）。
    // 2027 协议 TechCoreMotionStateSync.basic_state：1=初始位置(空闲)、2=运动中、3=已到达对应位姿。
    const bool has_core_state = state.tech_core_motion_state_sync.has_value();  // 是否已收到科技核心状态同步
    const uint32_t core_basic_state = has_core_state ? state.tech_core_motion_state_sync->basic_state() : 0;  // 0 表示未知
    const uint32_t max_difficulty = has_core_state ? state.tech_core_motion_state_sync->maximum_difficulty_level() : 0;  // 当前可选最高难度
    const bool core_idle = core_basic_state == 1;                                  // 核心在初始位：允许"开始兑换"
    const bool core_in_progress = core_basic_state == 2 || core_basic_state == 3;  // 流程进行中(运动中/已到位)：允许"取消装配"
    const bool core_ready = core_basic_state == 3;                                 // 核心已到位：允许"确认装配"
    // 难度合法性：解析成功、在 1~4 范围内，且不超过服务器给出的最高可选难度。
    const bool difficulty_in_range = is_valid_assembly_difficulty && assembly_difficulty >= 1 &&
                                     assembly_difficulty <= 4 &&
                                     (max_difficulty == 0 || assembly_difficulty <= static_cast<long long>(max_difficulty));
    {   // 作用域：核心状态提示
        const char *core_state_text = "未知";                                        // 默认文案
        switch (core_basic_state) {                                                 // 按协议枚举翻译
            case 1: core_state_text = "初始位"; break;                              // 1 = 初始位置
            case 2: core_state_text = "运动中"; break;                              // 2 = 运动中
            case 3: core_state_text = "已到位"; break;                              // 3 = 已到达位姿
            default: break;                                                         // 0/其它 = 未同步
        }
        // 状态/难度/剩余时长压在同一行：面板高度是按行数换来的，多占一行会把下面的三个按钮挤出可视区。
        std::string core_line = std::string("核心: ") + core_state_text + "   上限 " + std::to_string(max_difficulty);  // 基础部分
        if (has_core_state && state.tech_core_motion_state_sync->remain_time_all() > 0) {  // 四级装配期间服务器才给剩余时长
            core_line += "   剩余 " + std::to_string(state.tech_core_motion_state_sync->remain_time_all()) + "s";  // 追加总剩余
        }
        ImGui::TextUnformatted(core_line.c_str());   // 一行输出，避免额外占高
    }

    ImGui::Spacing();                                               // 与按钮区留白

    {   // 作用域：装配按钮样式
        ScopedStyle assembly_button_style = MakeButtonStyle(kAssemblyButtonStyle); // 装配按钮样式

        // 开始兑换(operation=0)：核心空闲且难度合法才可点。注意这不是"取消"，点下去会启动装配流程。
        ImGui::BeginDisabled(!core_idle || !difficulty_in_range);    // 不满足条件时禁用
        if (ImGui::Button("开始兑换")) {                             // 开始兑换（operation 0）
            RoboGo::io::CommandActions::Default().Assembly(static_cast<uint32_t>(assembly_difficulty), 0);  // operation 0 = 开始兑换，带难度
        }
        ImGui::EndDisabled();

        ImGui::SameLine();                                           // 确认装配同行

        // 确认装配(operation=1)：核心已到位才可点。
        ImGui::BeginDisabled(!core_ready || !difficulty_in_range);   // 不满足条件时禁用
        if (ImGui::Button("确认装配")) {                             // 确认装配（operation 1）
            RoboGo::io::CommandActions::Default().Assembly(static_cast<uint32_t>(assembly_difficulty), 1);  // operation 1 = 确认，携带输入解析出的难度
        }
        ImGui::EndDisabled();

        ImGui::SameLine();                                           // 取消装配同行

        // 取消装配(operation=2)：只有流程进行中才可点，难度参数无意义填 0。
        ImGui::BeginDisabled(!core_in_progress);                     // 未开始装配时禁用取消
        if (ImGui::Button("取消装配")) {                             // 取消装配（operation 2）
            RoboGo::io::CommandActions::Default().Assembly(0, 2);                  // operation 2 = 取消装配
        }
        ImGui::EndDisabled();
    }
}


/**
 * @brief 渲染远程回血面板。
 * @note 思路：依据经济反馈决定按钮可用性，点击发送 CommonCommand(cmd 6)。
 */
void ShowRecoverPanel(const State &state, float panel_width) {
    ScopedTitledPanel recover_panel("RecoverPanel", panel_width, "远程回血", ImVec4(1.0f, 0.3f, 0.3f, 1.0f)); // 红色标题子面板

    ButtonFeedback recover_feedback = GetRecoverFeedback(state);       // 计算回血可用性反馈
    {   // 作用域：回血按钮样式
        ScopedStyle recover_button_style = MakeButtonStyle(kRecoverButtonStyle); // 回血按钮样式
        if (ButtonWithTooltip("远程回血", recover_feedback.valid_tooltip, recover_feedback.disabled_reason)) { // 悬停提示/禁用
            RoboGo::io::CommandActions::Default().Common(6);                        // 远程回血指令 cmd6
        }
    }
}

/**
 * @brief 渲染复活控制面板（确认复活 / 兑换立即复活两个按钮）。
 * @note 思路：两按钮依据复活状态反馈分别决定是否可用，点击发送 CommonCommand(cmd 3 / 4)。
 */
void ShowRevivePanel(const State &state, float panel_width) {
    ScopedTitledPanel revive_panel("RevivePanel", panel_width, "复活控制", ImVec4(1.0f, 1.0f, 0.3f, 1.0f)); // 黄色标题子面板

    ButtonFeedback confirm_feedback = GetConfirmReviveFeedback(state); // 确认复活反馈
    ButtonFeedback instant_feedback = GetInstantReviveFeedback(state); // 立即复活反馈
    {   // 作用域：复活按钮样式
        ScopedStyle revive_button_style = MakeButtonStyle(kReviveButtonStyle); // 复活按钮样式
        if (ButtonWithTooltip("确认复活", confirm_feedback.valid_tooltip, confirm_feedback.disabled_reason)) { // 免费确认复活
            RoboGo::io::CommandActions::Default().Common(3);                        // 确认复活指令 cmd3
        }

        ImGui::SameLine();                                            // 立即复活同行

        if (ButtonWithTooltip("兑换立即复活", instant_feedback.valid_tooltip, instant_feedback.disabled_reason)) { // 花金币立即复活
            RoboGo::io::CommandActions::Default().Common(4);                        // 立即复活指令 cmd4
        }
    }
}

/**
 * @brief 渲染地图标记面板（进入/退出标记模式 + 是否包含哨兵）。
 * @note 思路：依据全局 marker 模式状态切换按钮文案；提供"包含哨兵"开关写入全局设置。
 */
void ShowMarkerPanel(float panel_width) {
    ScopedTitledPanel marker_panel("MarkerPanel", panel_width, "地图标记", ImVec4(1.0f, 0.6f, 0.2f, 1.0f)); // 橙色标题子面板

    {   // 作用域：标记按钮样式
        ScopedStyle marker_button_style = MakeButtonStyle(kMarkerButtonStyle); // 标记按钮样式
        if (is_marker_mode()) {                                       // 当前已在标记模式
            if (ImGui::Button("退出地图点位标记模式")) {               // 提供退出按钮
                exit_marker_mode();                                   // 退出标记模式
            }
        } else {                                                      // 未在标记模式
            if (ImGui::Button("开始标记地图点位")) {                   // 提供进入按钮
                enter_marker_mode();                                  // 进入标记模式
            }
        }
    }

    bool include_sentry = is_marker_mode_include_sentry();            // 取"是否包含哨兵"开关
    if (is_marker_mode()) {                                          // 标记模式进行中：补一句操作说明
        ImGui::TextDisabled("在小地图上左键点击即可下发坐标");        // 明确下一步该点哪里
    }
    ImGui::Spacing();                                                // 与上方留白
    if (ImGui::RadioButton("包含哨兵", include_sentry)) {             // 单选：包含哨兵
        set_marker_mode_include_sentry(true);                        // 写入全局设置
    }
    ImGui::SameLine();                                                // 与下一选项同行
    if (ImGui::RadioButton("不包含哨兵", !include_sentry)) {          // 单选：不包含哨兵
        set_marker_mode_include_sentry(false);                       // 写入全局设置
    }   // 结束不包含哨兵判断

    ImGui::Spacing();                                                // 底部留白
}

/**
 * @brief 渲染性能选择面板（发射机构/底盘/哨兵的模式单选）。
 * @note 思路：英雄与普通机器人选项文案不同；任一选项改变即下发 RobotPerformanceSelectionCommand。
 */
void ShowPerformancePanel(const State &state,
                          float panel_width,   // 本面板被行布局工具分配的宽度
                          bool is_hero,   // 是否英雄（决定选项文案与取值）
                          bool show_robot_performance_options,   // 是否显示发射机构/底盘选项
                          bool show_sentry_performance_option) {   // 是否显示哨兵控制选项
    ScopedTitledPanel performance_panel("PerformancePanel", panel_width, "性能选择", ImVec4(0.3f, 0.8f, 1.0f, 1.0f)); // 青蓝标题子面板
    ImGui::AlignTextToFramePadding();                                // 文本对齐内边距

    bool is_send = false;                                             // 是否发生了选项改变（需下发）
    PerformancePanelState &performance_panel_state = GetPerformancePanelState(state); // 取（同步远端）性能状态

    float offset_from_start_x1 = ImGui::CalcTextSize("发射机构:").x + 10 * ImGui::GetScale(); // 标签后偏移（选项起始 X）
    float offset_from_start_x2 = offset_from_start_x1 + 150 * ImGui::GetScale();              // 第二个选项偏移（右移 150px）
    if (show_robot_performance_options) {                             // 显示机器人性能选项
        if (is_hero) {                                               // 英雄：近战/远程优先
            is_send |= ShowLabeledRadioPair("发射机构:", offset_from_start_x1, offset_from_start_x2, "近战优先##shooter3", 3, "远程优先##shooter4", 4, performance_panel_state.shooter);   // 英雄发射机构：3=近战优先 / 4=远程优先（按位或累积是否改变）
        } else {                                                     // 普通战车：冷却/爆发优先
            is_send |= ShowLabeledRadioPair("发射机构:", offset_from_start_x1, offset_from_start_x2, "冷却优先##shooter1", 1, "爆发优先##shooter2", 2, performance_panel_state.shooter);   // 普通战车：1=冷却优先 / 2=爆发优先
        }

        if (is_hero) {                                               // 英雄底盘选项
            is_send |= ShowLabeledRadioPair("底盘:", offset_from_start_x1, offset_from_start_x2, "近战优先##chassis3", 3, "远程优先##chassis4", 4, performance_panel_state.chassis);   // 英雄底盘：3=近战优先 / 4=远程优先
        } else {                                                     // 普通战车底盘选项
            is_send |= ShowLabeledRadioPair("底盘:", offset_from_start_x1, offset_from_start_x2, "血量优先##chassis1", 1, "功率优先##chassis2", 2, performance_panel_state.chassis);   // 普通战车底盘：1=血量优先 / 2=功率优先
        }
    }

    if (show_sentry_performance_option) {                            // 显示哨兵性能选项
        is_send |= ShowLabeledRadioPair("哨兵:", offset_from_start_x1, offset_from_start_x2, "自动##sentry0", 0, "半自动##sentry1", 1, performance_panel_state.sentry_control);   // 哨兵：0=自动 / 1=半自动
    }

    if (is_send) {                                                   // 任一选项改变
        SendPerformanceSelection(performance_panel_state); // 下发性能选择并忽略短暂远端同步
    }
}

/**
 * @brief 把弹药/装配两个面板排成一行（按可见性隐藏空位）。
 */
void ShowAmmoAssemblyDeployRow(const State &state, const StartPanelVisibility &visibility) {   // 可见性集合，决定哪些面板参与排布
    ShowPanelRow("AmmoAssemblyDeployRow", 5.0f, {   // 两个面板横向排一行（行高 5 倍：装配面板多了"核心状态"一行）
            {.visible = visibility.show_ammo_panel, .render = [&](float width) { ShowAmmoPanel(state, width, visibility.is_hero); }},   // 弹药兑换面板回调（is_hero 影响计价方式）
            {.visible = visibility.show_assembly_panel, .render = [&](float width) { ShowAssemblyPanel(state, width); }},   // 装配控制面板回调
    });
}

/**
 * @brief 把回血/复活两个面板排成一行（按可见性隐藏空位）。
 */
void ShowRecoverReviveRow(const State &state, const StartPanelVisibility &visibility) {   // 可见性集合
    ShowPanelRow("RecoverReviveRow", 3.0f, {   // 回血/复活两个面板排一行（行高 3 倍）
            {.visible = visibility.show_recover_panel, .render = [&](float width) { ShowRecoverPanel(state, width); }},   // 远程回血面板回调
            {.visible = visibility.show_revive_panel, .render = [&](float width) { ShowRevivePanel(state, width); }},   // 复活控制面板回调
    });
}

/**
 * @brief 把地图标记/性能选择两个面板排成一行（按可见性隐藏空位）。
 */
void ShowMarkerPerformanceRow(const State &state, const StartPanelVisibility &visibility) {   // 可见性集合
    ShowPanelRow("MarkerPerformanceRow", 5.0f, {   // 标记/性能两个面板排一行（标记面板在标记模式下会多一行操作说明，按 5 行预留）
            {.visible = visibility.show_marker_panel, .render = [&](float width) { ShowMarkerPanel(width); }},   // 地图标记面板回调（不需要 state）
            {.visible = visibility.show_performance_panel, .render = [&](float width) {   // 性能选择面板回调开始
                 ShowPerformancePanel(state,   // 状态数据
                                      width,   // 分配到的面板宽度
                                      visibility.is_hero,   // 是否英雄
                                      visibility.show_robot_performance_options,   // 是否显示发射机构/底盘选项
                                      visibility.show_sentry_performance_option);   // 是否显示哨兵选项
             }},
    });
}

/**
 * @brief 渲染鼠标灵敏度滑块行，并把改动实时写回全局设置。
 */
void ShowMouseSensitivityRow() {
    ImGui::Dummy(ImVec2(0.0f, kMouseSensitivityTopGap * ImGui::GetScale())); // 顶部留白

    ScopedChildWindow mouse_sensitivity_row("MouseSensitivityRow",         // 不可滚动子窗口
                                            ImVec2(0, RoboGo::panel::EstimateLineHeight()), // 单行高（之前给两行，多出的空白把下面的 UDP 行推远了）
                                            false,   // 无边框
                                            ImGuiWindowFlags_NoScrollbar);   // 禁止滚动条（只需两行固定高）

    {   // 作用域：金色标签样式
        ScopedStyle label_style = MakeTextColorStyle(ImVec4(1.0f, 0.8f, 0.3f, 1.0f)); // 金色标签样式
        ImGui::SetCursorPosX(0);                                        // 标签从行首开始
        ImGui::Text("鼠标灵敏度");                                      // 渲染标签
    }   // 结束标签作用域（样式自动弹出）

    ScopedStyle slider_style = MakeMouseSensitivitySliderStyle();        // 灵敏度滑块样式

    float mouse_sensitivity = get_mouse_sensitivity();                 // 读取全局灵敏度
    ImGui::SameLine(ImGui::CalcTextSize("鼠标灵敏度").x + 10 * ImGui::GetScale()); // 滑块从标签右侧开始
    ImGui::SetNextItemWidth(-10 * ImGui::GetScale());                  // 宽度撑满剩余（负值为填满）
    if (ImGui::SliderFloat("##mouse_sensitivity", &mouse_sensitivity, 0.1f, 5.0f, "%.2f")) { // 滑块范围 0.1~5.0
        set_mouse_sensitivity(mouse_sensitivity);                      // 改动实时写回全局
    }
}

/**
 * @brief 渲染底部主操作按钮：已登录显示"进入比赛"，否则显示"登录"。
 * @note 思路：按钮改为在正常布局流中居中（原来是 SetCursorPos 绝对定位到窗口底部），这样"进入比赛"永远排在内容区之后，不会再被上面的功能面板压住。
 */
void ShowPrimaryActionButton(RoboGo::io::MqttClient &mqtt_client) {
    float button_width = 200 * ImGui::GetScale();                     // 按钮宽度（随缩放）
    float button_height = kPrimaryActionButtonHeight * ImGui::GetScale(); // 按钮高度
    const auto connection_state = mqtt_client.get_connection_state(); // 取连接状态
    const bool is_logged_in = connection_state == RoboGo::io::MqttClient::ConnectionState::Connected; // 是否已登录

    // 水平居中：按当前行剩余宽度算出左侧偏移，剩余宽度为负（窗口极窄）时不偏移，保证按钮仍可点。
    const float center_offset = (ImGui::GetContentRegionAvail().x - button_width) * 0.5f; // 居中所需左偏移
    if (center_offset > 0.0f) {                                       // 只有放得下才偏移
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_offset); // 左移（在行首基础上加偏移）
    }

    if (is_logged_in && is_commander_role()) {                       // 已登录且身份是指挥手
        ScopedStyle enter_game_button_style = MakeEnterGameButtonStyle(); // 绿色按钮样式
        if (ImGui::Button("进入指挥台", ImVec2(button_width, button_height))) { // 点击打开指挥台
            enter_commander_console();                                // 打开指挥台（不进入比赛模式，鼠标保持可见）
        }
        return;                                                      // 已处理，结束
    }

    if (is_logged_in) {                                              // 已登录：显示"进入比赛"
        ScopedStyle enter_game_button_style = MakeEnterGameButtonStyle(); // 绿色按钮样式
        if (ImGui::Button("进入比赛", ImVec2(button_width, button_height))) { // 点击进入比赛
            enter_game_mode();                                        // 切换到比赛模式
        }
        // 副按钮：任何身份都能进指挥台看全局。
        // 为什么不再限制成"指挥手"才能进：指挥台显示的是广播数据，规则里也没有"指挥手"这个编号，
        // 把它绑在 8 号上会让换身份（比如以后改用 7 号）时指挥台直接失效。
        // 位置仍在开局面板（非比赛模式），不会出现"开车时误点导致键鼠停发"。
        if (center_offset > 0.0f) {                                   // 与主按钮一样水平居中
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_offset); // 复用主按钮的左偏移
        }
        // 2027 UI 改版：主按钮的 Primary 样式作用域覆盖整个 if 块，副按钮会跟着变成绿色实心。
        // 这里显式压一层 Secondary（幽灵按钮），保证一屏只有一个实心主操作。
        ScopedStyle secondary_button_style = MakeButtonStyle(kCompactOptionButtonStyle);
        if (ImGui::Button("进入指挥台", ImVec2(button_width, 24.0f * ImGui::GetScale()))) { // 次要入口
            enter_commander_console();                                // 打开指挥台
        }
        return;                                                      // 已处理，结束
    }   // 结束已登录分支

    ScopedStyle login_button_style = MakeEnterGameButtonStyle();      // 登录也用绿色样式
    if (ImGui::Button("登录", ImVec2(button_width, button_height))) { // 点击登录
        (void) SubmitLoginSelection(mqtt_client);                    // 校验地址并连接（忽略返回值）
    }
}

/**
 * @brief 绘制「UDP 画面反转」开关行（标题 + 拨动开关 + 状态文字）。
 * @note 思路：原来用一个 SmallButton 显示「开/关」，深色面板上几乎与背景同色，看不出是可点控件；改为常见设置项的样式——金色标题右侧紧跟胶囊形拨动开关（轨道 + 圆形滑块，
 *        开启绿色靠右、关闭深灰靠左），开关右边再用文字复述当前状态。标题+开关+状态整体作为点击热区，悬停时该区域淡高亮并弹提示。控件跟随标题左对齐（而不是贴窗口右边缘）：登录控制面板右下角会被小地图面板压住，
 *        右对齐会被盖掉。
 * @return 本帧是否点了开关（由调用方翻转实际方向并写日志）。
 */
bool ShowVideoInvertRow(bool udp_video_inverted) {
    const float scale = ImGui::GetScale();                              // 全局缩放
    const float row_height = std::max(ImGui::GetFrameHeight(), 24.0f * scale); // 行高至少放得下开关
    const float track_width = 40.0f * scale;                            // 轨道宽度
    const float track_height = 20.0f * scale;                           // 轨道高度
    const float track_rounding = track_height * 0.5f;                   // 胶囊形圆角

    const char *title_text = "UDP 画面反转";                             // 左侧标题
    const char *state_text = udp_video_inverted ? "已开启" : "已关闭";    // 右侧状态复述
    const float title_width = ImGui::CalcTextSize(title_text).x;        // 标题宽度
    const float state_width = ImGui::CalcTextSize(state_text).x;        // 状态文字宽度
    const float title_gap = 14.0f * scale;                              // 标题与开关的间距
    const float state_gap = 10.0f * scale;                              // 开关与状态文字的间距
    const float control_width = title_width + title_gap + track_width + state_gap + state_width; // 整块控件宽度

    const ImVec2 row_pos = ImGui::GetCursorScreenPos();                 // 行左上角（屏幕坐标）
    // 只把"标题+开关+状态"这一块当热区：点标题也能切换，但不会把整行空白都变成按钮。
    const bool toggle_requested = ImGui::InvisibleButton("##udp_invert_toggle", ImVec2(control_width, row_height)); // 按下并抬起才算一次点击，不会拖拽误触
    const bool hovered = ImGui::IsItemHovered();                        // 鼠标是否落在控件块上

    ImDrawList *draw_list = ImGui::GetWindowDrawList();                 // 本窗口绘制列表
    if (hovered) {                                                      // 悬停：整块淡高亮，明确"这里能点"
        draw_list->AddRectFilled(row_pos,                               // 左上角
                                 ImVec2(row_pos.x + control_width, row_pos.y + row_height), // 右下角
                                 IM_COL32(255, 255, 255, 16),            // 极淡白
                                 5.0f * scale,                           // 圆角
                                 ImDrawFlags_None);                      // 无特殊标志
    }

    const float text_y = row_pos.y + (row_height - ImGui::GetTextLineHeight()) * 0.5f; // 文字垂直居中

    // 左侧标题
    draw_list->AddText(ImVec2(row_pos.x, text_y),                       // 行首
                       IM_COL32(255, 204, 77, 255),                      // 与灵敏度标签同款金色
                       title_text);                                      // 标题文字

    // 拨动开关：紧跟标题，垂直居中
    const ImVec2 track_min(row_pos.x + title_width + title_gap,          // 轨道左边界
                           row_pos.y + (row_height - track_height) * 0.5f); // 轨道上边界
    const ImVec2 track_max(track_min.x + track_width, track_min.y + track_height); // 轨道右/下边界
    const ImU32 track_color = udp_video_inverted                        // 开：绿色
                                      ? (hovered ? IM_COL32(58, 202, 120, 255) : IM_COL32(42, 176, 98, 255))
                                      : (hovered ? IM_COL32(62, 74, 92, 255) : IM_COL32(46, 56, 70, 255)); // 关：深灰蓝
    draw_list->AddRectFilled(track_min, track_max, track_color, track_rounding, ImDrawFlags_None); // 轨道底色
    draw_list->AddRect(track_min,                                       // 描边：深色底上勾出边界
                       track_max,
                       udp_video_inverted ? IM_COL32(102, 228, 158, 255) : IM_COL32(100, 114, 138, 255),
                       track_rounding,
                       1.0f * scale,
                       ImDrawFlags_None);

    const float knob_radius = track_height * 0.5f - 3.0f * scale;        // 滑块半径
    const float knob_center_x = udp_video_inverted                      // 开：贴右
                                        ? track_max.x - 3.0f * scale - knob_radius
                                        : track_min.x + 3.0f * scale + knob_radius; // 关：贴左
    draw_list->AddCircleFilled(ImVec2(knob_center_x, track_min.y + track_height * 0.5f), // 滑块圆心
                               knob_radius,                             // 半径
                               IM_COL32(238, 243, 250, 255),            // 近白
                               24);                                     // 分段数（够圆滑）

    // 状态文字：开关右侧，把"开/关"用文字再说一遍，单看滑块也不至于误读
    draw_list->AddText(ImVec2(track_max.x + state_gap, text_y),         // 紧接开关右边
                       udp_video_inverted ? IM_COL32(124, 222, 166, 255) // 开：浅绿
                                          : IM_COL32(148, 160, 180, 255), // 关：灰蓝
                       state_text);

    return toggle_requested;                                            // 返回本帧是否请求翻转
}

}  // namespace

/**
 * @brief 开局面板总入口。组织登录区、各赛前指令行、鼠标灵敏度与底部主按钮。仅当未进入比赛时由主窗口调用。
 */
bool StartPanel(const State &state, RoboGo::io::MqttClient &mqtt_client, bool udp_video_inverted) {
    ApplyDevAutoLogin(mqtt_client);                                    // 联调时可自动登录（未设环境变量则无副作用）
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings; // 无导航/装饰/移动/保存
    ScopedStyle window_style = MakeStartPanelWindowStyle();            // 半透明背景样式
    if (!ImGui::Begin("StartPanel", nullptr, window_flags)) {          // 开窗口（被裁剪则跳过）
        ImGui::End();   // 内容区不可见时仍需配对 End
        return false;   // 本帧不渲染直接返回（无翻转请求）
    }

    const bool is_logged_in = mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected; // 是否已登录
    // 底部固定区（灵敏度 + UDP 反转 + 主按钮）占多高，直接决定内容区还剩多少。
    // 以前是拍一个公式估，估多了内容被白挤、估少了主按钮被窗口裁——改成用上一帧的实测值自校准（首帧才用保守估计）。
    static float measured_footer_height = 0.0f;                        // 上一帧底部固定区的实测高度
    const float footer_height_guess = RoboGo::panel::EstimateLineHeight() * 3.0f + (kPrimaryActionButtonHeight + 26.0f) * ImGui::GetScale(); // 首帧兜底估计
    const float footer_height = measured_footer_height > 0.0f ? measured_footer_height : footer_height_guess; // 稳态用实测值

    {   // 作用域：可滚动的内容区（登录区 + 各兵种功能面板）
        const float available_height = ImGui::GetContentRegionAvail().y;          // 当前剩余高度
        const float content_height = std::max(available_height - footer_height,    // 扣掉底部固定区
                                              120.0f * ImGui::GetScale());        // 保底高度，避免窗口过小时内容区被压成 0
        ScopedChildWindow content_area("StartPanelContent", ImVec2(0, content_height), false, ImGuiWindowFlags_NoScrollbar); // 不画滚动条（滚轮仍可滚）：面板横向尚有富余，声明条只会弄脏界面

        // 注：这里以前有一句"小幅溢出就把滚动偏移清零"的钳制，本意是防顶部被顶出去，
        // 但它每帧都会把用户刚滚出的位移拽回去，表现为滚轮一滚界面就抽搐、内容还看不全。
        // 已删除——放得下时本就不会有滚动量，放不下时应当让用户正常滚。

        // 先渲染登录/队伍选择区域。
        ShowTeamRobotSelection(mqtt_client);

        // 已登录后按当前兵种可见性渲染各赛前指令行。
        if (is_logged_in) {
            const StartPanelVisibility visibility = GetStartPanelVisibility(state); // 计算当前兵种可见性
            ShowAmmoAssemblyDeployRow(state, visibility);    // 弹药/装配行
            ShowRecoverReviveRow(state, visibility);         // 回血/复活行
            ShowMarkerPerformanceRow(state, visibility);     // 标记/性能行
            ShowSentryRow(state, visibility);                // 哨兵控制行
            ShowDartRow(state, visibility.show_dart_panel);   // 飞镖控制行（此前定义了却从未调用，飞镖号登录后看不到面板）
        }   // 结束已登录分支
    }   // 结束内容区作用域（子窗口析构即 EndChild）

    // 底部固定区：灵敏度、UDP 画面反转与"进入比赛/登录"主按钮，始终可见、不会被内容压住。
    const float footer_top_y = ImGui::GetCursorPosY();                 // 记录底部固定区起始位置（窗口内相对坐标）
    ShowMouseSensitivityRow();                                        // 灵敏度滑块行
    const bool video_invert_requested = ShowVideoInvertRow(udp_video_inverted); // UDP 反转开关行
    ShowPrimaryActionButton(mqtt_client);                             // 主操作按钮
    if (footer_top_y > 0.0f) {                                        // 首帧或异常时（起点为 0）不采样
        measured_footer_height = ImGui::GetCursorPosY() - footer_top_y; // 实测高度，供下一帧给内容区让位
    }

    ImGui::End();
    return video_invert_requested;                                    // 返回本帧是否请求翻转
}
