// start_panel_login_state.cpp：开局面板中与登录无关的共享状态与选择控件。
//
// 从 start_panel_login.cpp 拆出：连接状态文案/配色、MQTT 地址解析、
// 弹药/飞镖/性能面板状态，以及性能选择用到的单选控件。
//
// 数据流：MQTT 地址解析只修改输出参数和错误串；飞镖/性能 Get*State 会把 State 中
// 的远端同步合并进进程级选择态。性能同步以接收时间戳去重，并在本地下发后 5 秒
// 静默期内忽略回流，避免旧状态覆盖刚提交的选择。
// 不变量：这些状态仅由 UI 线程访问；地址端口规范化为数字串并限制在 1~65535。
#include "start_panel_internal.hpp"

#include "imgui.h"
#include "app/config.hpp"
#include "io/command_actions.hpp"
#include "logging/logging.hpp"

namespace RoboGo::panel::detail {

// 本地下发性能选择后，忽略远端旧同步的时间窗口。
constexpr auto kPerformanceSelectionRemoteSyncIgnoreDuration = std::chrono::seconds(5);

// 队伍/身份选择态的唯一访问入口。
TeamRobotSelectionState &GetTeamRobotSelectionState() {
    // 首次调用默认红队、第一个登录槽位。
    static TeamRobotSelectionState selection_state;
    // 返回可写引用，供按钮点击更新。
    return selection_state;
}

// 地址输入态的唯一访问入口；mqtt_client 仅用于首次填充。
MqttServerAddressState &GetMqttServerAddressState(RoboGo::io::MqttClient &mqtt_client) {
    // 默认输入为 127.0.0.1:3333，初始化后保留用户编辑。
    static MqttServerAddressState mqtt_server_state;
    // 每个进程只从客户端 endpoint 同步一次，避免每帧覆盖输入。
    if (!mqtt_server_state.initialized) {
        // 取出当前 host/port；返回值用于填充输入框。
        const auto [host, port] = mqtt_client.get_server_endpoint();
        // 两者都非空才覆盖默认地址，空 endpoint 时保留默认值。
        if (!host.empty() && !port.empty()) {
            // 按 host:port 形式拼接，IPv6 原始 host 的显示也依赖这一既有格式。
            mqtt_server_state.input = host + ":" + port;
        }
        // 标记初始化完成，后续不再用客户端值覆盖正在编辑的文本。
        mqtt_server_state.initialized = true;
    }
    // 返回可写地址状态。
    return mqtt_server_state;
}

/**
 * @brief 把 MQTT 连接状态枚举翻译为中文文案。
 */
const char *GetLoginConnectionStateText(RoboGo::io::MqttClient::ConnectionState connection_state) {
    // 按 MQTT 连接状态分支
    switch (connection_state) {
        // 空闲：从未发起连接
        case RoboGo::io::MqttClient::ConnectionState::Idle:
            // 未发起连接
            return "未登录";
        // 连接中
        case RoboGo::io::MqttClient::ConnectionState::Connecting:
            // 正在连接服务端
            return "连接中";
        // 已连接
        case RoboGo::io::MqttClient::ConnectionState::Connected:
            // 已成功连接
            return "已登录";
        // 失败并在重试
        case RoboGo::io::MqttClient::ConnectionState::Failed:
            // 连接失败正在重试
            return "连接失败，重试中";
        // 未定义的枚举值兜底
        default:
            // 未定义的枚举值
            return "未知状态";
    }
}

/**
 * @brief 根据连接状态返回对应的提示颜色（灰/黄/绿/红）。
 */
ImVec4 GetLoginConnectionStateColor(RoboGo::io::MqttClient::ConnectionState connection_state) {
    // 按连接状态选择提示色
    switch (connection_state) {
        // 空闲：中性灰
        case RoboGo::io::MqttClient::ConnectionState::Idle:
            // 灰色
            return ImVec4(0.7f, 0.7f, 0.75f, 1.0f);
        // 连接中：黄色（进行中）
        case RoboGo::io::MqttClient::ConnectionState::Connecting:
            // 黄色（进行中）
            return ImVec4(1.0f, 0.8f, 0.35f, 1.0f);
        // 已连接：绿色（成功）
        case RoboGo::io::MqttClient::ConnectionState::Connected:
            // 绿色（成功）
            return ImVec4(0.35f, 1.0f, 0.55f, 1.0f);
        // 失败：红色
        case RoboGo::io::MqttClient::ConnectionState::Failed:
            // 红色（失败）
            return ImVec4(1.0f, 0.45f, 0.45f, 1.0f);
        // 兜底白色
        default:
            // 白色兜底
            return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    }
}

/**
 * @brief 去除字符串首尾的 ASCII 空白字符（空格/制表/回车/换行）。
 * @note 思路：双指针分别从两端向中间收缩，跳过空白后取子串。
 */
std::string TrimAsciiWhitespace(std::string_view text) {
    // 判定 ASCII 空白字符
    auto is_space = [](char ch) {
        // 空白判定：空格/制表/回车/换行
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };

    // 从头扫描
    std::size_t start = 0;
    // 从前向后跳过前导空白
    while (start < text.size() && is_space(text[start])) {
        // 跳过前导空白
        start += 1;
    }
    // 从尾扫描
    std::size_t end = text.size();
    // 从后向前跳过尾部空白
    while (end > start && is_space(text[end - 1])) {
        // 跳过尾部空白
        end -= 1;
    }
    // 截取去空白后的子串
    return std::string(text.substr(start, end - start));
}

/**
 * @brief 解析用户输入的 MQTT 服务端地址（支持 "host:port" / "tcp://host:port" / IPv6 "[host]:port"），拆分出 host 与 port。
 * @note 思路：先去除空白、剥离可选 "tcp://" 前缀；按首 '[' 判定 IPv6，否则按冒号位置拆分；port 缺省填 3333 并校验数字范围 1-65535。
 */
bool ParseMqttServerEndpoint(const std::string &input, std::string &host, std::string &port, std::string &error_message) {
    // 先去除首尾空白
    std::string normalized = TrimAsciiWhitespace(input);
    // 去除后仍为空
    if (normalized.empty()) {
        // 提示需输入
        error_message = "请输入 MQTT 服务端地址";
        // 空地址直接判为非法
        return false;
    }
    // 剥离可选的 tcp:// 前缀
    if (normalized.starts_with("tcp://")) {
        // 去掉开头 6 个字符的 tcp 协议前缀
        normalized = normalized.substr(6);
    }
    // 再次去空白（前缀后可能残留）
    normalized = TrimAsciiWhitespace(normalized);
    // 剥掉前缀后可能变成空串
    if (normalized.empty()) {
        // 提示地址不能为空
        error_message = "服务端地址不能为空";
        // 解析失败
        return false;
    }

    // 待解析的主机部分
    std::string host_part;
    // 待解析的端口部分
    std::string port_part;
    // 以 '[' 开头 => 可能是 IPv6
    if (normalized.front() == '[') {
        // 找配对的 ']'
        const std::size_t close_bracket = normalized.find(']');
        // 缺少 ']'
        if (close_bracket == std::string::npos) {
            // 提示正确格式
            error_message = "IPv6 地址请使用 [地址]:端口 格式";
            // 缺少 ']' 无法确定 IPv6 主机边界
            return false;
        }
        // 取 '[' 与 ']' 之间的主机
        host_part = normalized.substr(1, close_bracket - 1);
        // ']' 后还有内容
        if (close_bracket + 1 < normalized.size()) {
            // 必须是 ':端口'
            if (normalized[close_bracket + 1] != ':') {
                // 否则报错
                error_message = "IPv6 地址后只能跟端口";
                // ']' 之后不是 ':' 则格式非法
                return false;
            }
            // 取 ':' 之后的端口
            port_part = normalized.substr(close_bracket + 2);
        }   // 结束 ']' 之后内容判断
    // 普通 host:port
    } else {
        // 第一个冒号
        const std::size_t first_colon = normalized.find(':');
        // 最后一个冒号
        const std::size_t last_colon = normalized.rfind(':');
        // 没有冒号 => 仅主机
        if (first_colon == std::string::npos) {
            // 没有冒号：整串都视为主机（端口留空走默认值）
            host_part = normalized;
        // 只有一个冒号 => host:port
        } else if (first_colon == last_colon) {
            // 冒号前为主机
            host_part = normalized.substr(0, first_colon);
            // 冒号后为端口
            port_part = normalized.substr(first_colon + 1);
        // 多个冒号且非 IPv6 => 非法
        } else {
            // 多个冒号且非 IPv6 形式，无法确定主机/端口边界
            error_message = "检测到多个冒号，请使用 [IPv6]:端口 格式";
            // 解析失败
            return false;
        }
    }

    // 去主机部分空白
    host_part = TrimAsciiWhitespace(host_part);
    // 去端口部分空白
    port_part = TrimAsciiWhitespace(port_part);
    // 主机为空
    if (host_part.empty()) {
        // 主机为空同样非法
        error_message = "服务端主机不能为空";
        // 解析失败
        return false;
    }
    // 端口缺省
    if (port_part.empty()) {
        // 使用默认端口 3333
        port_part = std::string(kDefaultMqttPort);
    }
    // 校验端口全为数字
    if (!std::ranges::all_of(port_part, [](char ch) { return ch >= '0' && ch <= '9'; })) {
        // 端口含非数字字符
        error_message = "端口必须为数字";
        // 解析失败
        return false;
    }

    // 字符串端口转整数
    const auto parsed_port = std::strtoll(port_part.c_str(), nullptr, 10);
    // 校验端口范围 1~65535
    if (parsed_port <= 0 || parsed_port > 65535) {
        // 端口超出 1~65535 合法区间
        error_message = "端口范围应为 1 - 65535";
        // 解析失败
        return false;
    }

    // 输出主机
    host = host_part;
    // 输出端口（规范化为数字串）
    port = std::to_string(parsed_port);
    // 解析成功，清空错误
    error_message.clear();
    // 解析成功
    return true;
}

/**
 * @brief 返回全局唯一的弹药兑换面板状态。
 */
AmmoPanelState &GetAmmoPanelState() {
    // 全局唯一弹药面板状态
    static AmmoPanelState ammo_panel_state;
    // 返回引用
    return ammo_panel_state;
}

/**
 * @brief 返回全局唯一的飞镖面板状态，并实时用远端同步的目标/闸门状态覆盖本地。
 */
DartPanelState &GetDartPanelState(const State &state) {
    // 全局唯一飞镖面板状态
    static DartPanelState dart_panel_state;
    // 收到远端飞镖同步
    if (state.dart_select_target_status_sync.has_value()) {
        // 本地与远端不一致时记调试日志，便于排查。
        if (dart_panel_state.target_id != state.dart_select_target_status_sync->target_id() ||
            // 本地目标或闸门开关与远端不一致时进入差异日志
            dart_panel_state.open != (state.dart_select_target_status_sync->open() != 0)) {
            // 日志：远端下发的目标编号
            SPDLOG_DEBUG("同步飞镖状态 target_id={} open={}",
                         // 日志参数占位（前半段格式串已写出）
                         state.dart_select_target_status_sync->target_id(),
                         // 日志参数：远端闸门状态（非 0 即开）
                         state.dart_select_target_status_sync->open() != 0);
        }
        // 用远端目标覆盖本地
        dart_panel_state.target_id = state.dart_select_target_status_sync->target_id();
        // 用远端闸门状态覆盖本地（非 0 即开）
        dart_panel_state.open = state.dart_select_target_status_sync->open() != 0;
    }
    // 返回（可能已同步的）状态引用
    return dart_panel_state;
}

/**
 * @brief 返回全局唯一的性能选择面板状态，并在收到远端同步时更新本地选项。
 * @note 思路：用 last_handled_remote_sync 去重已处理消息；若落在"本地下发后忽略窗口"内则跳过，避免刚下发又被远端覆盖。
 */
PerformancePanelState &GetPerformancePanelState(const State &state) {
    // 全局唯一性能面板状态
    static PerformancePanelState performance_panel_state;
    // 仅在收到"比上次更新"的远端同步时处理（用 last_handled 去重重复消息）。
    if (state.robot_performance_selection_sync.has_value() &&
        // 只在收到「比上次处理更晚」的同步时才覆盖（时间戳去重）
        performance_panel_state.last_handled_remote_sync < state.last_received_robot_performance_selection_sync) {
        // 更新去重标记
        performance_panel_state.last_handled_remote_sync = state.last_received_robot_performance_selection_sync;
        // 若落在"本地下发后忽略窗口"内，跳过远端覆盖，避免刚下发又被旧同步覆盖。
        if (state.last_received_robot_performance_selection_sync < performance_panel_state.ignore_remote_sync_until) {
            // 处于本地静默期：只记调试日志，不覆盖本地选择
            SPDLOG_DEBUG("忽略性能选择远端同步，等待本地下发结果稳定");
        // 不在静默期：采用远端值
        } else {
            // 同步发射机构选项
            performance_panel_state.shooter = state.robot_performance_selection_sync->shooter();
            // 同步底盘选项
            performance_panel_state.chassis = state.robot_performance_selection_sync->chassis();
            // 同步哨兵选项
            performance_panel_state.sentry_control = state.robot_performance_selection_sync->sentry_control();
        }
    }
    // 返回（可能已同步的）状态引用
    return performance_panel_state;
}

// 发送指令**不**顺带进入比赛模式——进入比赛只保留显式的「进入比赛」按钮。

/**
 * @brief 发送机器人性能选择指令，并标记一段"忽略远端同步"窗口。
 * @note 思路：先把 ignore_remote_sync_until 设为当前+5s，再把本地发射机构/底盘/哨兵选项下发到 "RobotPerformanceSelectionCommand"。
 */
void SendPerformanceSelection(PerformancePanelState &performance_state) {
    // 构造性能选择指令
    RobotPerformanceSelectionCommand performance_command;
    // 是否有至少一个合法字段需要下发
    bool has_field = false;
    // 2027 协议 2.2.23 只定义 1/2 两档：旧赛季的 3/4（近战/远程优先）不再下发
    if (performance_state.shooter == 1 || performance_state.shooter == 2) {
        // 填入发射机构选项
        performance_command.set_shooter(performance_state.shooter);
        has_field = true;
    }
    // 底盘同样只有 1=血量优先 / 2=功率优先
    if (performance_state.chassis == 1 || performance_state.chassis == 2) {
        // 填入底盘选项
        performance_command.set_chassis(performance_state.chassis);
        has_field = true;
    }
    // 哨兵控制方式：0=自动 / 1=半自动
    if (performance_state.sentry_control == 0 || performance_state.sentry_control == 1) {
        // 填入哨兵选项
        performance_command.set_sentry_control(performance_state.sentry_control);
        has_field = true;
    }
    // 没有合法字段（例如远端同步了旧枚举或尚未选择）就不发，避免把越界值送给服务器
    if (!has_field) {
        SPDLOG_DEBUG("性能选择没有合法字段，跳过下发 shooter={} chassis={} sentry={}",
                     performance_state.shooter, performance_state.chassis,
                     performance_state.sentry_control);
        return;
    }
    // 先标记一段"忽略远端同步"窗口，避免下发后立刻被旧的远端同步覆盖本地选择。
    performance_state.ignore_remote_sync_until = std::chrono::steady_clock::now() + kPerformanceSelectionRemoteSyncIgnoreDuration;
    // 发布（不进入比赛）
    RoboGo::io::CommandActions::Default().Performance(performance_command);
}

/**
 * @brief 渲染"标签 + 两个单选按钮"的一行，返回是否发生改变。
 * @note 思路：用 SameLine 把两个 RadioButton 对齐到指定 x 偏移；选中则更新 selected_value 并标记 changed。
 */
bool ShowLabeledRadioPair(const char *label,
                          // 参数：第一个选项按钮相对行首的 X 偏移
                          float first_option_x,
                          // 参数：第二个选项按钮相对行首的 X 偏移
                          float second_option_x,
                          // 参数：第一个选项的显示文案（含 ## 后的唯一 ID）
                          const char *first_option_label,
                          // 参数：第一个选项对应的枚举值
                          uint32_t first_value,
                          // 参数：第二个选项的显示文案
                          const char *second_option_label,
                          // 参数：第二个选项对应的枚举值
                          uint32_t second_value,
                          // 参数：引用传入的当前选中值，本函数会按点击结果改写
                          uint32_t &selected_value) {
    // 是否发生选项改变
    bool changed = false;
    // 渲染标签
    ImGui::Text("%s", label);
    // 第一个选项对齐到指定 X
    ImGui::SameLine(first_option_x);
    // 是否选中第一项
    if (ImGui::RadioButton(first_option_label, selected_value == first_value)) {
        // 更新选中值
        selected_value = first_value;
        // 标记改变
        changed = true;
    }
    // 第二个选项对齐到指定 X
    ImGui::SameLine(second_option_x);
    // 是否选中第二项
    if (ImGui::RadioButton(second_option_label, selected_value == second_value)) {
        // 更新选中值
        selected_value = second_value;
        // 标记改变
        changed = true;
    }
    // 返回是否改变（供调用方下发）
    return changed;
}

/**
 * @brief 渲染一个带选中态高亮的紧凑选项按钮。
 * @note 思路：选中时套用 selected_style（颜色突出），否则用默认紧凑样式；返回是否被点击。
 */
bool ShowCompactSelectionButton(const char *label, bool is_selected, const ButtonStyle &selected_style, const ImVec2 &size) {
    // 选中用高亮样式，否则默认紧凑样式
    ScopedStyle style = MakeButtonStyle(is_selected ? selected_style : kCompactOptionButtonStyle);
    // 渲染按钮并返回是否被点击
    return ImGui::Button(label, size);
}

}  // namespace RoboGo::panel::detail
