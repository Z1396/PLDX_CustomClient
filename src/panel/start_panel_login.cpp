// start_panel_login.cpp：开局登录/队伍选择/MQTT 地址/登录状态。
//
// 从 start_panel.cpp 拆出；共享状态与样式统一放在 start_panel_internal.hpp，
// 与登录无关的面板状态/选择控件放在 start_panel_login_state.cpp。
//
// 登录状态机：Idle/Connecting/Failed 显示完整表单，Connected 切换为退出面板；
// 点击登录只负责规范化地址、保存配置并设置 endpoint/client_id，真正连接由 MQTT 客户端执行。
// 布局：队伍与身份按钮等宽分配，高度使用 1280×800 基准值乘 DPI；
// 登录容器优先采用上一帧实测高度，避免固定行数估算误差裁掉最后一排按钮。
#include "start_panel_internal.hpp"

#include "imgui.h"
// ImGui::GetScale
#include "imgui_internal.h"
#include "app/config.hpp"
#include "app/number_parser.hpp"
#include "app/robot_registry.hpp"
#include "io/command_actions.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

namespace RoboGo::panel::detail {

// 队伍 × 登录槽位到协议 robot_id 的集中映射。
using RoboGo::app::robot_registry::kLoginRobotIds;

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
    // 取全局地址输入状态
    MqttServerAddressState &mqtt_server_state = GetMqttServerAddressState(mqtt_client);
    // 解析出的主机
    std::string mqtt_host;
    // 解析出的端口
    std::string mqtt_port;
    // 解析错误信息
    std::string parse_error;
    // 校验并拆分地址
    if (!ParseMqttServerEndpoint(mqtt_server_state.input, mqtt_host, mqtt_port, parse_error)) {
        // 把错误回填到输入框状态
        mqtt_server_state.error_message = parse_error;
        // 记录警告日志
        SPDLOG_WARN("登录按钮点击失败，MQTT服务端地址非法 input={} reason={}",
                    // 日志参数：用户输入的原始地址串
                    mqtt_server_state.input,
                    // 日志参数：解析失败的具体原因
                    parse_error);
        // 解析失败，阻止登录
        return false;
    }   // 结束解析失败分支（阻止登录）
    // 解析成功，清空错误提示
    mqtt_server_state.error_message.clear();

    // 取全局队伍/机器人选择
    TeamRobotSelectionState &selection_state = GetTeamRobotSelectionState();
    // 计算实际 robot_id
    int current_robot_id = kLoginRobotIds[selection_state.selected_team][selection_state.selected_robot];
    // 记录登录信息
    SPDLOG_INFO("登录按钮点击 selected_team={} selected_robot={} client_id={} mqtt_server={}:{}",
                // 日志参数：选中的队伍下标（0 红 / 1 蓝）
                selection_state.selected_team,
                // 日志参数：选中的机器人序号
                selection_state.selected_robot,
                // 日志参数：实际 robot_id，同时用作 MQTT client_id
                current_robot_id,
                // 日志参数：解析出的主机
                mqtt_host,
                // 日志参数：解析出的端口
                mqtt_port);
    // 登录成功即把"归一化后的 host:port"写进用户配置：下次启动自动预填，避免现场反复手输（输错一位就要排查半天）。
    // 必须在 move 之前保存：下面 set_server_endpoint 会把 mqtt_host/mqtt_port 移走。
    // 只存 host:port，前缀由启动时统一补
    RoboGo::app::SaveConfiguredMqttServer(mqtt_host + ":" + mqtt_port);
    // 设置 MQTT 服务端端点
    mqtt_client.set_server_endpoint(std::move(mqtt_host), std::move(mqtt_port));
    // 以 robot_id 作为 client_id 连接
    mqtt_client.set_client_id(std::to_string(current_robot_id));
    // 记住身份：服务器消息到达前也能判断自己是哪个兵种
    logged_in_robot_id = static_cast<uint32_t>(current_robot_id);
    // 记录"这次登录用的是不是指挥手槽位"：2027 指挥手登空中系统 6 号，而 6 号本身是合法兵种，
    // 光看 robot_id 分不出"指挥手"和"空中系统操作手"，后续只能靠这个角色标志区分身份。
    set_commander_role(selection_state.selected_robot == kCommanderLoginSlot);
    // 登录参数已写入，返回成功
    return true;
}

/**
 * @brief 根据连接状态计算登录/队伍选择子面板所需高度（已登录时仅显示退出按钮，更矮）。
 * @note 思路：按各文本行/按钮高度与间距累加；已连接分支走精简布局。
 */
float GetLoginPanelHeight(RoboGo::io::MqttClient::ConnectionState connection_state) {
    // 取全局 ImGui 样式（含间距/内边距）
    const ImGuiStyle &style = ImGui::GetStyle();
    // DPI 缩放比例
    const float scale = ImGui::GetScale();
    // 单行文本高度
    const float text_line_height = ImGui::GetTextLineHeight();
    // 控件（按钮/输入框）高度
    const float frame_height = ImGui::GetFrameHeight();
    // 队伍按钮高度（不小于框高）
    const float team_button_height = std::max(frame_height, kLoginTeamButtonHeight * scale);
    // 机器人按钮高度
    const float robot_button_height = std::max(frame_height, kLoginRobotButtonHeight * scale);

    // 已连接：仅显示退出按钮，更矮
    if (connection_state == RoboGo::io::MqttClient::ConnectionState::Connected) {
        // 退出按钮高度
        const float logout_button_height = std::max(frame_height, text_line_height + kRecoverButtonStyle.padding.y * 2.0f);
        // 状态文本行
        const float content_height = text_line_height +
                                     // 分隔线
                                     style.SeparatorSize +
                                     // 两段间距
                                     style.ItemSpacing.y * 2.0f +
                                     // 退出按钮
                                     logout_button_height;
        // 加上窗口上下内边距
        return content_height + style.WindowPadding.y * 2.0f;
    }   // 结束已连接分支（精简布局）

    // 未连接：累计各文本行/按钮/间距得到内容高度。
    const float content_height = text_line_height +
                                 // 状态文本行下的间距
                                 kLoginStatusGap * scale +
                                 // 队伍标题行
                                 text_line_height +
                                 // 队伍按钮高度
                                 team_button_height +
                                 // 区块间距
                                 kLoginSectionGap * scale +
                                 // 机器人标题行
                                 text_line_height +
                                 // 机器人按钮高度
                                 robot_button_height +
                                 // 区块间距
                                 kLoginSectionGap * scale +
                                 // MQTT 标题行
                                 text_line_height +
                                 // MQTT 输入框高度
                                 frame_height +
                                 // 错误提示占位行
                                 text_line_height +
                                 // 预留一行余量，避免文本换行时被裁切
                                 text_line_height;

    // 加上内边距与底部留白
    return content_height + style.WindowPadding.y * 2.0f + kLoginPanelBottomPadding * scale;
}

/**
 * @brief 渲染"连接状态"一行（带颜色）。
 */
void ShowLoginStatus(RoboGo::io::MqttClient::ConnectionState connection_state) {
    // 文本对齐到控件内边距
    ImGui::AlignTextToFramePadding();
    // 渲染"连接状态"标签（灰色）
    ImGui::TextDisabled("连接状态");
    // 与标签同行，间隔 8px
    ImGui::SameLine(0.0f, 8.0f);
    // 按状态取颜色样式
    ScopedStyle status_style = MakeTextColorStyle(GetLoginConnectionStateColor(connection_state));
    // 显示状态中文文案
    ImGui::TextUnformatted(GetLoginConnectionStateText(connection_state));
}

/**
 * @brief 渲染队伍选择（红队/蓝队两个并排按钮），点击更新选中队伍。
 */
void ShowLoginTeamSelection(TeamRobotSelectionState &selection_state) {
    // 相邻控件水平间距
    const float button_gap = ImGui::GetStyle().ItemSpacing.x;
    // 两按钮均分可用宽度
    const float button_width = (ImGui::GetContentRegionAvail().x - button_gap) * 0.5f;
    // 按钮高度（随缩放）
    const float button_height = kLoginTeamButtonHeight * ImGui::GetScale();

    // 灰色标题"队伍"
    ImGui::TextDisabled("队伍");
    // 红队按钮（## 后用于区分 ID）
    if (ShowCompactSelectionButton("红队##team0",
                                   // 选中态：当前队伍就是红队
                                   selection_state.selected_team == 0,
                                   // 红队选中高亮样式
                                   kSelectedRedTeamButtonStyle,
                                   // 按钮尺寸：均分宽度 × 固定高度
                                   ImVec2(button_width, button_height))) {
        // 选中红队
        selection_state.selected_team = 0;
        // 记录队伍选择结果
        SPDLOG_INFO("登录面板选择队伍=红队");
    }
    // 蓝队与红队同行排列
    ImGui::SameLine();
    // 蓝队按钮（## 后为 ImGui 内部唯一 ID）
    if (ShowCompactSelectionButton("蓝队##team1",
                                   // 选中态：当前队伍是蓝队
                                   selection_state.selected_team == 1,
                                   // 蓝队选中高亮样式
                                   kSelectedBlueTeamButtonStyle,
                                   // 按钮尺寸
                                   ImVec2(button_width, button_height))) {
        // 选中蓝队
        selection_state.selected_team = 1;
        // 记录队伍选择结果
        SPDLOG_INFO("登录面板选择队伍=蓝队");
    }
}

/**
 * @brief 渲染可选身份按钮（一行等宽排列），点击更新选中身份。
 */
void ShowLoginRobotSelection(TeamRobotSelectionState &selection_state) {
    // 可选身份数量（重装 / 3 / 4 / 指挥手）
    const int robot_count = static_cast<int>(kLoginRobotNames.size());
    // 相邻控件水平间距
    const float button_gap = ImGui::GetStyle().ItemSpacing.x;
    // 总可用宽度先扣除 robot_count-1 个间距，再均分给所有身份按钮。
    const float button_width = (ImGui::GetContentRegionAvail().x - button_gap * static_cast<float>(robot_count - 1)) /
                               // 按数量等分宽度（间隙数为数量减一）
                               static_cast<float>(robot_count);
    // 按钮高度（随缩放）
    const float button_height = kLoginRobotButtonHeight * ImGui::GetScale();

    // 灰色标题"机器人"
    ImGui::TextDisabled("机器人");
    // 遍历全部可选身份
    for (int i = 0; i < robot_count; i++) {
        // 首个按钮独占行首，其余需要 SameLine
        if (i > 0) {
            // 除首个外均同行排列
            ImGui::SameLine();
        }
        // 按钮标签（兵种名）
        if (ShowCompactSelectionButton(kLoginRobotNames[i],
                                       // 选中态：当前序号就是 i
                                       selection_state.selected_robot == i,
                                       // 按队伍取高亮样式
                                       GetSelectedRobotButtonStyle(selection_state),
                                       // 按钮尺寸（等宽等高等分）
                                       ImVec2(button_width, button_height))) {
            // 选中第 i 个机器人
            selection_state.selected_robot = i;
            // 记录选择
            SPDLOG_INFO("登录面板选择机器人 label={} robot_id={}",
                        // 日志参数：被点击的兵种名
                        kLoginRobotNames[i],
                        // 日志参数：选择后对应的实际 robot_id
                        kLoginRobotIds[selection_state.selected_team][selection_state.selected_robot]);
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
    // 取全局地址输入状态
    MqttServerAddressState &mqtt_server_state = GetMqttServerAddressState(mqtt_client);
    // 灰色标题
    ImGui::TextDisabled("MQTT 服务端");
    // 顶部留白
    ImGui::Dummy(ImVec2(0.0f, kLoginMqttInputTopMargin * ImGui::GetScale()));
    // 局部作用域：输入框样式只在此块内生效
    {
        // 套用输入框样式
        ScopedStyle input_style = MakeInputStyle();
        // mock_rm_server.py 默认地址
        constexpr const char *kLocalEndpoint = "127.0.0.1:3333";
        // 2027 正式赛场地址
        constexpr const char *kCompetitionEndpoint = "192.168.12.1:3333";
        // 当前原文是否正好是本地快捷地址。
        const bool at_local = mqtt_server_state.input == kLocalEndpoint;
        // 当前原文是否正好是赛场快捷地址；其他输入均归为手动。
        const bool at_competition = mqtt_server_state.input == kCompetitionEndpoint;
        // 一个切换键：按当前地址显示「本地 / 比赛 / 手动」，点击在本地与比赛之间轮换。
        const char *mode_label = at_local ? "本地" : (at_competition ? "比赛" : "手动");
        // 按钮宽度取三种文案的最大宽度，避免切换“本地/比赛/手动”时输入框跳动。
        const float toggle_button_width =
                std::max({ImGui::CalcTextSize("本地").x, ImGui::CalcTextSize("比赛").x,  // 取三种模式文案宽度的最大值。
                          ImGui::CalcTextSize("手动").x})  // max 的参数列表结束。
                // 加上按钮左右内边距。
                + ImGui::GetStyle().FramePadding.x * 2.0f;
        // 输入框让出按钮宽度
        const float input_width = ImGui::GetContentRegionAvail().x - toggle_button_width - ImGui::GetStyle().ItemSpacing.x;
        // 输入框宽度（极窄窗口下退回整行）
        ImGui::SetNextItemWidth(input_width > 80.0f ? input_width : ImGui::GetContentRegionAvail().x);
        // 绑定到输入串
        if (ImGui::InputText("##mqtt_server_address", &mqtt_server_state.input)) {
            // 用户编辑即清除旧错误提示
            mqtt_server_state.error_message.clear();
        }
        // 切换键与输入框同行
        ImGui::SameLine();
        // 点击轮换：本地 ⇄ 比赛
        if (ImGui::Button(mode_label)) {
            // 本地时切比赛；比赛或手动时统一切回本地，手动原文不单独保存。
            mqtt_server_state.input = at_local ? kCompetitionEndpoint : kLocalEndpoint;
            // 清掉旧的解析错误
            mqtt_server_state.error_message.clear();
            // 记录操作，便于复盘
            SPDLOG_INFO("MQTT 地址切换为 {}:{}",
                        // at_local 是切换前状态，因此日志记录的是将要前往的模式。
                        at_local ? "比赛" : "本地", mqtt_server_state.input);
        }
        // 悬停说明
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            // 说明两个快捷地址及“手动”标签的含义，不改变输入内容。
            ImGui::SetTooltip("点击切换：本地 127.0.0.1:3333 ⇄ 比赛 192.168.12.1:3333\n手动输入的地址会显示为「手动」");
        }
    }   // 结束作用域（ScopedStyle 析构自动弹样式）
    // 存在解析错误
    if (!mqtt_server_state.error_message.empty()) {
        // 红色文本样式
        ScopedStyle error_style = MakeTextColorStyle(ImVec4(1.0f, 0.45f, 0.45f, 1.0f));
        // 自动换行显示错误
        ImGui::TextWrapped("%s", mqtt_server_state.error_message.c_str());
    // 地址合法但连不上
    } else if (mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Failed) {
        // 橙色提示
        ScopedStyle hint_style = MakeTextColorStyle(ImVec4(1.0f, 0.72f, 0.3f, 1.0f));
        // 直接写清两种地址
        ImGui::TextUnformatted("连不上：本地用 127.0.0.1:3333，比赛用 192.168.12.1:3333");
    // 无解析错误
    } else {
        // 无错误时用空格占位保持布局
        ImGui::TextDisabled(" ");
    }
}

/**
 * @brief 渲染已登录时的"退出登录"面板（置空 client_id 触发断开）。
 */
void ShowLogoutPanel(RoboGo::io::MqttClient &mqtt_client) {
    // 红色标题子面板
    ScopedTitledPanel logout_panel("LogoutPanel", ImGui::GetContentRegionAvail().x, "登录控制", ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
    // Danger 层级：低饱和红
    ScopedStyle logout_button_style = MakeButtonStyle(kLogoutButtonStyle);
    // 点击退出登录
    if (ImGui::Button("退出登录")) {
        // 记录当前 client_id
        SPDLOG_INFO("退出登录按钮点击 client_id={}", mqtt_client.get_client_id());
        // 置空 client_id 触发断开
        mqtt_client.set_client_id("");
    }
}

/**
 * @brief 登录/队伍选择区域的容器：已连接时显示退出登录面板，否则显示完整登录表单。高度策略：不再只用 GetLoginPanelHeight 的手算值，而是"上一帧实测内容高度"自校准。
 *        手算值漏算了 ImGui 每行之间的 ItemSpacing.y，子窗口会比内容矮几个像素；子窗口又是固定高度 + NoScrollbar，最后一行（机器人 4 个按钮）的下沿正好被裁剪矩形切平——表现就是按钮底部没有圆角、
 *        像被一块空白面板盖住。改成实测后，任何 DPI、任何提示文案换行都能刚好包住内容。
 */
void ShowTeamRobotSelection(RoboGo::io::MqttClient &mqtt_client) {
    // 取全局选择状态
    TeamRobotSelectionState &selection_state = GetTeamRobotSelectionState();
    // 取当前连接状态
    const auto connection_state = mqtt_client.get_connection_state();

    // 上一帧实测的内容高度（不含子窗口上下内边距）；0 表示还没测过。
    static float measured_content_height = 0.0f;
    // 上一次测量时的连接状态：状态一变布局就变，必须重测
    static int measured_connection_state = -1;
    // 连接状态发生变化
    if (static_cast<int>(connection_state) != measured_connection_state) {
        // 丢弃旧测量值，回到手算（首帧最多裁 4px，肉眼不可见）
        measured_content_height = 0.0f;
        // 记录新状态
        measured_connection_state = static_cast<int>(connection_state);
    }

    // 取全局样式（要用 WindowPadding）
    const ImGuiStyle &style = ImGui::GetStyle();
    // 有实测值就用实测值
    const float selection_panel_height = measured_content_height > 0.0f
            // 内容 + 上下内边距
            ? measured_content_height + style.WindowPadding.y * 2.0f + kLoginPanelBottomPadding * ImGui::GetScale()
            // 首帧/状态刚变：用手算值兜底
            : GetLoginPanelHeight(connection_state);
    // 开一个不可滚动的子窗口
    ScopedChildWindow selection_panel("TeamRobotSelection",
                                      // 宽度 0 表示撑满可用宽度，高度见上面的策略
                                      ImVec2(0, selection_panel_height),
                                      // 无边框，融入父面板背景
                                      false,
                                      // 禁止滚动条，避免出现多余滚动条占位
                                      ImGuiWindowFlags_NoScrollbar);

    // 已登录
    if (connection_state == RoboGo::io::MqttClient::ConnectionState::Connected) {
        // 仅显示退出面板
        ShowLogoutPanel(mqtt_client);
        // 提前结束，不再显示表单
        return;
    }   // 结束已登录分支

    // 收紧子面板内间距
    ScopedStyle compact_spacing_style;
    // 把控件行/列间距收紧为 (8,4)，让表单更紧凑
    compact_spacing_style.PushVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 4.0f));

    // 记录内容起点（窗口局部坐标），用于结束处算实测高度
    const float content_top = ImGui::GetCursorPosY();

    // 连接状态行
    ShowLoginStatus(connection_state);
    // 区块间距
    ImGui::Dummy(ImVec2(0.0f, kLoginSectionGap * ImGui::GetScale()));
    // 地址输入框
    ShowMqttServerEndpointInput(mqtt_client);
    // 状态与队伍间间距
    ImGui::Dummy(ImVec2(0.0f, kLoginStatusGap * ImGui::GetScale()));
    // 队伍选择
    ShowLoginTeamSelection(selection_state);
    // 区块间距
    ImGui::Dummy(ImVec2(0.0f, kLoginSectionGap * ImGui::GetScale()));
    // 机器人选择
    ShowLoginRobotSelection(selection_state);

    // 画完最后一项后，光标位置减去起点就是这段内容的真实高度（ImGui 即使裁剪绘制也会正常推进光标）。
    // 供下一帧确定子窗口高度
    measured_content_height = ImGui::GetCursorPosY() - content_top;
}

/**
 * @brief 本地联调用的自动登录钩子——设置了环境变量 ROBOGO_DEV_ROBOT_ID 时，直接以该编号作为 client_id 连接。
 * @note 思路：只在首次调用时执行一次；未设置环境变量则完全不影响原有登录流程（比赛现场不会设置它）。配套 tools/mock_rm_server.py 使用，可跳过每次点选队伍/机器人，
 *        方便验证 HUD 排版。
 */
void ApplyDevAutoLogin(RoboGo::io::MqttClient &mqtt_client) {
    // 保证只执行一次
    static bool already_applied = false;
    // 已执行过
    if (already_applied) {
        // 直接返回
        return;
    }
    // 标记已执行
    already_applied = true;
    // 读取调试用 robot_id
    const char *dev_robot_id = std::getenv("ROBOGO_DEV_ROBOT_ID");
    // 未设置或为空
    if (dev_robot_id == nullptr || *dev_robot_id == '\0') {
        // 走正常登录流程
        return;
    }
    // 可选：覆盖 broker 地址
    const char *dev_host = std::getenv("ROBOGO_DEV_MQTT_HOST");
    // 可选：覆盖 broker 端口
    const char *dev_port = std::getenv("ROBOGO_DEV_MQTT_PORT");
    // 默认本地假数据源
    mqtt_client.set_server_endpoint(dev_host != nullptr && *dev_host != '\0' ? dev_host : "127.0.0.1",
                                    // 默认 3333
                                    dev_port != nullptr && *dev_port != '\0' ? dev_port : "3333");
    // 以指定编号连接，触发 MQTT 握手
    mqtt_client.set_client_id(dev_robot_id);
    // 联调身份：非法 ID 记 0
    logged_in_robot_id = RoboGo::app::ParseInteger<uint32_t>(dev_robot_id).value_or(0u);
    // 可选：把本次会话标记为"指挥手"，方便联调指挥台（ROBOGO_DEV_COMMANDER=1）。
    // 读取指挥手调试开关
    const char *dev_commander = std::getenv("ROBOGO_DEV_COMMANDER");
    // 严格等于 "1"
    if (dev_commander != nullptr && dev_commander[0] == '1' && dev_commander[1] == '\0') {
        // 以指挥手身份进入
        set_commander_role(true);
    }
    // 记录一条日志便于确认
    SPDLOG_INFO("调试自动登录已启用 client_id={} server={}:{}",
                // 机器人编号
                dev_robot_id,
                // 实际使用的主机
                dev_host != nullptr ? dev_host : "127.0.0.1",
                // 实际使用的端口
                dev_port != nullptr ? dev_port : "3333");
}

}  // namespace RoboGo::panel::detail
