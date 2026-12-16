// 键鼠状态管理实现：UI 线程只负责"采样"，上报线程见 keyboard_mouse_publisher.cpp。
//
// 本文件维护比赛模式、指挥台、盲操、鼠标灵敏度与地图标记模式等模块级状态，
// 并在每帧把按键状态与鼠标增量写进原子变量，由上报线程按固定周期取走并发送。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include <messages.pb.h>
// [/pch-split]
// 本模块头文件：对外函数声明与依赖(ImGui/MQTT/Protobuf 消息类型)
#include "keyboard_mouse_state_manager.hpp"
// 跨 TU 共享的原子状态与常量
#include "keyboard_mouse_state_internal.hpp"
// 统一校验/发布出口，禁止绕过协议约束
#include "io/command_sender.hpp"

namespace keyboard_mouse_detail = RoboGo::keyboard_mouse_detail;

// 引入跨翻译单元共享的键鼠状态与常量命名空间。
using namespace keyboard_mouse_detail;

/**
 * @brief 查询当前是否处于比赛模式。
 */
// 无副作用的只读查询
bool is_in_game_mode() {
    // 原子读：UI 线程与上报线程都可能访问
    return g_state.game_mode_enabled.load(std::memory_order_acquire);
}

/**
 * @brief 进入比赛模式，置位开关并记录日志。
 */
// 由界面"进入比赛"按钮触发
void enter_game_mode() {
    // 仅在状态真正变化时打日志，避免重复刷屏
    if (!g_state.game_mode_enabled.exchange(true, std::memory_order_acq_rel)) {
        // spdlog 宏：格式化输出 info 级别日志到默认 logger
        SPDLOG_INFO("进入比赛模式");
    }
    // 控制看门狗从进入比赛的那一刻重新起算：赛前的空闲时间不能算作“控制失效”。
    g_state.last_control_ok_ns.store(NowSteadyNs(), std::memory_order_relaxed);
    // 清除控制看门狗失效标志，确保进入比赛时不会沿用旧告警。
    g_state.control_watchdog_expired.store(false, std::memory_order_relaxed);
}

// 查询控制看门狗是否已触发失效（断链或超时未成功发布）。
bool is_control_watchdog_expired() {
    // 原子读取失效标志：写方在上报线程，读方可能在 UI 线程。
    return g_state.control_watchdog_expired.load(std::memory_order_acquire);
}

/**
 * @brief 查询当前登录身份是否为指挥手。
 */
bool is_commander_role() {
    // 直接返回角色标志
    return g_state.commander_role_enabled;
}

/**
 * @brief 设置当前登录身份是否为指挥手；取消身份时顺手关掉指挥台。
 */
void set_commander_role(bool enabled) {
    // 记录新的角色标志
    g_state.commander_role_enabled = enabled;
    // 不再是指挥手
    if (!enabled) {
        // 指挥台不能留在打开状态
        g_state.commander_console_active = false;
    }
    // 记录切换便于排查
    SPDLOG_INFO("指挥手身份切换 enabled={}", enabled);
}

/**
 * @brief 查询指挥台是否已打开。
 */
bool is_commander_console_active() {
    // 直接返回指挥台标志
    return g_state.commander_console_active;
}

/**
 * @brief 打开指挥台。关键点：指挥台不控车，鼠标必须可见可点，所以强制退出比赛模式（比赛模式会捕获并隐藏鼠标）。【重要】这里**不再校验登录身份**。原因：1) 规则附录二里没有"指挥手"这个编号，
 *        "指挥手"是队内角色，2027 只是约定用它登空中系统 6 号槽位；2) 指挥台本质是一个界面，显示的是广播类数据（比分/全场血量/事件），任何已登录终端都能收到；3) 之前的"只有 8 号能进"把界面
 *        和一个具体编号绑死了——2027 改成 6 号后那种写法会直接失效，而这跟数据权限毫无关系。安全约束仍在：调用点只有开局面板的按钮（非比赛模式），以及"指挥手槽位登录后自动进入"。
 */
void enter_commander_console() {
    // 置位指挥台标志
    g_state.commander_console_active = true;
    // 退出比赛模式：释放键鼠捕获、恢复鼠标箭头
    g_state.game_mode_enabled.store(false, std::memory_order_release);
    // 记录操作
    SPDLOG_INFO("进入指挥台（鼠标可见、不采集键鼠）");
}

/**
 * @brief 关闭指挥台，回到开局面板（仍保持登录）。
 */
void exit_commander_console() {
    // 清除指挥台标志
    g_state.commander_console_active = false;
    // 记录操作
    SPDLOG_INFO("退出指挥台");
}

/**
 * @brief 指挥手登录成功后自动进入指挥台（每次成功登录只自动进一次）。
 * @note 思路：用"连接状态上升沿"触发——只在 未连接→已连接 的那一帧进指挥台。这样退出指挥台后回到赛前面板不会被立刻又拽进去，用户想再进就自己点按钮。
 */
void maybe_auto_enter_commander_console(RoboGo::io::MqttClient &mqtt_client) {
    // 上一帧是否已登录
    static bool was_connected = false;
    // 读取当前 MQTT 连接状态，用于判断是否已登录。
    const bool connected = mqtt_client.get_connection_state() ==
                           // 本帧是否已登录
                           RoboGo::io::MqttClient::ConnectionState::Connected;
    // 上升沿：刚刚登录成功
    const bool just_connected = connected && !was_connected;
    // 记录本帧状态供下一帧比较
    was_connected = connected;
    // 非刚登录 / 非指挥手 / 已在指挥台
    if (!just_connected || !g_state.commander_role_enabled || g_state.commander_console_active) {
        // 什么都不做
        return;
    }
    // 直接铺开指挥台（内部会退出比赛模式、恢复鼠标）
    enter_commander_console();
}  // maybe_auto_enter_commander_console 结束

// 说明：原 leave_commander_console（离开指挥台并退出登录）已删除。
//   指挥台的出口改为"返回"：只关界面、保留连接，回上一层继续点"进入比赛"；
//   退出登录统一由开局面板「登录控制」里的按钮负责（那里本来就有）。

// 地形分层叠加开关：两个地图界面共用同一份状态（只在 UI 线程读写，无需原子）。

bool is_terrain_overlay_enabled() {
    // 直接返回当前状态
    return g_state.terrain_overlay_enabled;
}

// 切换地形分层叠加开关（两个地图界面共用同一状态）并记录日志。
void toggle_terrain_overlay() {
    // 翻转
    g_state.terrain_overlay_enabled = !g_state.terrain_overlay_enabled;
    // 留痕便于排查
    SPDLOG_INFO("地图地形分层叠加已{}", g_state.terrain_overlay_enabled ? "开启" : "关闭");
}

// 查询盲操模式是否开启。
bool is_blind_mode() {
    // 直接返回模块级盲操开关（仅 UI 线程读写）。
    return g_state.blind_mode_enabled;
}

// 切换盲操模式并记录日志（F5 触发）。
void toggle_blind_mode() {
    // 翻转盲操模式开关。
    g_state.blind_mode_enabled = !g_state.blind_mode_enabled;
    // 打一条切换日志，便于现场确认当前是否处于盲操。
    SPDLOG_INFO("盲操模式已{}", g_state.blind_mode_enabled ? "开启" : "关闭");
}

/**
 * @brief 注册平台层的游戏输入捕获回调，进入/退出比赛模式时回调以独占输入。参数 handler：回调函数(参数为是否启用捕获)。
 */
// 按值接收后移动进静态变量
void set_game_input_capture_handler(std::function<void(bool enabled)> handler) {
    // 以 move 保存回调，避免拷贝
    g_state.game_input_capture_handler = std::move(handler);
}  // set_game_input_capture_handler 结束

/**
 * @brief 获取当前鼠标灵敏度系数。
 */
// 只读访问器
float get_mouse_sensitivity() {
    // 返回当前鼠标灵敏度系数
    return g_state.mouse_sensitivity.load(std::memory_order_relaxed);
}

/**
 * @brief 更新鼠标灵敏度系数并记录日志。参数 sensitivity：新的灵敏度值。
 */
// 由配置界面调整灵敏度
void set_mouse_sensitivity(float sensitivity) {
    // "{}" 为 spdlog 占位符，按参数顺序替换
    SPDLOG_INFO("更新鼠标灵敏度 old={} new={}", g_state.mouse_sensitivity.load(std::memory_order_relaxed), sensitivity);
    // 更新灵敏度，下一次位移累加时生效
    g_state.mouse_sensitivity.store(sensitivity, std::memory_order_relaxed);
}

/**
 * @brief 累加一次相对鼠标位移（由平台后端 / UI 线程调用，上报线程按周期取走）。
 * @note Linux 下鼠标被 GLFW_CURSOR_DISABLED 捕获时，ImGui MouseDelta 就是相对位移，
 *       与光标在屏幕上的绝对坐标无关，云台可以连续 360° 旋转。
 */
void accumulate_relative_mouse_delta(const float delta_x, const float delta_y) {
    // 菜单 / 指挥台里的移动一律丢弃，避免切回比赛时把菜单操作一次性算进云台。
    if (!g_state.game_mode_enabled.load(std::memory_order_acquire)) {
        // 非比赛模式直接返回：菜单/指挥台中的移动不累加到云台位移。
        return;
    }
    // 读取当前鼠标灵敏度系数（relaxed 读即可，仅作乘法系数）。
    const float sensitivity = g_state.mouse_sensitivity.load(std::memory_order_relaxed);
    // 定点缩放因子：把浮点位移转换为整数累加，保留小数余量避免小位移被截断。
    const float scale = static_cast<float>(kMouseDeltaFixedScale);
    // 把本帧 X 位移按灵敏度与定点比例累加到待发送累计量。
    g_state.pending_mouse_x.fetch_add(static_cast<int64_t>(delta_x * sensitivity * scale),
                                      // 定点累加 X（保留小数余量）
                                      std::memory_order_relaxed);
    // 把本帧 Y 位移按灵敏度与定点比例累加到待发送累计量。
    g_state.pending_mouse_y.fetch_add(static_cast<int64_t>(delta_y * sensitivity * scale),
                                      // 定点累加 Y
                                      std::memory_order_relaxed);
}

/**
 * @brief 设置外接手柄注入的键盘位（仅记录，发布时与 UI 键盘取并集）。
 * @note 只在 IO 线程写入、UI/上报线程读取，用 relaxed 原子即可：它只是一个位掩码快照，
 *       不承担跨变量的先后顺序语义。
 */
void set_controller_keyboard_bits(const uint32_t bits) {
    // 保存手柄注入的键盘位掩码（发布时与 UI 键盘取并集）。
    g_state.controller_keyboard_bits.store(bits, std::memory_order_relaxed);
    // 喂看门狗
    g_state.controller_last_update_ns.store(NowSteadyNs(), std::memory_order_relaxed);
}

/**
 * @brief 设置外接手柄注入的鼠标键（仅记录，发布时与 UI 鼠标取并集）。
 */
void set_controller_mouse_buttons(const uint32_t bits) {
    // 保存手柄注入的鼠标按键位掩码（发布时与 UI 鼠标取并集）。
    g_state.controller_mouse_buttons.store(bits, std::memory_order_relaxed);
    // 喂看门狗
    g_state.controller_last_update_ns.store(NowSteadyNs(), std::memory_order_relaxed);
}

/**
 * @brief 查询当前是否处于地图点位标记模式。
 */
// 只读访问器
bool is_marker_mode() {
    // 返回地图标记模式标志
    return g_state.marker_mode_enabled;
}

/**
 * @brief 查询地图标记是否包含哨兵。
 */
// 只读访问器
bool is_marker_mode_include_sentry() {
    // 返回标记是否包含哨兵标志
    return g_state.marker_mode_include_sentry;
}  // is_marker_mode_include_sentry 结束

/**
 * @brief 设置地图标记是否包含哨兵并记录日志。参数 include：true 表示群发给哨兵。
 */
// 由设置界面切换
void set_marker_mode_include_sentry(bool include) {
    // 记录本次开关变化，便于排查误发
    SPDLOG_INFO("更新地图标记范围 include_sentry={}", include);
    // 更新标记范围标志
    g_state.marker_mode_include_sentry = include;
}  // set_marker_mode_include_sentry 结束

/**
 * @brief 进入地图点位标记模式并记录日志。
 */
// 由快捷键触发
void enter_marker_mode() {
    // 记录模式切换
    SPDLOG_INFO("进入地图点位标记模式");
    // 置位标记模式，等待用户在小地图点击
    g_state.marker_mode_enabled = true;
}

/**
 * @brief 退出地图点位标记模式并记录日志。
 */
// 用户取消标记时调用
void exit_marker_mode() {
    // 记录模式切换
    SPDLOG_INFO("退出地图点位标记模式");
    // 清除标记模式
    g_state.marker_mode_enabled = false;
}

/**
 * @brief 失效安全：清零所有待发送的键盘/鼠标状态。
 */
void release_all_inputs() {
    // X 位移清零，防止切换模式后残留的累计量继续生效。
    g_state.pending_mouse_x.store(0, std::memory_order_relaxed);
    // Y 位移清零。
    g_state.pending_mouse_y.store(0, std::memory_order_relaxed);
    // 滚轮位移清零。
    g_state.pending_mouse_z.store(0, std::memory_order_relaxed);
    // 键盘位掩码清零，等效于松开所有按键。
    g_state.pending_keyboard_value.store(0, std::memory_order_relaxed);
    // 鼠标按键掩码清零。
    g_state.pending_buttons.store(0, std::memory_order_relaxed);
}

/**
 * @brief 每帧由 UI 线程调用，只做"采样"，不再直接发布。
 * @note 思路：Esc 切换比赛模式 -> 在模式边沿通知平台捕获输入 -> 把按键/鼠标增量写进原子变量 ->由上报线程按固定周期取走并发送。所有 ImGui 访问都留在 UI 线程，
 *        不跨线程读 ImGui 状态。
 */
void update_keyboard_mouse_state(RoboGo::io::MqttClient &mqtt_client) {
    // 发布已移到上报线程，本函数不再直接使用客户端（保留形参以稳定调用点）
    (void) mqtt_client;
    // 获取 ImGui IO，用于读取鼠标/键盘输入
    ImGuiIO &io = ImGui::GetIO();

    // 失效安全：窗口失焦时 GLFW/ImGui 可能收不到 key-up，必须主动清零，
    // 否则重新聚焦后会继续把“按住”状态发给机器人。
    if (io.AppFocusLost) {
        // 焦点丢失时立即释放所有待发送输入，防止按键卡住。
        release_all_inputs();
        // 若平台已注册输入捕获回调，通知其退出捕获状态。
        if (g_state.game_input_capture_handler) {
            // 让平台释放鼠标捕获，便于用户切回窗口
            g_state.game_input_capture_handler(false);
        }
        // 焦点恢复前不再采样，直接结束本帧。
        return;
    }

    // 指挥台是常驻界面：Esc 在指挥台内既不切比赛模式、也不退出（现场误触一下不该掉线），
    // 离开统一走顶栏的"退出登录"按钮。普通界面里 Esc 仍然照旧切换比赛模式。
    // 本帧是否按下 Esc（只取一次，避免后续分支重复触发）
    const bool esc_pressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    // 指挥台激活期间
    if (g_state.commander_console_active) {
        // 强制保持非比赛模式：鼠标可见、键鼠不上报
        g_state.game_mode_enabled.store(false, std::memory_order_release);
    // 普通界面按 Esc 切换比赛模式
    } else if (esc_pressed) {
        // 取反当前状态
        const bool enabled = !g_state.game_mode_enabled.load(std::memory_order_acquire);
        // 写回切换后的状态
        g_state.game_mode_enabled.store(enabled, std::memory_order_release);
        // 记录切换后的状态
        SPDLOG_INFO("比赛模式切换 enabled={}", enabled);
    }

    // 记录上一帧的比赛模式状态，用于检测进入/退出边沿
    static bool was_in_game_mode = false;
    // 本帧的比赛模式状态
    const bool in_game_mode = g_state.game_mode_enabled.load(std::memory_order_acquire);
    // 在比赛模式进入或退出的边沿，通知平台层捕获或释放游戏输入(独占键鼠)
    // 当前处于比赛模式
    if (in_game_mode) {
        // 上一帧不在 → 检测到"进入"边沿
        if (!was_in_game_mode) {
            // 回调已注册才调用，避免空 std::function 调用抛异常
            if (g_state.game_input_capture_handler) {
                // 进入比赛模式：请求平台捕获输入
                g_state.game_input_capture_handler(true);
            }
        }
    // 当前不在、上一帧在 → 检测到"退出"边沿
    } else if (was_in_game_mode) {
        // 同样先判空
        if (g_state.game_input_capture_handler) {
            // 退出比赛模式：释放输入捕获
            g_state.game_input_capture_handler(false);
        }
    }
    // 更新边沿检测用的上一帧状态
    was_in_game_mode = in_game_mode;

    // 非比赛模式：清零累计位移并跳过采样
    if (!in_game_mode) {
        // 键盘/按键/滚轮也一并清零，避免退出比赛模式后残留
        release_all_inputs();
        // 非比赛模式直接返回，不做后续采样
        return;
    }

    // Linux：GLFW_CURSOR_DISABLED 下 ImGui 的 MouseDelta 就是虚拟光标的相对位移，在这里按帧累加。
    const float sensitivity = g_state.mouse_sensitivity.load(std::memory_order_relaxed);
    // 读取当前灵敏度并准备定点缩放因子。
    const float scale = static_cast<float>(kMouseDeltaFixedScale);
    // 把 ImGui 相对位移 X 累加到待发送量。
    g_state.pending_mouse_x.fetch_add(static_cast<int64_t>(io.MouseDelta.x * sensitivity * scale),
                                      // 累加 X 相对位移
                                      std::memory_order_relaxed);
    // 把 ImGui 相对位移 Y 累加到待发送量。
    g_state.pending_mouse_y.fetch_add(static_cast<int64_t>(io.MouseDelta.y * sensitivity * scale),
                                      // 累加 Y 相对位移
                                      std::memory_order_relaxed);
    // 滚轮没有高频采样源，仍按帧取用即可（离散事件，不受帧率影响）。
    // 滚轮增量不乘灵敏度
    g_state.pending_mouse_z.fetch_add(static_cast<int32_t>(io.MouseWheel), std::memory_order_relaxed);

    // 将各按键状态按位打包进 32 位键盘值(低 16 位对应 W/S/A/D/Shift/Ctrl/Q~B 等键)。
    // 关键：必须用 IsKeyDown 取"当前是否按住"，不能用 IsKeyPressed —— 后者只在按下那一帧为真，
    //       按住 W 时绝大部分帧会发 0，机器人只会抽动一下、无法连续前进。
    // 32 位位集，下标即裁判协议中的按键位号
    std::bitset<32> keyboard_value;
    // 记录 W 键(前进)
    keyboard_value[0] = ImGui::IsKeyDown(ImGuiKey_W);
    // 记录 S 键(后退)
    keyboard_value[1] = ImGui::IsKeyDown(ImGuiKey_S);
    // 记录 A 键(左移)
    keyboard_value[2] = ImGui::IsKeyDown(ImGuiKey_A);
    // 记录 D 键(右移)
    keyboard_value[3] = ImGui::IsKeyDown(ImGuiKey_D);
    // 记录 Shift 键(左右均可)
    keyboard_value[4] = ImGui::IsKeyDown(ImGuiKey_LeftShift) || ImGui::IsKeyDown(ImGuiKey_RightShift);
    // 记录 Ctrl 键(左右均可)
    keyboard_value[5] = ImGui::IsKeyDown(ImGuiKey_LeftCtrl) || ImGui::IsKeyDown(ImGuiKey_RightCtrl);
    // 记录 Q 键
    keyboard_value[6] = ImGui::IsKeyDown(ImGuiKey_Q);
    // 记录 E 键
    keyboard_value[7] = ImGui::IsKeyDown(ImGuiKey_E);
    // 记录 R 键
    keyboard_value[8] = ImGui::IsKeyDown(ImGuiKey_R);
    // 记录 F 键
    keyboard_value[9] = ImGui::IsKeyDown(ImGuiKey_F);
    // 记录 G 键
    keyboard_value[10] = ImGui::IsKeyDown(ImGuiKey_G);
    // 记录 Z 键
    keyboard_value[11] = ImGui::IsKeyDown(ImGuiKey_Z);
    // 记录 X 键
    keyboard_value[12] = ImGui::IsKeyDown(ImGuiKey_X);
    // 记录 C 键
    keyboard_value[13] = ImGui::IsKeyDown(ImGuiKey_C);
    // 记录 V 键
    keyboard_value[14] = ImGui::IsKeyDown(ImGuiKey_V);
    // 记录 B 键
    keyboard_value[15] = ImGui::IsKeyDown(ImGuiKey_B);

    // 与手柄注入的按键取并集：两边都能控制，谁按下都算按下（不互相覆盖）。
    // 看门狗：超过 500ms 没有新帧就认为手柄离线，注入的按键按"全松开"处理，
    // 避免拔线/固件死机时机器人一直收到某个键按住。
    const int64_t controller_age_ns = NowSteadyNs() - g_state.controller_last_update_ns.load(std::memory_order_relaxed);
    // 计算手柄最近一次注入距今的时长，并据此判断手柄是否在线。
    const bool controller_online = controller_age_ns >= 0 && controller_age_ns < kControllerInputTimeoutNs;
    // UI 键盘位图
    const uint32_t ui_keyboard_bits = static_cast<uint32_t>(keyboard_value.to_ulong());
    // 手柄在线时取注入的键盘位，否则按 0（离线视为无按键）处理。
    const uint32_t controller_keyboard_bits = controller_online
                                                      // 条件续行：读取手柄注入键盘位掩码。
                                                      ? g_state.controller_keyboard_bits.load(std::memory_order_relaxed)
                                                      // 手柄离线时视为没有按键
                                                      : 0u;
    // 写入合并后的键盘位掩码
    g_state.pending_keyboard_value.store(ui_keyboard_bits | controller_keyboard_bits, std::memory_order_relaxed);

    // 鼠标按键掩码
    uint32_t buttons = 0;
    // 左键按下
    if (io.MouseDown[0]) {
        // 置位左键
        buttons |= kButtonLeft;
    }
    // 右键按下
    if (io.MouseDown[1]) {
        // 置位右键
        buttons |= kButtonRight;
    }
    // 中键按下
    if (io.MouseDown[2]) {
        // 置位中键
        buttons |= kButtonMid;
    }
    // 手柄在线时取注入的鼠标按键位，否则按 0 处理。
    const uint32_t controller_buttons = controller_online
                                                // 条件续行：读取手柄注入鼠标按键位掩码。
                                                ? g_state.controller_mouse_buttons.load(std::memory_order_relaxed)
                                                // 手柄离线时视为没有按键
                                                : 0u;
    // 写入合并后的鼠标按键掩码
    g_state.pending_buttons.store(buttons | controller_buttons, std::memory_order_relaxed);
}
