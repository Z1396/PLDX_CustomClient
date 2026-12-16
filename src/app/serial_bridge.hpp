// serial_bridge.hpp：把串口手柄帧转换为键鼠输入。
// 上游：串口 IO 线程的完整协议帧；下游：全局键鼠状态。调用方需保证帧生命周期覆盖本函数。
// serial_bridge.hpp：把串口手柄帧转换为键鼠输入。

// 线程与不变量：仅由串口 IO 回调线程调用；内部映射状态不另加锁，输入与 UI 状态按既有接口取并集。

#pragma once

#include "io/referee_frame.hpp"

namespace RoboGo::app {

/**
 * @brief 处理串口收到的一帧控制器数据：解码、摇杆速度积分与按键映射。
 * @param frame 完整串口协议帧；仅在本调用期间读取。
 * @param raw_mode true 时只记录原始帧，不做协议映射。
 * @param pixels_per_second 摇杆满杆时每秒注入的鼠标像素数。
 */
void HandleControllerFrame(const RoboGo::io::referee::Frame &frame, bool raw_mode,
                           // 参数续行：像素缩放速度。
                           float pixels_per_second);

}  // namespace RoboGo::app
