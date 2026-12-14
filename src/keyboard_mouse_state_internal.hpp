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
inline constexpr std::chrono::milliseconds kPublishPeriod(14);

// 鼠标位移定点累加的放大倍数：把浮点位移放大成整数存进原子变量，发布时再除回去。
inline constexpr int64_t kMouseDeltaFixedScale = 1024;

// 鼠标按键在 g_state.pending_buttons 中的位定义。
inline constexpr uint32_t kButtonLeft = 1u << 0;
inline constexpr uint32_t kButtonRight = 1u << 1;
inline constexpr uint32_t kButtonMid = 1u << 2;

// 外接手柄输入看门狗：超过该时长没有新帧即认为手柄离线。
inline constexpr int64_t kControllerInputTimeoutNs = 500'000'000;

// 控制链路看门狗：比赛模式下 300ms 没有成功发布即判定链路失效。
inline constexpr int64_t kControlWatchdogTimeoutNs = 300'000'000;

/**
 * @brief 取当前单调时钟的纳秒计数（看门狗用）。
 */
inline int64_t NowSteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

// 键鼠模块的共享状态：UI 线程写，上报线程读/取走。
struct KeyboardMouseState {
    // 跨线程共享状态(UI 线程写，上报线程读/取走)
    std::atomic<bool> game_mode_enabled{false};
    // 鼠标位移用定点数累加（实际像素 * kMouseDeltaFixedScale）。
    std::atomic<int64_t> pending_mouse_x{0};
    std::atomic<int64_t> pending_mouse_y{0};
    std::atomic<int32_t> pending_mouse_z{0};
    // 键盘按键状态位图
    std::atomic<uint32_t> pending_keyboard_value{0};
    // 鼠标按键状态位图
    std::atomic<uint32_t> pending_buttons{0};
    // 外接 RS232 手柄注入的按键（与 UI 键盘/鼠标取并集，不覆盖真实输入）
    std::atomic<uint32_t> controller_keyboard_bits{0};
    std::atomic<uint32_t> controller_mouse_buttons{0};
    // 最后一次收到手柄输入的时刻（steady_clock 纳秒），用于手柄看门狗。
    std::atomic<int64_t> controller_last_update_ns{0};
    // 控制链路看门狗：最近一次 KeyboardMouseControl 成功发布的时刻，以及失效标志。
    std::atomic<int64_t> last_control_ok_ns{0};
    std::atomic<bool> control_watchdog_expired{false};
    // 仅 UI 线程访问的状态(含地形叠加开关，地图界面共用)
    std::atomic<float> mouse_sensitivity{1.0f};
    bool marker_mode_enabled = false;
    bool commander_role_enabled = false;
    bool commander_console_active = false;
    bool marker_mode_include_sentry = true;
    // F5 盲操覆盖层（只影响呈现）
    bool blind_mode_enabled = false;
    std::function<void(bool enabled)> game_input_capture_handler;

    // 上报线程自身状态
    std::thread publisher_thread;
    std::atomic<bool> publisher_running{false};
    RoboGo::io::MqttClient *publisher_client = nullptr;

    // terrain overlay toggle: shared by both map views
    bool terrain_overlay_enabled = true;
};

// 全局唯一状态实例（带 inline，跨 TU 只保留一份）。
inline KeyboardMouseState g_state;

}  // namespace RoboGo::keyboard_mouse_detail
