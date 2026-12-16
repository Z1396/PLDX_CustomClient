// 头文件防重包含：#pragma 语义由编译器保证，只被预处理一次
#pragma once

// 预编译头：集中引入标准库与第三方头，加速整体编译
#include <pch.hpp>
// 键鼠状态管理头文件：声明全局键鼠采集、比赛/标记模式控制及 MQTT 上报相关接口。
#include "io/mqtt_client.hpp"
/**
 * @brief 查询当前是否处于比赛模式。
 */
bool is_in_game_mode();

/**
 * @brief 进入比赛模式(置位开关)。
 */
void enter_game_mode();

/**
 * @brief 注册平台层的游戏输入捕获回调，在进入/退出比赛模式时通知其独占输入。参数 handler：回调函数，参数为是否启用输入捕获。
 */
void set_game_input_capture_handler(std::function<void(bool enabled)> handler);

/**
 * @brief 每帧由 UI 线程调用，采集键鼠状态并写入跨线程共享的原子变量。
 * @note 说明：真正的上报由 start_keyboard_mouse_publisher 启动的独立线程按固定周期完成，本函数只做采样（ImGui 的状态只能在 UI 线程读），因此不会再受渲染帧率影响。
 *        参数 mqtt_client：保留形参以稳定调用点（发布已移到上报线程）。
 */
void update_keyboard_mouse_state(RoboGo::io::MqttClient &mqtt_client);

// 失效安全：立即清零所有待发送的键盘/鼠标状态，避免失焦、断链或控制权切换后
// 机器人继续收到“按住不放”的旧状态。可由 UI 线程或上报线程调用。
void release_all_inputs();

// 控制看门狗：比赛模式下若 300ms 内没有一次成功的 KeyboardMouseControl 发布
// （断链、发布校验失败、上报线程异常等），置位并已自动释放按键；恢复成功后自动清除。
// UI 据此显示红色告警条，避免操作手在“按键没反应”时继续盲操。
bool is_control_watchdog_expired();

// 盲操模式：飞镖致盲/官方界面遮挡时，用最小 HUD 覆盖层保留图传与自身关键数据。
// F5 切换；只影响呈现，不改变控制链路。
bool is_blind_mode();
// 翻转盲操模式开关并记录日志。
void toggle_blind_mode();

/**
 * @brief 启动/停止固定周期的键鼠上报线程（进程内只启动一次，stop 可重复调用）。参数 mqtt_client：发布用的客户端，其生命周期必须长于上报线程（application 里先
 *        stop_keyboard_mouse_publisher，再停 MQTT）。
 */
void start_keyboard_mouse_publisher(RoboGo::io::MqttClient &mqtt_client);
// 停止并回收键鼠上报线程（幂等）。
void stop_keyboard_mouse_publisher();

/**
 * @brief 获取当前鼠标灵敏度系数。
 */
float get_mouse_sensitivity();

/**
 * @brief 设置鼠标灵敏度系数。参数 sensitivity：新的灵敏度值。
 */
void set_mouse_sensitivity(float sensitivity);

/**
 * @brief 累加一次「相对鼠标位移」（与光标在屏幕上的绝对位置无关）。来源：Linux 后端下由 UI 线程读 ImGui 的 MouseDelta 累加。
 * @note 说明：内部会乘当前灵敏度，且只在比赛模式下累加；累加值由上报线程按 71Hz 取走并清空。之所以要相对位移：鼠标被 GLFW_CURSOR_DISABLED 捕获时，用绝对坐标算 delta
 *        会归零，云台就转不过去了。参数 delta_x/delta_y：鼠标硬件本次报告的相对位移（像素，可为负）。
 */
void accumulate_relative_mouse_delta(float delta_x, float delta_y);

/**
 * @brief 设置外接 RS232 手柄注入的键盘位（与 UI 键盘取并集，不覆盖鼠标键盘的真实输入）。
 * @note 说明：2027 规则下官方取消了「自定义控制器」，手柄只能作为自定义终端的输入外设；
 *       它的按键经 io/controller_input.hpp 映射成协议键位后，由串口线程调用本接口写入。
 *       参数 bits：16 位键盘位图（bit0=W、bit1=S、…、bit15=B），与 KeyboardMouseControl 一致。
 */
void set_controller_keyboard_bits(uint32_t bits);

/**
 * @brief 设置外接 RS232 手柄注入的鼠标键（与 UI 鼠标取并集）。
 * @note 参数 bits：bit0 左键、bit1 右键、bit2 中键（与内部 kButtonLeft/Right/Mid 对应）。
 */
void set_controller_mouse_buttons(uint32_t bits);

/**
 * @brief 查询当前是否处于地图点位标记模式。
 */
bool is_marker_mode();

/**
 * @brief 查询地图标记是否包含哨兵。
 */
bool is_marker_mode_include_sentry();

/**
 * @brief 设置地图标记是否包含哨兵。参数 include：true 表示群发给哨兵。
 */
void set_marker_mode_include_sentry(bool include);

/**
 * @brief 进入地图点位标记模式。
 */
void enter_marker_mode();

/**
 * @brief 退出地图点位标记模式。
 */
void exit_marker_mode();

/**
 * @brief 在标记模式下向裁判系统发送一次地图点击标记指令(MapClickCmd)。参数 mqtt_client：MQTT 客户端；map_x/map_y：地图上的归一化坐标。
 */
void send_map_marker(RoboGo::io::MqttClient &mqtt_client, float map_x, float map_y);

/**
 * @brief 无视"标记模式"开关，直接下发一次地图标记（指挥台点地图时用）。
 * @note 说明：指挥台的鼠标是可见的，点地图就是要打点，不需要先切成标记模式。
 */
void send_map_marker_now(RoboGo::io::MqttClient &mqtt_client, float map_x, float map_y, bool include_sentry);

/**
 * @brief 查询/设置当前登录身份是否为"指挥手"。
 * @note 说明：指挥手不是一个独立的机器人编号，2027 起登录槽位固定为空中系统 6 号（这样一条链路就能
 *       打通机库 CustomControl + 飞镖 + 哨兵），但 6 号本身是合法兵种，光看 robot_id 无法区分
 *       "空中系统操作手"和"指挥手"，因此必须单独记一个角色标志。
 */
bool is_commander_role();
// 设置指挥手身份；取消身份时会同步关闭指挥台。
void set_commander_role(bool enabled);

/**
 * @brief 查询指挥台（全屏综合指挥界面）是否已打开。
 */
bool is_commander_console_active();

/**
 * @brief 打开/关闭指挥台。打开时自动退出比赛模式，保证鼠标箭头可见、键鼠不被捕获。
 */
void enter_commander_console();
// 关闭指挥台并回到开局面板（保留登录连接）。
void exit_commander_console();

/**
 * @brief 指挥手登录成功后自动进入指挥台（每次成功登录只自动进一次）。
 * @note 说明：指挥手的赛前页面里没有任何可用指令（弹药/回血/复活/哨兵/飞镖全在指挥台内），停在那一页只会多一次点击，所以一旦连上就直铺开指挥台；退出指挥台后不会被立刻拽回去。
 */
void maybe_auto_enter_commander_console(RoboGo::io::MqttClient &mqtt_client);

/**
 * @brief 小地图/指挥台地图的「地形分层叠加」开关（M 键切换，默认开启）。
 * @note 说明：叠加层来自 2027 官方场地高度掩膜——橙=高于 0.22 m，蓝=0.15~0.22 m，地面透明。放在这里是因为 HUD 小地图和指挥台战术地图都要读同一个状态。
 */
bool is_terrain_overlay_enabled();
// 切换地形分层叠加开关（M 键）。
void toggle_terrain_overlay();

// 说明：原来的 leave_commander_console（退出指挥台并断开登录）已删除。
//       指挥台的出口改成"返回"：只关界面、保留连接，回上一层继续点"进入比赛"；
//       退出登录统一由开局面板「登录控制」里的按钮负责，避免两处语义不同的"退出"混在一起。
