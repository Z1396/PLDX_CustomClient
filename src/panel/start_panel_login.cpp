// start_panel_login.cpp：开局登录/队伍选择/MQTT 地址/登录状态。
//
// 从 start_panel.cpp 拆出；共享状态与样式统一放在 start_panel_internal.hpp。
#include "start_panel_internal.hpp"

#include "imgui.h"
#include "imgui_internal.h"  // ImGui::GetScale
#include "app/config.hpp"
#include "app/number_parser.hpp"
#include "app/robot_registry.hpp"
#include "io/command_actions.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

namespace RoboGo::panel::detail {

using RoboGo::app::robot_registry::kLoginRobotIds;

constexpr auto kPerformanceSelectionRemoteSyncIgnoreDuration = std::chrono::seconds(5);

TeamRobotSelectionState &GetTeamRobotSelectionState() {
    static TeamRobotSelectionState selection_state;
    return selection_state;
}

MqttServerAddressState &GetMqttServerAddressState(RoboGo::io::MqttClient &mqtt_client) {
    static MqttServerAddressState mqtt_server_state;
    if (!mqtt_server_state.initialized) {
        const auto [host, port] = mqtt_client.get_server_endpoint();
        if (!host.empty() && !port.empty()) {
            mqtt_server_state.input = host + ":" + port;
        }
        mqtt_server_state.initialized = true;
    }
    return mqtt_server_state;
}

/**
 * @brief 把 MQTT 连接状态枚举翻译为中文文案。
 */
const char *GetLoginConnectionStateText(RoboGo::io::MqttClient::ConnectionState connection_state) {
    switch (connection_state) {   // 按 MQTT 连接状态分支
        case RoboGo::io::MqttClient::ConnectionState::Idle:   // 空闲：从未发起连接
            return "未登录";                                        // 未发起连接
        case RoboGo::io::MqttClient::ConnectionState::Connecting:   // 连接中
            return "连接中";                                        // 正在连接服务端
        case RoboGo::io::MqttClient::ConnectionState::Connected:   // 已连接
            return "已登录";                                        // 已成功连接
        case RoboGo::io::MqttClient::ConnectionState::Failed:   // 失败并在重试
            return "连接失败，重试中";                              // 连接失败正在重试
        default:   // 未定义的枚举值兜底
            return "未知状态";                                      // 未定义的枚举值
    }
}

/**
 * @brief 根据连接状态返回对应的提示颜色（灰/黄/绿/红）。
 */
ImVec4 GetLoginConnectionStateColor(RoboGo::io::MqttClient::ConnectionState connection_state) {
    switch (connection_state) {   // 按连接状态选择提示色
        case RoboGo::io::MqttClient::ConnectionState::Idle:   // 空闲：中性灰
            return ImVec4(0.7f, 0.7f, 0.75f, 1.0f);                 // 灰色
        case RoboGo::io::MqttClient::ConnectionState::Connecting:   // 连接中：黄色（进行中）
            return ImVec4(1.0f, 0.8f, 0.35f, 1.0f);                 // 黄色（进行中）
        case RoboGo::io::MqttClient::ConnectionState::Connected:   // 已连接：绿色（成功）
            return ImVec4(0.35f, 1.0f, 0.55f, 1.0f);                // 绿色（成功）
        case RoboGo::io::MqttClient::ConnectionState::Failed:   // 失败：红色
            return ImVec4(1.0f, 0.45f, 0.45f, 1.0f);                // 红色（失败）
        default:   // 兜底白色
            return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);                  // 白色兜底
    }
}

/**
 * @brief 去除字符串首尾的 ASCII 空白字符（空格/制表/回车/换行）。
 * @note 思路：双指针分别从两端向中间收缩，跳过空白后取子串。
 */
std::string TrimAsciiWhitespace(std::string_view text) {
    auto is_space = [](char ch) {                                   // 判定 ASCII 空白字符
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';   // 空白判定：空格/制表/回车/换行
    };

    std::size_t start = 0;                                          // 从头扫描
    while (start < text.size() && is_space(text[start])) {   // 从前向后跳过前导空白
        start += 1;                                                 // 跳过前导空白
    }
    std::size_t end = text.size();                                  // 从尾扫描
    while (end > start && is_space(text[end - 1])) {   // 从后向前跳过尾部空白
        end -= 1;                                                   // 跳过尾部空白
    }
    return std::string(text.substr(start, end - start));            // 截取去空白后的子串
}

/**
 * @brief 解析用户输入的 MQTT 服务端地址（支持 "host:port" / "tcp://host:port" / IPv6 "[host]:port"），拆分出 host 与 port。
 * @note 思路：先去除空白、剥离可选 "tcp://" 前缀；按首 '[' 判定 IPv6，否则按冒号位置拆分；port 缺省填 3333 并校验数字范围 1-65535。
 */
bool ParseMqttServerEndpoint(const std::string &input, std::string &host, std::string &port, std::string &error_message) {
    std::string normalized = TrimAsciiWhitespace(input);              // 先去除首尾空白
    if (normalized.empty()) {                                         // 去除后仍为空
        error_message = "请输入 MQTT 服务端地址";                     // 提示需输入
        return false;   // 空地址直接判为非法
    }
    if (normalized.starts_with("tcp://")) {                           // 剥离可选的 tcp:// 前缀
        normalized = normalized.substr(6);   // 去掉开头 6 个字符的 tcp 协议前缀
    }
    normalized = TrimAsciiWhitespace(normalized);                     // 再次去空白（前缀后可能残留）
    if (normalized.empty()) {   // 剥掉前缀后可能变成空串
        error_message = "服务端地址不能为空";   // 提示地址不能为空
        return false;   // 解析失败
    }

    std::string host_part;                                            // 待解析的主机部分
    std::string port_part;                                            // 待解析的端口部分
    if (normalized.front() == '[') {                                  // 以 '[' 开头 => 可能是 IPv6
        const std::size_t close_bracket = normalized.find(']');       // 找配对的 ']'
        if (close_bracket == std::string::npos) {                     // 缺少 ']'
            error_message = "IPv6 地址请使用 [地址]:端口 格式";       // 提示正确格式
            return false;   // 缺少 ']' 无法确定 IPv6 主机边界
        }
        host_part = normalized.substr(1, close_bracket - 1);          // 取 '[' 与 ']' 之间的主机
        if (close_bracket + 1 < normalized.size()) {                  // ']' 后还有内容
            if (normalized[close_bracket + 1] != ':') {               // 必须是 ':端口'
                error_message = "IPv6 地址后只能跟端口";             // 否则报错
                return false;   // ']' 之后不是 ':' 则格式非法
            }
            port_part = normalized.substr(close_bracket + 2);         // 取 ':' 之后的端口
        }   // 结束 ']' 之后内容判断
    } else {                                                          // 普通 host:port
        const std::size_t first_colon = normalized.find(':');         // 第一个冒号
        const std::size_t last_colon = normalized.rfind(':');         // 最后一个冒号
        if (first_colon == std::string::npos) {                       // 没有冒号 => 仅主机
            host_part = normalized;   // 没有冒号：整串都视为主机（端口留空走默认值）
        } else if (first_colon == last_colon) {                       // 只有一个冒号 => host:port
            host_part = normalized.substr(0, first_colon);           // 冒号前为主机
            port_part = normalized.substr(first_colon + 1);          // 冒号后为端口
        } else {                                                      // 多个冒号且非 IPv6 => 非法
            error_message = "检测到多个冒号，请使用 [IPv6]:端口 格式";   // 多个冒号且非 IPv6 形式，无法确定主机/端口边界
            return false;   // 解析失败
        }
    }

    host_part = TrimAsciiWhitespace(host_part);                       // 去主机部分空白
    port_part = TrimAsciiWhitespace(port_part);                       // 去端口部分空白
    if (host_part.empty()) {                                          // 主机为空
        error_message = "服务端主机不能为空";   // 主机为空同样非法
        return false;   // 解析失败
    }
    if (port_part.empty()) {                                          // 端口缺省
        port_part = std::string(kDefaultMqttPort);                    // 使用默认端口 3333
    }
    if (!std::ranges::all_of(port_part, [](char ch) { return ch >= '0' && ch <= '9'; })) { // 校验端口全为数字
        error_message = "端口必须为数字";   // 端口含非数字字符
        return false;   // 解析失败
    }

    const auto parsed_port = std::strtoll(port_part.c_str(), nullptr, 10); // 字符串端口转整数
    if (parsed_port <= 0 || parsed_port > 65535) {                      // 校验端口范围 1~65535
        error_message = "端口范围应为 1 - 65535";   // 端口超出 1~65535 合法区间
        return false;   // 解析失败
    }

    host = host_part;                                                 // 输出主机
    port = std::to_string(parsed_port);                               // 输出端口（规范化为数字串）
    error_message.clear();                                            // 解析成功，清空错误
    return true;   // 解析成功
}

/**
 * @brief 返回全局唯一的弹药兑换面板状态。
 */
AmmoPanelState &GetAmmoPanelState() {
    static AmmoPanelState ammo_panel_state;                          // 全局唯一弹药面板状态
    return ammo_panel_state;                                         // 返回引用
}

/**
 * @brief 返回全局唯一的飞镖面板状态，并实时用远端同步的目标/闸门状态覆盖本地。
 */
DartPanelState &GetDartPanelState(const State &state) {
    static DartPanelState dart_panel_state;                           // 全局唯一飞镖面板状态
    if (state.dart_select_target_status_sync.has_value()) {           // 收到远端飞镖同步
        // 本地与远端不一致时记调试日志，便于排查。
        if (dart_panel_state.target_id != state.dart_select_target_status_sync->target_id() ||
            dart_panel_state.open != (state.dart_select_target_status_sync->open() != 0)) {   // 本地目标或闸门开关与远端不一致时进入差异日志
            SPDLOG_DEBUG("同步飞镖状态 target_id={} open={}",   // 日志：远端下发的目标编号
                         state.dart_select_target_status_sync->target_id(),   // 日志参数占位（前半段格式串已写出）
                         state.dart_select_target_status_sync->open() != 0);   // 日志参数：远端闸门状态（非 0 即开）
        }
        dart_panel_state.target_id = state.dart_select_target_status_sync->target_id(); // 用远端目标覆盖本地
        dart_panel_state.open = state.dart_select_target_status_sync->open() != 0;      // 用远端闸门状态覆盖本地（非 0 即开）
    }
    return dart_panel_state;                                          // 返回（可能已同步的）状态引用
}

/**
 * @brief 返回全局唯一的性能选择面板状态，并在收到远端同步时更新本地选项。
 * @note 思路：用 last_handled_remote_sync 去重已处理消息；若落在"本地下发后忽略窗口"内则跳过，避免刚下发又被远端覆盖。
 */
PerformancePanelState &GetPerformancePanelState(const State &state) {
    static PerformancePanelState performance_panel_state;             // 全局唯一性能面板状态
    // 仅在收到"比上次更新"的远端同步时处理（用 last_handled 去重重复消息）。
    if (state.robot_performance_selection_sync.has_value() &&
        performance_panel_state.last_handled_remote_sync < state.last_received_robot_performance_selection_sync) {   // 只在收到「比上次处理更晚」的同步时才覆盖（时间戳去重）
        performance_panel_state.last_handled_remote_sync = state.last_received_robot_performance_selection_sync; // 更新去重标记
        // 若落在"本地下发后忽略窗口"内，跳过远端覆盖，避免刚下发又被旧同步覆盖。
        if (state.last_received_robot_performance_selection_sync < performance_panel_state.ignore_remote_sync_until) {
            SPDLOG_DEBUG("忽略性能选择远端同步，等待本地下发结果稳定");   // 处于本地静默期：只记调试日志，不覆盖本地选择
        } else {   // 不在静默期：采用远端值
            performance_panel_state.shooter = state.robot_performance_selection_sync->shooter();       // 同步发射机构选项
            performance_panel_state.chassis = state.robot_performance_selection_sync->chassis();       // 同步底盘选项
            performance_panel_state.sentry_control = state.robot_performance_selection_sync->sentry_control(); // 同步哨兵选项
        }
    }
    return performance_panel_state;                                   // 返回（可能已同步的）状态引用
}

// 发送指令**不**顺带进入比赛模式——进入比赛只保留显式的「进入比赛」按钮。

/**
 * @brief 发送机器人性能选择指令，并标记一段"忽略远端同步"窗口。
 * @note 思路：先把 ignore_remote_sync_until 设为当前+5s，再把本地发射机构/底盘/哨兵选项下发到 "RobotPerformanceSelectionCommand"。
 */
void SendPerformanceSelection(PerformancePanelState &performance_state) {
    // 先标记一段"忽略远端同步"窗口，避免下发后立刻被旧的远端同步覆盖本地选择。
    performance_state.ignore_remote_sync_until = std::chrono::steady_clock::now() + kPerformanceSelectionRemoteSyncIgnoreDuration;
    RobotPerformanceSelectionCommand performance_command;             // 构造性能选择指令
    performance_command.set_shooter(performance_state.shooter);       // 填入发射机构选项
    performance_command.set_chassis(performance_state.chassis);       // 填入底盘选项
    performance_command.set_sentry_control(performance_state.sentry_control); // 填入哨兵选项
    RoboGo::io::CommandActions::Default().Performance(performance_command); // 发布（不进入比赛）
}

/**
 * @brief 渲染"标签 + 两个单选按钮"的一行，返回是否发生改变。
 * @note 思路：用 SameLine 把两个 RadioButton 对齐到指定 x 偏移；选中则更新 selected_value 并标记 changed。
 */
bool ShowLabeledRadioPair(const char *label,
                          float first_option_x,   // 参数：第一个选项按钮相对行首的 X 偏移
                          float second_option_x,   // 参数：第二个选项按钮相对行首的 X 偏移
                          const char *first_option_label,   // 参数：第一个选项的显示文案（含 ## 后的唯一 ID）
                          uint32_t first_value,   // 参数：第一个选项对应的枚举值
                          const char *second_option_label,   // 参数：第二个选项的显示文案
                          uint32_t second_value,   // 参数：第二个选项对应的枚举值
                          uint32_t &selected_value) {   // 参数：引用传入的当前选中值，本函数会按点击结果改写
    bool changed = false;                                             // 是否发生选项改变
    ImGui::Text("%s", label);                                         // 渲染标签
    ImGui::SameLine(first_option_x);                                  // 第一个选项对齐到指定 X
    if (ImGui::RadioButton(first_option_label, selected_value == first_value)) { // 是否选中第一项
        selected_value = first_value;                                  // 更新选中值
        changed = true;                                               // 标记改变
    }
    ImGui::SameLine(second_option_x);                                 // 第二个选项对齐到指定 X
    if (ImGui::RadioButton(second_option_label, selected_value == second_value)) { // 是否选中第二项
        selected_value = second_value;                                 // 更新选中值
        changed = true;                                               // 标记改变
    }
    return changed;                                                   // 返回是否改变（供调用方下发）
}

/**
 * @brief 渲染一个带选中态高亮的紧凑选项按钮。
 * @note 思路：选中时套用 selected_style（颜色突出），否则用默认紧凑样式；返回是否被点击。
 */
bool ShowCompactSelectionButton(const char *label, bool is_selected, const ButtonStyle &selected_style, const ImVec2 &size) {
    ScopedStyle style = MakeButtonStyle(is_selected ? selected_style : kCompactOptionButtonStyle); // 选中用高亮样式，否则默认紧凑样式
    return ImGui::Button(label, size);                                       // 渲染按钮并返回是否被点击
}

/**
 * @brief 根据所选队伍返回机器人按钮对应的高亮样式（红队/蓝队色）。
 */
const ButtonStyle &GetSelectedRobotButtonStyle(const TeamRobotSelectionState &selection_state) {
    // 根据所选队伍返回对应的机器人高亮样式（红队红 / 蓝队蓝）。
    return selection_state.selected_team == 0 ? kSelectedRedRobotButtonStyle : kSelectedBlueRobotButtonStyle;
}

/**
 * @brief 处理"登录"按钮：校验地址合法性后把服务端端点与客户 ID 写入 MQTT 客户端。
 * @note 思路：先解析地址；失败则将错误原因回填到输入框状态并返回；成功则设置端点与 client_id 为当前 robot_id。
 */
bool SubmitLoginSelection(RoboGo::io::MqttClient &mqtt_client) {
    MqttServerAddressState &mqtt_server_state = GetMqttServerAddressState(mqtt_client); // 取全局地址输入状态
    std::string mqtt_host;                                             // 解析出的主机
    std::string mqtt_port;                                             // 解析出的端口
    std::string parse_error;                                           // 解析错误信息
    if (!ParseMqttServerEndpoint(mqtt_server_state.input, mqtt_host, mqtt_port, parse_error)) { // 校验并拆分地址
        mqtt_server_state.error_message = parse_error;                 // 把错误回填到输入框状态
        SPDLOG_WARN("登录按钮点击失败，MQTT服务端地址非法 input={} reason={}", // 记录警告日志
                    mqtt_server_state.input,   // 日志参数：用户输入的原始地址串
                    parse_error);   // 日志参数：解析失败的具体原因
        return false;                                                  // 解析失败，阻止登录
    }   // 结束解析失败分支（阻止登录）
    mqtt_server_state.error_message.clear();                           // 解析成功，清空错误提示

    TeamRobotSelectionState &selection_state = GetTeamRobotSelectionState(); // 取全局队伍/机器人选择
    int current_robot_id = kLoginRobotIds[selection_state.selected_team][selection_state.selected_robot]; // 计算实际 robot_id
    SPDLOG_INFO("登录按钮点击 selected_team={} selected_robot={} client_id={} mqtt_server={}:{}", // 记录登录信息
                selection_state.selected_team,   // 日志参数：选中的队伍下标（0 红 / 1 蓝）
                selection_state.selected_robot,   // 日志参数：选中的机器人序号
                current_robot_id,   // 日志参数：实际 robot_id，同时用作 MQTT client_id
                mqtt_host,   // 日志参数：解析出的主机
                mqtt_port);   // 日志参数：解析出的端口
    // 登录成功即把"归一化后的 host:port"写进用户配置：下次启动自动预填，避免现场反复手输（输错一位就要排查半天）。
    // 必须在 move 之前保存：下面 set_server_endpoint 会把 mqtt_host/mqtt_port 移走。
    RoboGo::app::SaveConfiguredMqttServer(mqtt_host + ":" + mqtt_port); // 只存 host:port，前缀由启动时统一补
    mqtt_client.set_server_endpoint(std::move(mqtt_host), std::move(mqtt_port)); // 设置 MQTT 服务端端点
    mqtt_client.set_client_id(std::to_string(current_robot_id));      // 以 robot_id 作为 client_id 连接
    logged_in_robot_id = static_cast<uint32_t>(current_robot_id);     // 记住身份：服务器消息到达前也能判断自己是哪个兵种
    // 记录"这次登录用的是不是指挥手槽位"：2027 指挥手登空中系统 6 号，而 6 号本身是合法兵种，
    // 光看 robot_id 分不出"指挥手"和"空中系统操作手"，后续只能靠这个角色标志区分身份。
    set_commander_role(selection_state.selected_robot == kCommanderLoginSlot);
    return true;                                                      // 登录参数已写入，返回成功
}

/**
 * @brief 根据连接状态计算登录/队伍选择子面板所需高度（已登录时仅显示退出按钮，更矮）。
 * @note 思路：按各文本行/按钮高度与间距累加；已连接分支走精简布局。
 */
float GetLoginPanelHeight(RoboGo::io::MqttClient::ConnectionState connection_state) {
    const ImGuiStyle &style = ImGui::GetStyle();                      // 取全局 ImGui 样式（含间距/内边距）
    const float scale = ImGui::GetScale();                            // DPI 缩放比例
    const float text_line_height = ImGui::GetTextLineHeight();        // 单行文本高度
    const float frame_height = ImGui::GetFrameHeight();               // 控件（按钮/输入框）高度
    const float team_button_height = std::max(frame_height, kLoginTeamButtonHeight * scale);   // 队伍按钮高度（不小于框高）
    const float robot_button_height = std::max(frame_height, kLoginRobotButtonHeight * scale); // 机器人按钮高度

    if (connection_state == RoboGo::io::MqttClient::ConnectionState::Connected) { // 已连接：仅显示退出按钮，更矮
        const float logout_button_height = std::max(frame_height, text_line_height + kRecoverButtonStyle.padding.y * 2.0f); // 退出按钮高度
        const float content_height = text_line_height +                          // 状态文本行
                                     style.SeparatorSize +                       // 分隔线
                                     style.ItemSpacing.y * 2.0f +                // 两段间距
                                     logout_button_height;                        // 退出按钮
        return content_height + style.WindowPadding.y * 2.0f;                     // 加上窗口上下内边距
    }   // 结束已连接分支（精简布局）

    // 未连接：累计各文本行/按钮/间距得到内容高度。
    const float content_height = text_line_height +
                                 kLoginStatusGap * scale +   // 状态文本行下的间距
                                 text_line_height +   // 队伍标题行
                                 team_button_height +   // 队伍按钮高度
                                 kLoginSectionGap * scale +   // 区块间距
                                 text_line_height +   // 机器人标题行
                                 robot_button_height +   // 机器人按钮高度
                                 kLoginSectionGap * scale +   // 区块间距
                                 text_line_height +   // MQTT 标题行
                                 frame_height +   // MQTT 输入框高度
                                 text_line_height +   // 错误提示占位行
                                 text_line_height;   // 预留一行余量，避免文本换行时被裁切

    return content_height + style.WindowPadding.y * 2.0f + kLoginPanelBottomPadding * scale; // 加上内边距与底部留白
}

/**
 * @brief 渲染"连接状态"一行（带颜色）。
 */
void ShowLoginStatus(RoboGo::io::MqttClient::ConnectionState connection_state) {
    ImGui::AlignTextToFramePadding();                                // 文本对齐到控件内边距
    ImGui::TextDisabled("连接状态");                                 // 渲染"连接状态"标签（灰色）
    ImGui::SameLine(0.0f, 8.0f);                                     // 与标签同行，间隔 8px
    ScopedStyle status_style = MakeTextColorStyle(GetLoginConnectionStateColor(connection_state)); // 按状态取颜色样式
    ImGui::TextUnformatted(GetLoginConnectionStateText(connection_state)); // 显示状态中文文案
}

/**
 * @brief 渲染队伍选择（红队/蓝队两个并排按钮），点击更新选中队伍。
 */
void ShowLoginTeamSelection(TeamRobotSelectionState &selection_state) {
    const float button_gap = ImGui::GetStyle().ItemSpacing.x;        // 相邻控件水平间距
    const float button_width = (ImGui::GetContentRegionAvail().x - button_gap) * 0.5f; // 两按钮均分可用宽度
    const float button_height = kLoginTeamButtonHeight * ImGui::GetScale(); // 按钮高度（随缩放）

    ImGui::TextDisabled("队伍");                                      // 灰色标题"队伍"
    if (ShowCompactSelectionButton("红队##team0",                      // 红队按钮（## 后用于区分 ID）
                                   selection_state.selected_team == 0,   // 选中态：当前队伍就是红队
                                   kSelectedRedTeamButtonStyle,   // 红队选中高亮样式
                                   ImVec2(button_width, button_height))) {   // 按钮尺寸：均分宽度 × 固定高度
        selection_state.selected_team = 0;                           // 选中红队
        SPDLOG_INFO("登录面板选择队伍=红队");   // 记录队伍选择结果
    }
    ImGui::SameLine();                                                // 蓝队与红队同行排列
    if (ShowCompactSelectionButton("蓝队##team1",   // 蓝队按钮（## 后为 ImGui 内部唯一 ID）
                                   selection_state.selected_team == 1,   // 选中态：当前队伍是蓝队
                                   kSelectedBlueTeamButtonStyle,   // 蓝队选中高亮样式
                                   ImVec2(button_width, button_height))) {   // 按钮尺寸
        selection_state.selected_team = 1;                           // 选中蓝队
        SPDLOG_INFO("登录面板选择队伍=蓝队");   // 记录队伍选择结果
    }
}

/**
 * @brief 渲染可选身份按钮（一行等宽排列），点击更新选中身份。
 */
void ShowLoginRobotSelection(TeamRobotSelectionState &selection_state) {
    const int robot_count = static_cast<int>(kLoginRobotNames.size());   // 可选身份数量（重装 / 3 / 4 / 指挥手）
    const float button_gap = ImGui::GetStyle().ItemSpacing.x;        // 相邻控件水平间距
    const float button_width = (ImGui::GetContentRegionAvail().x - button_gap * static_cast<float>(robot_count - 1)) /
                               static_cast<float>(robot_count);      // 按数量等分宽度（间隙数为数量减一）
    const float button_height = kLoginRobotButtonHeight * ImGui::GetScale(); // 按钮高度（随缩放）

    ImGui::TextDisabled("机器人");                                    // 灰色标题"机器人"
    for (int i = 0; i < robot_count; i++) { // 遍历全部可选身份
        if (i > 0) {   // 首个按钮独占行首，其余需要 SameLine
            ImGui::SameLine();                                        // 除首个外均同行排列
        }
        if (ShowCompactSelectionButton(kLoginRobotNames[i],           // 按钮标签（兵种名）
                                       selection_state.selected_robot == i,   // 选中态：当前序号就是 i
                                       GetSelectedRobotButtonStyle(selection_state), // 按队伍取高亮样式
                                       ImVec2(button_width, button_height))) {   // 按钮尺寸（等宽等高等分）
            selection_state.selected_robot = i;                       // 选中第 i 个机器人
            SPDLOG_INFO("登录面板选择机器人 label={} robot_id={}",    // 记录选择
                        kLoginRobotNames[i],   // 日志参数：被点击的兵种名
                        kLoginRobotIds[selection_state.selected_team][selection_state.selected_robot]);   // 日志参数：选择后对应的实际 robot_id
        }
    }
}

/**
 * @brief 渲染 MQTT 服务端地址输入框，并在解析错误/连接失败时给出提示。
 * @note 2027 正式地址是 192.168.12.1，本地联调用 127.0.0.1。输入框右侧只保留一个切换键：
 *       按钮直接显示当前状态「本地 / 比赛 / 手动」，点击在本地与比赛之间切换；
 *       手动输入的地址显示为「手动」，输入框内容不会被强制覆盖。
 */
void ShowMqttServerEndpointInput(RoboGo::io::MqttClient &mqtt_client) {
    MqttServerAddressState &mqtt_server_state = GetMqttServerAddressState(mqtt_client); // 取全局地址输入状态
    ImGui::TextDisabled("MQTT 服务端");                               // 灰色标题
    ImGui::Dummy(ImVec2(0.0f, kLoginMqttInputTopMargin * ImGui::GetScale())); // 顶部留白
    {   // 局部作用域：输入框样式只在此块内生效
        ScopedStyle input_style = MakeInputStyle();                   // 套用输入框样式
        constexpr const char *kLocalEndpoint = "127.0.0.1:3333";      // mock_rm_server.py 默认地址
        constexpr const char *kCompetitionEndpoint = "192.168.12.1:3333"; // 2027 正式赛场地址
        const bool at_local = mqtt_server_state.input == kLocalEndpoint;
        const bool at_competition = mqtt_server_state.input == kCompetitionEndpoint;
        // 一个切换键：按当前地址显示「本地 / 比赛 / 手动」，点击在本地与比赛之间轮换。
        const char *mode_label = at_local ? "本地" : (at_competition ? "比赛" : "手动");
        const float toggle_button_width =
                std::max({ImGui::CalcTextSize("本地").x, ImGui::CalcTextSize("比赛").x,
                          ImGui::CalcTextSize("手动").x})
                + ImGui::GetStyle().FramePadding.x * 2.0f;
        const float input_width = ImGui::GetContentRegionAvail().x - toggle_button_width - ImGui::GetStyle().ItemSpacing.x; // 输入框让出按钮宽度
        ImGui::SetNextItemWidth(input_width > 80.0f ? input_width : ImGui::GetContentRegionAvail().x); // 输入框宽度（极窄窗口下退回整行）
        if (ImGui::InputText("##mqtt_server_address", &mqtt_server_state.input)) { // 绑定到输入串
            mqtt_server_state.error_message.clear();                  // 用户编辑即清除旧错误提示
        }
        ImGui::SameLine();                                            // 切换键与输入框同行
        if (ImGui::Button(mode_label)) {                               // 点击轮换：本地 ⇄ 比赛
            mqtt_server_state.input = at_local ? kCompetitionEndpoint : kLocalEndpoint;
            mqtt_server_state.error_message.clear();                  // 清掉旧的解析错误
            SPDLOG_INFO("MQTT 地址切换为 {}:{}",                        // 记录操作，便于复盘
                        at_local ? "比赛" : "本地", mqtt_server_state.input);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {      // 悬停说明
            ImGui::SetTooltip("点击切换：本地 127.0.0.1:3333 ⇄ 比赛 192.168.12.1:3333\n手动输入的地址会显示为「手动」");
        }
    }   // 结束作用域（ScopedStyle 析构自动弹样式）
    if (!mqtt_server_state.error_message.empty()) {                   // 存在解析错误
        ScopedStyle error_style = MakeTextColorStyle(ImVec4(1.0f, 0.45f, 0.45f, 1.0f)); // 红色文本样式
        ImGui::TextWrapped("%s", mqtt_server_state.error_message.c_str()); // 自动换行显示错误
    } else if (mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Failed) { // 地址合法但连不上
        ScopedStyle hint_style = MakeTextColorStyle(ImVec4(1.0f, 0.72f, 0.3f, 1.0f)); // 橙色提示
        ImGui::TextUnformatted("连不上：本地用 127.0.0.1:3333，比赛用 192.168.12.1:3333");  // 直接写清两种地址
    } else {   // 无解析错误
        ImGui::TextDisabled(" ");                                     // 无错误时用空格占位保持布局
    }
}

/**
 * @brief 渲染已登录时的"退出登录"面板（置空 client_id 触发断开）。
 */
void ShowLogoutPanel(RoboGo::io::MqttClient &mqtt_client) {
    ScopedTitledPanel logout_panel("LogoutPanel", ImGui::GetContentRegionAvail().x, "登录控制", ImVec4(1.0f, 0.3f, 0.3f, 1.0f)); // 红色标题子面板
    ScopedStyle logout_button_style = MakeButtonStyle(kLogoutButtonStyle); // Danger 层级：低饱和红
    if (ImGui::Button("退出登录")) {                                   // 点击退出登录
        SPDLOG_INFO("退出登录按钮点击 client_id={}", mqtt_client.get_client_id()); // 记录当前 client_id
        mqtt_client.set_client_id("");                                // 置空 client_id 触发断开
    }
}

/**
 * @brief 登录/队伍选择区域的容器：已连接时显示退出登录面板，否则显示完整登录表单。高度策略：不再只用 GetLoginPanelHeight 的手算值，而是"上一帧实测内容高度"自校准。
 *        手算值漏算了 ImGui 每行之间的 ItemSpacing.y，子窗口会比内容矮几个像素；子窗口又是固定高度 + NoScrollbar，最后一行（机器人 4 个按钮）的下沿正好被裁剪矩形切平——表现就是按钮底部没有圆角、
 *        像被一块空白面板盖住。改成实测后，任何 DPI、任何提示文案换行都能刚好包住内容。
 */
void ShowTeamRobotSelection(RoboGo::io::MqttClient &mqtt_client) {
    TeamRobotSelectionState &selection_state = GetTeamRobotSelectionState(); // 取全局选择状态
    const auto connection_state = mqtt_client.get_connection_state();        // 取当前连接状态

    // 上一帧实测的内容高度（不含子窗口上下内边距）；0 表示还没测过。
    static float measured_content_height = 0.0f;
    static int measured_connection_state = -1;   // 上一次测量时的连接状态：状态一变布局就变，必须重测
    if (static_cast<int>(connection_state) != measured_connection_state) {   // 连接状态发生变化
        measured_content_height = 0.0f;          // 丢弃旧测量值，回到手算（首帧最多裁 4px，肉眼不可见）
        measured_connection_state = static_cast<int>(connection_state);      // 记录新状态
    }

    const ImGuiStyle &style = ImGui::GetStyle();                             // 取全局样式（要用 WindowPadding）
    const float selection_panel_height = measured_content_height > 0.0f      // 有实测值就用实测值
            ? measured_content_height + style.WindowPadding.y * 2.0f + kLoginPanelBottomPadding * ImGui::GetScale()  // 内容 + 上下内边距
            : GetLoginPanelHeight(connection_state);                         // 首帧/状态刚变：用手算值兜底
    ScopedChildWindow selection_panel("TeamRobotSelection",                  // 开一个不可滚动的子窗口
                                      ImVec2(0, selection_panel_height),   // 宽度 0 表示撑满可用宽度，高度见上面的策略
                                      false,   // 无边框，融入父面板背景
                                      ImGuiWindowFlags_NoScrollbar);   // 禁止滚动条，避免出现多余滚动条占位

    if (connection_state == RoboGo::io::MqttClient::ConnectionState::Connected) { // 已登录
        ShowLogoutPanel(mqtt_client);                                 // 仅显示退出面板
        return;                                                       // 提前结束，不再显示表单
    }   // 结束已登录分支

    ScopedStyle compact_spacing_style;                                 // 收紧子面板内间距
    compact_spacing_style.PushVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 4.0f));   // 把控件行/列间距收紧为 (8,4)，让表单更紧凑

    const float content_top = ImGui::GetCursorPosY();                  // 记录内容起点（窗口局部坐标），用于结束处算实测高度

    ShowLoginStatus(connection_state);                                // 连接状态行
    ImGui::Dummy(ImVec2(0.0f, kLoginSectionGap * ImGui::GetScale())); // 区块间距
    ShowMqttServerEndpointInput(mqtt_client);                         // 地址输入框
    ImGui::Dummy(ImVec2(0.0f, kLoginStatusGap * ImGui::GetScale()));  // 状态与队伍间间距
    ShowLoginTeamSelection(selection_state);                          // 队伍选择
    ImGui::Dummy(ImVec2(0.0f, kLoginSectionGap * ImGui::GetScale())); // 区块间距
    ShowLoginRobotSelection(selection_state);                         // 机器人选择

    // 画完最后一项后，光标位置减去起点就是这段内容的真实高度（ImGui 即使裁剪绘制也会正常推进光标）。
    measured_content_height = ImGui::GetCursorPosY() - content_top;    // 供下一帧确定子窗口高度
}

/**
 * @brief 本地联调用的自动登录钩子——设置了环境变量 ROBOGO_DEV_ROBOT_ID 时，直接以该编号作为 client_id 连接。
 * @note 思路：只在首次调用时执行一次；未设置环境变量则完全不影响原有登录流程（比赛现场不会设置它）。配套 tools/mock_rm_server.py 使用，可跳过每次点选队伍/机器人，
 *        方便验证 HUD 排版。
 */
void ApplyDevAutoLogin(RoboGo::io::MqttClient &mqtt_client) {
    static bool already_applied = false;                                  // 保证只执行一次
    if (already_applied) {                                                // 已执行过
        return;                                                           // 直接返回
    }
    already_applied = true;                                               // 标记已执行
    const char *dev_robot_id = std::getenv("ROBOGO_DEV_ROBOT_ID");        // 读取调试用 robot_id
    if (dev_robot_id == nullptr || *dev_robot_id == '\0') {               // 未设置或为空
        return;                                                           // 走正常登录流程
    }
    const char *dev_host = std::getenv("ROBOGO_DEV_MQTT_HOST");           // 可选：覆盖 broker 地址
    const char *dev_port = std::getenv("ROBOGO_DEV_MQTT_PORT");           // 可选：覆盖 broker 端口
    mqtt_client.set_server_endpoint(dev_host != nullptr && *dev_host != '\0' ? dev_host : "127.0.0.1",  // 默认本地假数据源
                                    dev_port != nullptr && *dev_port != '\0' ? dev_port : "3333");      // 默认 3333
    mqtt_client.set_client_id(dev_robot_id);                              // 以指定编号连接，触发 MQTT 握手
    logged_in_robot_id = RoboGo::app::ParseInteger<uint32_t>(dev_robot_id).value_or(0u);  // 联调身份：非法 ID 记 0
    // 可选：把本次会话标记为"指挥手"，方便联调指挥台（ROBOGO_DEV_COMMANDER=1）。
    const char *dev_commander = std::getenv("ROBOGO_DEV_COMMANDER");      // 读取指挥手调试开关
    if (dev_commander != nullptr && dev_commander[0] == '1' && dev_commander[1] == '\0') {   // 严格等于 "1"
        set_commander_role(true);                                         // 以指挥手身份进入
    }
    SPDLOG_INFO("调试自动登录已启用 client_id={} server={}:{}",            // 记录一条日志便于确认
                dev_robot_id,                                             // 机器人编号
                dev_host != nullptr ? dev_host : "127.0.0.1",             // 实际使用的主机
                dev_port != nullptr ? dev_port : "3333");                 // 实际使用的端口
}

}  // namespace RoboGo::panel::detail
