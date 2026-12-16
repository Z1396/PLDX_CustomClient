// Event 消息的中文文案翻译与顶部提示入队：不依赖 ImGui，可单独测试。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "main_window.hpp"
namespace RoboGo::mqtt {

// 把协议 Event 的字段 1 event_id（int32，1~16 为当前已定义编号）和字段 2 param
// （字符串，逗号分隔的参数含义随编号变化）翻译成中文描述。
// 未识别 ID、未知参数或缺逗号时保留原始值，不做静默丢弃；返回独立字符串。
std::string FormatEventText(const Event &event);

// 事件写入日志时的级别：0 INFO / 1 WARNING / 2 ERROR。
// 本函数只映射日志级别，不决定是否弹 Toast；未列出的 ID 返回 0。
int EventLogLevel(uint32_t event_id);

// 把重要事件推进 state.event_toasts；调用方负责先完成 QoS1 去重并写系统日志。
// Toast 级别由 event_id 决定：0 普通 / 1 重要 / 2 危急；未登记事件直接 return。
// 队列只在写入时清理超过 6000ms 的旧项，并最多保留 6 条。
void PushEventToast(State &state, uint32_t event_id, const std::string &text);

}  // namespace RoboGo::mqtt
