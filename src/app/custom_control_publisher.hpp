// 自定义控制包（CustomControl）下发：把敌方血量压缩成 13 字节，按固定周期发给机器人电控。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]

// MqttClient：发布 CustomControl 话题
#include "io/mqtt_client.hpp"
// State：读取全局单位状态
#include "main_window.hpp"
// 主线程每帧调用：把最新敌情打包成待发快照，不直接发布。
void RefreshCustomControlPayload(State &state);
// 键鼠上报线程按 ~71Hz 调用：发布最新快照；尚无快照时返回 false。
bool PublishCustomControlFrame(RoboGo::io::MqttClient &mqtt_client);
