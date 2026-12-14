// 主窗口与全局状态定义：本文件声明主界面入口 ShowMainWindow 及共享状态 State。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_stdlib.h"
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "custom_control_payload.hpp"
#include "io/mqtt_client.hpp"
#include "state/match_snapshot.hpp"
#include "state/session_state.hpp"
#include "state/ui_state.hpp"

// 为现有调用点保留短名字；新代码可以直接使用 RoboGo::state:: 前缀。
using RoboGo::state::BuffWithTimestamp;
using RoboGo::state::EventToast;
using RoboGo::state::LogEntry;
using RoboGo::state::RobotStatus;

// 全局状态：比赛快照 + 会话意图 + 界面状态。
// 采用组合式继承是为了让现有 `state.game_status` 等调用点保持稳定；
// 新模块可以只依赖 MatchSnapshot / SessionState / UiState 中需要的那个基类。
struct State : RoboGo::state::MatchSnapshot,
               RoboGo::state::SessionState,
               RoboGo::state::UiState {};

// UDP 视频流判定为不可用的超时阈值（超过该时间未刷新则回退到备选视频源）。
inline constexpr auto kUdpVideoFallbackTimeout = std::chrono::milliseconds(250);

// 创建并返回初始化的全局状态（清零红蓝双方机器人数组等）。
State CreateInitialState();

// 主界面绘制入口：按布局顺序组织各面板，并返回用户是否请求切换 UDP 视频上下翻转。
bool ShowMainWindow(const State &state,
                    // MQTT 客户端引用(开局面板下发选型/开始比赛指令用)
                    RoboGo::io::MqttClient &mqtt_client,
                    // 主/次视频纹理句柄(UDP 视频源，交给 ImGui 背景绘制层贴图)
                    ImTextureRef video_texture_ref,
                    // UDP 视频原始像素尺寸，用于保持宽高比缩放
                    const ImVec2 &video_size,
                    // UDP 视频当前是否有可显示帧(超时未刷新则为 false)
                    bool udp_video_display_ready,
                    // UDP 视频当前是否按 180° 方向显示(展示勾选态)
                    bool udp_video_inverted,
                    // 小地图底图纹理句柄(场地俯视图)
                    ImTextureRef mini_map_texture_ref,
                    // 小地图底图像素尺寸，用于坐标换算
                    const ImVec2 &mini_map_texture_size,
                    // 地形分层叠加层句柄
                    ImTextureRef mini_map_terrain_texture_ref,
                    // 地形分层叠加层尺寸
                    const ImVec2 &mini_map_terrain_texture_size);

// 每帧调用：清理已过期的 Buff 等需要基于时间推进的本地状态。
void UpdateState(State &state);

// 处理从 MQTT 收到的裁判系统/模拟器消息：
// 按 topic 解析对应 protobuf，刷新 UI 状态，必要时生成系统日志或透传自定义字节块。
void HandleMqttMessage(State &state,
                       // MQTT 客户端引用(下行分发目前未直接使用，保留以统一签名)
                       RoboGo::io::MqttClient &mqtt_client,
                       // 消息话题名，即裁判系统协议里的消息类型(如 "GameStatus")
                       const std::string &topic,
                       // 消息原始字节串，交给对应 protobuf 的 ParseFromString 反序列化
                       const std::string &payload);

// 追加一条本车（操作手视角）日志，同时输出到终端日志。
void AppendVehicleLog(State &state, int type, const std::string &text);

// 追加一条系统日志（裁判系统事件/判罚等），同时输出到终端日志。
void AppendSystemLog(State &state, int type, const std::string &text);
