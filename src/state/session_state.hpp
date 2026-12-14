// session_state.hpp：终端本地会话/操作意图状态（非裁判系统下发）。
#pragma once

namespace RoboGo::state {

// 本机操作手在界面上切换的控制意图；由自定义控制包下发给机器人电控。
struct SessionState {
    // 自瞄开关
    bool auto_aim = false;
    // 小陀螺开关
    bool gyro = false;
};

}  // namespace RoboGo::state
