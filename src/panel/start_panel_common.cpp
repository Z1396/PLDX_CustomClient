// start_panel_common.cpp：开局面板共用的按钮、输入与经济反馈计算。
//
// 数据流：读取经济、比赛倒计时、Buff、复活和飞镖同步状态，生成 ButtonFeedback；
// 调用方只负责按 disabled_reason 禁用按钮并显示 valid_tooltip，本文件不发送指令。
// 不变量：缺少必要同步数据时一律禁用，不猜测价格或状态；经济不足、输入非法、
// 区域 Buff 不匹配和协议前置条件未满足均给出明确原因。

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

// Buff 协议类型 6：可兑换允许发弹量，也用于判断是否处于补给区。
constexpr uint32_t kAmmoExchangeBuffType = 6;

/**
 * @brief 判断当前机器人当前是否处于指定类型的激活 Buff 中（用于按钮可用性判断）。
 * @note 注意：现场 Buff 的 robot_id 存在三种写法，必须都认，否则会出现「官方选手端能买、自定义终端一直灰」的假阴性：1) 与登录 ID 完全一致（3 / 103）；2)
 *        红蓝编号混用（登录 103，Buff 发 3，或反过来）；3) 区域型 Buff 用 0 表示「不绑定具体机器人」。
 */
bool HasActiveBuff(const State &state, uint32_t buff_type) {
    // 取当前 robot_id
    const uint32_t current_robot_id = GetCurrentRobotId(state);
    // 判断 Buff 绑定编号是否覆盖当前机器人。
    const auto belongs_to_us = [current_robot_id](uint32_t buff_robot_id) {
        // 区域型 Buff：不绑定具体机器人
        if (buff_robot_id == 0) {
            // 0 表示区域效果，所有本车都可使用。
            return true;
        }
        // 未登录时无法判断归属
        if (current_robot_id == 0) {
            // 非区域 Buff 在身份未知时不能认定属于本车。
            return false;
        }
        // 精确匹配
        return buff_robot_id == current_robot_id
               // 红蓝编号混用兜底：比较后两位，例如 3 与 103。
               || (buff_robot_id % 100) == (current_robot_id % 100);
    };
    // 遍历当前生效的 Buff 列表，是否存在"属于我方且该类型"的激活 Buff。
    return std::ranges::any_of(state.active_buffs, [buff_type, &belongs_to_us](const BuffWithTimestamp &buff_entry) {
        // 同时满足协议类型与归属规则才算命中，时间戳过滤由 State 维护方负责。
        return buff_entry.buff.buff_type() == buff_type && belongs_to_us(buff_entry.buff.robot_id());
    });  // 结束 any_of 遍历与匿名 lambda。
}

/**
 * @brief 带标签的纯数字输入框，并同步解析出整数值与合法性标志。
 * @note 思路：先渲染标签与输入框，再用 strtoll 解析整串；末尾指针指向 '\0' 表示整串均为数字则合法。
 */
void IntegerInputText(const char *label, std::string *str, bool *is_valid, long long *value) {
    // 文本垂直对齐到输入框内边距，视觉更整齐
    ImGui::AlignTextToFramePadding();
    // 渲染标签文字
    ImGui::Text("%s", label);
    // 让输入框紧跟在标签之后（同一行）
    ImGui::SameLine();
    // 仅允许十进制字符的输入框，绑定到 str
    ImGui::InputText("", str, ImGuiInputTextFlags_CharsDecimal);
    // strtoll 解析结束后的尾指针
    char *endPtr;
    // 以十进制解析整串为 long long
    *value = std::strtoll(str->c_str(), &endPtr, 10);
    // 尾指针指向 '\0' 表示整串全是数字，合法
    *is_valid = *endPtr == '\0';
}

/**
 * @brief 渲染带禁用状态与悬停提示的按钮。
 * @note 思路：当 disable_reason 非空时禁用按钮；悬停时若有禁用原因则显示原因，否则显示有效提示文案；返回是否被点击。
 */
bool ButtonWithTooltip(const char *label, const std::string &valid_tooltip, const char *disable_reason) {
    // 存在禁用原因时禁用按钮（置灰不可点）
    ImGui::BeginDisabled(disable_reason != nullptr);
    // 渲染按钮并记录本次点击
    bool is_clicked = ImGui::Button(label);
    // 结束禁用状态；必须与 BeginDisabled 成对执行。
    ImGui::EndDisabled();
    // 鼠标悬停在该按钮上
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        // 禁用态：显示被禁用的原因
        if (disable_reason != nullptr) {
            // 禁用态：显示不可用的原因
            ImGui::SetTooltip("%s", disable_reason);
        // 可用态：显示有效提示文案
        } else if (!valid_tooltip.empty()) {
            // 可用态：显示有效提示文案
            ImGui::SetTooltip("%s", valid_tooltip.c_str());
        }
    }
    // 返回该按钮本次是否被点击
    return is_clicked;
}   // 结束 ButtonWithTooltip（返回本次是否点击）


/**
 * @brief 构造一个"因某原因被禁用"的按钮反馈。
 */
ButtonFeedback MakeDisabledFeedback(const char *reason) {
    // 默认构造（valid_tooltip 为空）
    ButtonFeedback feedback;
    // 记录禁用原因
    feedback.disabled_reason = reason;
    // 返回仅含禁用原因的反馈
    return feedback;
}

/**
 * @brief 构造一个提示"将消耗 N 金币"的有效按钮反馈。
 */
ButtonFeedback MakePriceFeedback(uint32_t price) {
    // 默认构造（disabled_reason 为空=可用）
    ButtonFeedback feedback;
    // 拼接"将消耗 N 金币"提示文案
    feedback.valid_tooltip = "将消耗" + std::to_string(price) + "金币";
    // 返回含有效提示的反馈
    return feedback;
}

/**
 * @brief 根据当前经济判断是否买得起指定价格的指令，返回相应反馈。
 * @note 思路：无经济信息则禁用；剩余经济不足则禁用；否则给出消耗金币提示。
 */
ButtonFeedback GetEconomyFeedback(const State &state, uint32_t price) {
    // 尚未收到全局后勤（经济）状态
    if (!state.global_logistics_status.has_value()) {
        // 无数据则禁用
        return MakeDisabledFeedback("无法获取当前经济");
    }
    // 剩余经济不足以支付该指令价格
    if (state.global_logistics_status->remaining_economy() < price) {
        // 经济不足则禁用
        return MakeDisabledFeedback("当前经济不足");
    }   // 结束经济不足判断
    // 买得起：返回消耗金币提示
    return MakePriceFeedback(price);
}

/**
 * @brief 计算"兑换允许发弹量"按钮的可用性反馈。
 * @note 思路：必须在补给区 Buff 内、输入合法；重装按 10 金币/发计价，其他机器人要求发量为 10 的倍数再计价。
 */
ButtonFeedback GetAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo, bool is_hero) {
    // 必须处于补给区 Buff 内
    if (!HasActiveBuff(state, kAmmoExchangeBuffType)) {
        // 不在补给区则禁用
        return MakeDisabledFeedback("不在补给区内（未收到可兑换 Buff）");
    }
    // 输入的发弹量含非法字符
    if (!is_valid_ammo) {
        // 非法输入则禁用
        return MakeDisabledFeedback("输入含非法字符");
    }
    // 重装按 10 金币/发计价
    if (is_hero) {
        // 重装按 10 金币/发换算总价后走经济判断
        return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 10));
    }
    // 非重装要求发量为 10 的倍数
    if (ammo % 10 != 0) {
        // 非重装且不是 10 的倍数则禁用
        return MakeDisabledFeedback("必须是 10 的倍数");
    }
    // 普通机器人按 1 金币/发计价
    return GetEconomyFeedback(state, static_cast<uint32_t>(ammo));
}

/**
 * @brief 计算"远程兑换"按钮的可用性反馈。
 * @note 思路：输入合法前提下，英雄要求发量为 10 倍数且按 15 金币/发计价，其他机器人要求 100 倍数并按 1.5 倍计价。
 */
ButtonFeedback GetRemoteAmmoExchangeFeedback(const State &state, bool is_valid_ammo, long long ammo, bool is_hero) {
    // 输入的发弹量含非法字符
    if (!is_valid_ammo) {
        // 非法输入则禁用
        return MakeDisabledFeedback("输入含非法字符");
    }
    // 重装：发量 10 倍数，按 15 金币/发
    if (is_hero) {
        // 英雄同样要求发量为 10 的倍数
        if (ammo % 10 != 0) {
            // 非 10 倍数则禁用
            return MakeDisabledFeedback("必须是 10 的倍数");
        }
        // 英雄按 15 金币/发换算总价
        return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 15));
    }
    // 非英雄要求发量为 100 的倍数
    if (ammo % 100 != 0) {
        // 非英雄要求 100 的倍数
        return MakeDisabledFeedback("必须是 100 的倍数");
    }
    // 普通机器人按 1.5 倍计价
    return GetEconomyFeedback(state, static_cast<uint32_t>(ammo * 1.5));
}

/**
 * @brief 计算"远程回血"按钮的可用性反馈。
 * @note 思路：依据剩余比赛时间动态计算回血价格，再走经济判断。
 * @note 【方向提醒】按下面的公式，剩余时间越少 price 越大，实际是"越接近结束越贵"。若设计意图是
 *       "越晚越便宜"，需要把 420 后面的减号改成加号——当前实现与口头描述相反，改逻辑前先确认规则口径。
 */
ButtonFeedback GetRecoverFeedback(const State &state) {
    // 尚未收到比赛状态
    if (!state.game_status.has_value()) {
        // 无数据则禁用
        return MakeDisabledFeedback("无法获取比赛状态");
    }
    // 依据剩余比赛时间动态定价：420 为基准，每剩余 1 分钟减 20，再与 50 相加。
    // 结果：剩余越多价格越低，越接近结束价格越高（与"越晚越便宜"的直觉相反，见函数头说明）。
    uint32_t price = static_cast<uint32_t>(50 + std::ceil(420 - state.game_status->stage_countdown_sec() / 60 * 20));
    // 走经济判断返回反馈
    return GetEconomyFeedback(state, price);
}

/**
 * @brief 计算"确认复活"按钮的可用性反馈。
 * @note 思路：需处于复活待定状态、读条已完成且可免费复活才允许。
 */
ButtonFeedback GetConfirmReviveFeedback(const State &state) {
    // 尚未收到复活状态
    if (!state.robot_respawn_status.has_value()) {
        // 无数据则禁用
        return MakeDisabledFeedback("无法获取复活状态");
    }
    // 取复活状态引用
    const auto &respawn_status = *state.robot_respawn_status;
    // 机器人当前不在复活待定状态
    if (!respawn_status.is_pending_respawn()) {
        // 不在复活待定状态则禁用
        return MakeDisabledFeedback("机器人不在复活状态");
    }
    // 存在读条进度且尚未读满
    if (respawn_status.total_respawn_progress() > 0 &&
        // 读条未满：当前进度小于总进度
        respawn_status.current_respawn_progress() < respawn_status.total_respawn_progress()) {
        // 读条未完成则禁用
        return MakeDisabledFeedback("复活读条未完成");
    }
    // 不可免费复活
    if (!respawn_status.can_free_respawn()) {
        // 不可免费复活则禁用
        return MakeDisabledFeedback("无法免费复活");
    }
    // 满足条件：可用（无提示）
    return {};
}

/**
 * @brief 计算"兑换立即复活"按钮的可用性反馈。
 * @note 思路：需可花金币复活，再按复活所需金币走经济判断。
 */
ButtonFeedback GetInstantReviveFeedback(const State &state) {
    // 尚未收到复活状态
    if (!state.robot_respawn_status.has_value()) {
        // 无数据则禁用
        return MakeDisabledFeedback("无法获取复活状态");
    }
    // 取复活状态引用
    const auto &respawn_status = *state.robot_respawn_status;
    // 不支持花金币复活
    if (!respawn_status.can_pay_for_respawn()) {
        // 不支持花金币复活则禁用
        return MakeDisabledFeedback("无法花费金币复活");
    }
    // 取复活所需金币
    uint32_t price = respawn_status.gold_cost_for_respawn();
    // 走经济判断返回反馈
    return GetEconomyFeedback(state, price);
}

/**
 * @brief 计算"确认发射（飞镖）"按钮的可用性反馈。
 * @note 思路：需能获取飞镖状态，且闸门已开启（open==2）。
 */
ButtonFeedback GetDartLaunchFeedback(const State &state) {
    // 尚未收到飞镖同步状态
    if (!state.dart_select_target_status_sync.has_value()) {
        // 无数据则禁用
        return MakeDisabledFeedback("无法获取飞镖状态");
    }
    // 闸门未开启（open==2 表示已开）
    if (state.dart_select_target_status_sync->open() != 2) {
        // 闸门未开启（open 不等于 2）则禁用
        return MakeDisabledFeedback("闸门未开启");
    }
    // 闸门已开：可用
    return {};
}

}  // namespace RoboGo::panel::detail
