// keyboard_mouse_state_internal.hpp：键鼠状态管理模块的跨翻译单元共享状态。
//
// 键鼠模块拆成"UI 线程采样"（keyboard_mouse_state_manager.cpp）与
// "固定周期上报"（keyboard_mouse_publisher.cpp）两个 TU 后，
// 原子状态、按键位定义与时钟辅助函数统一放在这里，避免重复定义。
#pragma once

#include <pch.hpp>

#include "io/mqtt_client.hpp"

namespace RoboGo::keyboard_mouse_detail {

// 上报周期：14ms ≈ 71.4Hz，留出余量确保任何情况下都不越过协议 75Hz 上限。
// 用途：上报线程 KeyboardMousePublishLoop 的固定节拍（sleep_until 累加，不随渲染帧率漂移）。
// 注意：调小会越过协议上限，调大会降低控制跟随性；1000/周期 必须 ≤ 75。
inline constexpr std::chrono::milliseconds kPublishPeriod(14);

// 鼠标位移定点累加的放大倍数（实际像素 × 该值存进 int64 原子变量）。
// 用途：避开浮点原子操作，同时保留 <1 像素的慢速微调不被截断；发布时除回去还原像素。
// 取值：1024（2^10，还原时无精度损失）。
inline constexpr int64_t kMouseDeltaFixedScale = 1024;

// 鼠标按键在 g_state.pending_buttons 中的位定义（一个 uint32 位图装三个键）。
// 取值：左键 bit0、右键 bit1、中键 bit2，其余位保留。
// 注意：协议里是三个独立 bool，发布时按位拆开分别 set_*_button_down。
inline constexpr uint32_t kButtonLeft = 1u << 0;
// 右键位（bit1）。
inline constexpr uint32_t kButtonRight = 1u << 1;
// 中键位（bit2）。
inline constexpr uint32_t kButtonMid = 1u << 2;

// 外接手柄输入看门狗超时（steady_clock 纳秒，500ms）。
// 用途：超过该时长没有收到手柄帧即判定手柄离线，其注入的键盘位/鼠标键按"全松开"处理。
// 注意：防止拔线或固件死机时机器人一直收到"按住"。
inline constexpr int64_t kControllerInputTimeoutNs = 500'000'000;

// 控制链路看门狗超时（steady_clock 纳秒，300ms）。
// 用途：比赛模式下超过该时长没有一次成功的 KeyboardMouseControl 发布，即判定链路失效，
//       立即释放按键并置位 control_watchdog_expired 供界面告警。
// 注意：应明显大于 kPublishPeriod，避免偶发失败误触发。
inline constexpr int64_t kControlWatchdogTimeoutNs = 300'000'000;

/**
 * @brief 取当前单调时钟的纳秒计数（看门狗用）。
 */
inline int64_t NowSteadyNs() {
    // 取当前单调时钟时刻并转换为纳秒计数。
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   // 取单调时钟当前时刻的纳秒部分。
                   std::chrono::steady_clock::now().time_since_epoch())
            // 提取纳秒整数部分作为返回值。
            .count();
}

// 键鼠模块的共享状态：UI 线程写，上报线程读/取走。
struct KeyboardMouseState {
    // 比赛模式开关（原子，UI 线程写，上报线程与看门狗读）。
    // 取值：true=比赛中（捕获键鼠并按 71Hz 上报）；false=赛前/指挥台（不采集、不上报）。
    // 业务作用：enter_game_mode()/Esc 切换/指挥台每帧强制关闭；上报线程据此决定是否发包。
    std::atomic<bool> game_mode_enabled{false};
    // X 方向累计位移（定点数：像素 × kMouseDeltaFixedScale × 灵敏度，原子累加）。
    // 取值：int64，正常一帧几十~几百；上报线程每周期 exchange(0) 取走并做 ±500 像素限幅。
    // 注意：非比赛模式/断链时会被清零，避免切回比赛时把菜单操作一次性甩给云台。
    std::atomic<int64_t> pending_mouse_x{0};
    // Y 方向累计位移（同 pending_mouse_x；发布时取反以匹配裁判系统坐标系）。
    std::atomic<int64_t> pending_mouse_y{0};
    // 滚轮累计位移（atomic<int32_t>，逐帧累加 io.MouseWheel，不乘灵敏度）。
    // 取值：离散档位，可正可负；上报线程 exchange(0) 取走。
    std::atomic<int32_t> pending_mouse_z{0};
    // 键盘按键状态位图（uint32，位号对应协议 2.2.1 的按键位）。
    // 取值：bit0~15 = W/S/A/D/Shift/Ctrl/Q/E/R/F/G/Z/X/C/V/B，其余位暂未使用。
    // 业务作用：UI 键盘与手柄注入位取并集后写入，上报线程直接填入 keyboard_value。
    std::atomic<uint32_t> pending_keyboard_value{0};
    // 鼠标按键状态位图（uint32，位定义见 kButtonLeft/Right/Mid）。
    // 业务作用：UI 鼠标与手柄注入键取并集后写入，上报线程按位拆成三个协议 bool。
    std::atomic<uint32_t> pending_buttons{0};
    // 外接 RS232 手柄注入的键盘位图（由 set_controller_keyboard_bits 写入）。
    // 注意：只作并集来源，不覆盖真实键盘；手柄离线（超时）时逻辑上视为 0。
    std::atomic<uint32_t> controller_keyboard_bits{0};
    // 外接 RS232 手柄注入的鼠标按键位图（由 set_controller_mouse_buttons 写入）。
    // 注意：与 pending_buttons 取并集；手柄离线时逻辑上视为 0。
    std::atomic<uint32_t> controller_mouse_buttons{0};
    // 最后一次收到手柄输入的 steady_clock 纳秒时刻（每次注入按键都会刷新）。
    // 取值：0=本次运行从未收到过手柄帧；其余为单调时钟纳秒。
    // 业务作用：与 kControllerInputTimeoutNs 比较，判断手柄是否在线。
    std::atomic<int64_t> controller_last_update_ns{0};
    // 最近一次 KeyboardMouseControl 成功发布的 steady_clock 纳秒时刻。
    // 取值：0=从未成功；进入比赛模式时重置为当前时刻，避免把赛前空闲算成超时。
    // 业务作用：发布失败时用它计算距上次成功的间隔，超过 300ms 触发控制看门狗。
    std::atomic<int64_t> last_control_ok_ns{0};
    // 控制链路失效标志（true=已触发看门狗：断链或 300ms 无成功发布）。
    // 业务作用：只在状态翻转时打一条日志/告警，避免 71Hz 刷屏；发布恢复或退出比赛时清零。
    std::atomic<bool> control_watchdog_expired{false};
    // 鼠标灵敏度系数（atomic<float>，由赛前设置滑块按 0.1~5.0 写入，默认 1.0）。
    // 业务作用：UI 采样时乘到每帧位移上，最终影响云台转速；1.0 为原始速度。
    // 注意：只影响鼠标位移，不影响滚轮与按键。
    std::atomic<float> mouse_sensitivity{1.0f};
    // 地图点位标记模式开关（仅 UI 线程读写，非原子）。
    // 用途：表示操作手是否处于"点地图下发标记"的待命状态。
    // 取值：true=标记模式已开启，小地图上的下一次点击会被当作标记点下发；
    //       false=未开启，点击地图不会触发 MapClickCmd。
    // 业务作用：enter_marker_mode() / exit_marker_mode() 分别置位与清零；
    //           send_map_marker() 发送前用它做闸门校验，未开启时只记 WARN 并丢弃本次请求；
    //           发送成功后不会自动退出，需要操作手在面板里手动退出，便于连续打多个点。
    // 注意：发送路径与面板按钮都在 UI 线程同步访问，故不做原子保护；不要在 IO/上报线程读写。
    bool marker_mode_enabled = false;
    // 当前登录身份是否被标记为"指挥手"（队内角色，仅 UI 线程读写，非原子）。
    // 用途：记录本机操作手是否以指挥手身份登录，决定登录成功后是否自动展开指挥台。
    // 取值：true=指挥手；false=普通操作手。
    // 业务作用：set_commander_role() 写入；maybe_auto_enter_commander_console() 在 MQTT
    //           "未连接→已连接"上升沿读取它，只有指挥手才会自动进入指挥台；
    //           取消身份时同时把 commander_console_active 复位，避免指挥台残留。
    // 注意：2027 规则附录二没有"指挥手"这个官方编号，它只是队内约定（登录空中系统 6 号槽位），
    //       因此这里不校验任何 robot_id；也不要把该标志当作数据权限判据。
    bool commander_role_enabled = false;
    // 指挥台界面是否处于打开状态（仅 UI 线程读写，非原子）。
    // 用途：区分"赛前/比赛界面"与"指挥台界面"，并驱动键鼠采集与界面呈现的差异。
    // 取值：true=指挥台已打开；false=指挥台关闭（回到开局面板，登录连接仍然保留）。
    // 业务作用：enter_commander_console() 置 true 并强制退出比赛模式（释放鼠标捕获、恢复箭头）；
    //           exit_commander_console() 只置 false，不退出登录；
    //           update_keyboard_mouse_state() 每帧强制 game_mode_enabled=false，保证指挥台不采集键鼠；
    //           main_window.cpp 用它决定是否绘制指挥台、以及是否跳过比赛界面的快捷键。
    // 注意：该标志与 MQTT 连接状态无关，关闭指挥台不会断开连接。
    bool commander_console_active = false;
    // 地图标记的广播范围开关（仅 UI 线程读写，非原子）。
    // 用途：决定 MapClickCmd 是"群发给除哨兵外的己方"还是"群发包含哨兵"。
    // 取值：true=包含哨兵（协议 is_send_all=2，默认值）；false=不含哨兵（is_send_all=1）。
    // 业务作用：set_marker_mode_include_sentry() 由赛前"地图标记"面板的勾选写入；
    //           send_map_marker() 读取它并转成 MapClickCmd.is_send_all 后下发；
    //           start_panel_rows.cpp 的勾选框通过 is_marker_mode_include_sentry() 回显当前值。
    // 注意：只影响群发范围，不影响"指定客户端"下发；群发时 robot_id 字段按协议固定为 7 字节全 0。
    bool marker_mode_include_sentry = true;
    // F5 盲操覆盖层开关（仅 UI 线程读写，只影响呈现，不参与键鼠上报）。
    // 取值：true=显示盲操提示覆盖层；false=正常界面。
    // 业务作用：main_window.cpp 的 F5 调用 toggle_blind_mode() 翻转，覆盖层绘制在 main_window_overlays.cpp。
    bool blind_mode_enabled = false;
    // 平台层注册的"游戏输入捕获"回调（进入/退出比赛模式时捕获或释放鼠标指针）。
    // 取值：可为空 std::function；调用前必须判空，避免抛 std::bad_function_call。
    // 业务作用：比赛模式边沿、窗口失焦时由 update_keyboard_mouse_state() 调用。
    std::function<void(bool enabled)> game_input_capture_handler;

    // 固定周期上报线程（start_keyboard_mouse_publisher 创建、stop 中 join）。
    // 注意：只由 start/stop 所在线程操作；析构前必须已 join，否则 std::thread 析构会 terminate。
    std::thread publisher_thread;
    // 上报线程运行标志（原子）。
    // 取值：true=继续循环；false=收到停止请求，下一轮退出。
    // 业务作用：start 置 true 后起线程，stop 先置 false 再 join；上报循环也用它判断是否继续。
    std::atomic<bool> publisher_running{false};
    // 上报线程使用的 MQTT 客户端裸指针（start 时绑定、stop 时置空）。
    // 取值：nullptr=未绑定（线程不发送）；非空时由调用方保证生命周期长于线程。
    // 注意：断链/未登录时发布会跳过，但指针不能悬空，否则上报线程会解引用野指针。
    RoboGo::io::MqttClient *publisher_client = nullptr;

    // 地图地形分层叠加开关（仅 UI 线程读写，小地图与指挥台地图共用同一份状态）。
    // 取值：true=在地图上叠加地形层（默认）；false=只画基础地图。
    // 业务作用：toggle_terrain_overlay() 翻转；mini_map.cpp / commander_panel_map.cpp 读取后决定是否绘制地形纹理。
    bool terrain_overlay_enabled = true;
};

// 全局唯一状态实例（inline 变量，跨 TU 只保留一份，避免重复定义与多份状态并存）。
// 注意：常量初始化，无静态初始化顺序问题；两个 TU 都必须包含本头文件再访问。
inline KeyboardMouseState g_state;

}  // namespace RoboGo::keyboard_mouse_detail
