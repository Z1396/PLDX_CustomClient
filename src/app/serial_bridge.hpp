// serial_bridge.hpp：把串口手柄帧转换为键鼠输入。

#pragma once

#include "io/referee_frame.hpp"

namespace RoboGo::app {

// 处理串口收到的一帧控制器数据：解码 -> 摇杆积分 -> 按键映射。
void HandleControllerFrame(const RoboGo::io::referee::Frame &frame, bool raw_mode,
                           float pixels_per_second);

}  // namespace RoboGo::app
