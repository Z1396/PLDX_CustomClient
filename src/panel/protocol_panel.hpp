// protocol_panel.hpp：默认隐藏的协议调试页（F3 呼出）。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]
#include "io/mqtt_client.hpp"
// 全局状态；仅用于读取 TimedState，避免头文件循环依赖。
// 入口只读其中的数据时效，不触发协议解析或状态写入。
struct State;

// 实现数据：mqtt::SnapshotProtocolRuntime 的统计/摘要、MqttClient 的 SUBACK 与重连快照、
// State::timed 的数据时效，以及 CommandService 的指令记录；按 F3 才切换和显示。
namespace RoboGo::panel {

// 绘制协议调试页：下行 topic 到达计数/最近时刻/时效/10 秒速率/解析失败、SUBACK 状态、
// 重连快照、未知 topic 与指令审计。默认隐藏，按 F3 开关；不接管比赛输入。
// 统计来自主线程运行时记录；快照复制字符串和记录，页面仅显示，不提供剪贴板复制操作。
void ShowProtocolPanel(const State &state, RoboGo::io::MqttClient &mqtt_client);

// 协议页当前是否可见（F3 已打开且未关闭）。
// 盲操覆盖层据此让位：调试时必须能真正看到协议页，关闭后再恢复覆盖层。
bool IsProtocolPanelVisible();

}  // namespace RoboGo::panel
