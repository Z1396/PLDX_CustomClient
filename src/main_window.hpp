// 主窗口与全局状态定义：本文件声明主界面入口 ShowMainWindow 及共享状态 State。
//
// 线程模型：State 的业务数据由主线程在 ProcessMessages/UpdateState 中更新；
//           日志等少量字段可能由后台线程产生，具体同步由 BackgroundServices 收敛。
//           ShowMainWindow 只能在主线程的 ImGui 帧内调用。
#pragma once

// 预编译头：标准库容器、字符串、时间与常用宏。
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImTextureRef/ImVec2：纹理句柄与尺寸。
#include "imgui.h"
// ImGui 输入框的 std::string 适配。
#include "imgui_stdlib.h"
// protobuf 消息基类：下行消息解析与分发使用。
#include <google/protobuf/message.h>
// 2027 裁判系统 protobuf 生成类型。
#include <messages.pb.h>
// [/pch-split]
// 自定义控制包的载荷定义与发布接口。
#include "custom_control_payload.hpp"
// MQTT 客户端：界面操作直接下发选型、开始比赛等指令。
#include "io/mqtt_client.hpp"
// State 的三个组成部分：比赛快照、会话意图、界面状态。
#include "state/match_snapshot.hpp"
#include "state/session_state.hpp"
#include "state/ui_state.hpp"

// 为现有调用点保留短名字；新代码可以直接使用 RoboGo::state:: 前缀。
// 带时间戳的 Buff 状态。
using RoboGo::state::BuffWithTimestamp;
// 顶部事件提示。
using RoboGo::state::EventToast;
// 车辆/系统日志条目。
using RoboGo::state::LogEntry;
// 机器人状态摘要。
using RoboGo::state::RobotStatus;

// 全局状态：比赛快照 + 会话意图 + 界面状态。
// 采用组合式继承是为了让现有 `state.game_status` 等调用点保持稳定；
// 新模块可以只依赖 MatchSnapshot / SessionState / UiState 中需要的那个基类。
struct State : RoboGo::state::MatchSnapshot,
               // 继承模板参数续行：会话状态。
               RoboGo::state::SessionState,
               // 继承模板参数续行：UI 状态。
               RoboGo::state::UiState {};

// UDP 视频流判定为不可用的超时阈值（超过该时间未刷新则回退到备选视频源）。
// 250ms 约等于 60fps 下 15 帧；超过该窗口说明不是普通抖动，界面应提示断流。
inline constexpr auto kUdpVideoFallbackTimeout = std::chrono::milliseconds(250);

/**
 * @brief 创建并返回初始化的全局状态。
 * @return 已清零红蓝双方机器人数组、初始化默认界面/会话字段的 State。
 */
State CreateInitialState();

/**
 * @brief 主界面绘制入口：按布局顺序组织各面板。
 * @param state 只读全局状态；界面需要修改的会话意图通过 MQTT 或全局 UI 状态完成。
 * @param mqtt_client MQTT 客户端引用，开局面板用它下发选型/开始比赛等指令。
 * @param video_texture_ref UDP 视频纹理句柄。
 * @param video_size UDP 视频原始像素尺寸，用于宽高比与坐标换算。
 * @param udp_video_display_ready 视频是否在超时阈值内且纹理就绪。
 * @param udp_video_inverted 当前是否按 180° 方向显示。
 * @param mini_map_texture_ref 小地图底图纹理句柄。
 * @param mini_map_texture_size 小地图底图像素尺寸，用于把场地坐标映射到控件。
 * @param mini_map_terrain_texture_ref 地形分层叠加层句柄。
 * @param mini_map_terrain_texture_size 地形层像素尺寸。
 * @return true=界面按钮请求切换 UDP 视频 180° 方向；false=无请求。
 * @note 本函数只构建 ImGui 绘制命令，不提交 GPU；必须在 ImGui::NewFrame 与 Render 之间调用。
 */
bool ShowMainWindow(const State &state,
                    // 参数续行：MQTT 客户端引用。
                    RoboGo::io::MqttClient &mqtt_client,
                    // 参数续行：视频纹理引用。
                    ImTextureRef video_texture_ref,
                    // 参数续行：视频纹理尺寸。
                    const ImVec2 &video_size,
                    // 参数续行：UDP 视频显示就绪。
                    bool udp_video_display_ready,
                    // 参数续行：UDP 视频方向翻转。
                    bool udp_video_inverted,
                    // 参数续行：小地图纹理引用。
                    ImTextureRef mini_map_texture_ref,
                    // 参数续行：小地图纹理尺寸。
                    const ImVec2 &mini_map_texture_size,
                    // 参数续行：小地图地形纹理引用。
                    ImTextureRef mini_map_terrain_texture_ref,
                    // 参数续行：小地图地形纹理尺寸。
                    const ImVec2 &mini_map_terrain_texture_size);

/**
 * @brief 每帧推进需要基于本地时间清理的状态。
 * @param state 待更新的全局状态。
 * @note 例如 Buff 过期、事件提示超时；不负责网络消息解析。
 */
void UpdateState(State &state);

/**
 * @brief 处理从 MQTT 收到的裁判系统/模拟器消息。
 * @param state 写入解析结果的目标状态。
 * @param mqtt_client MQTT 客户端引用；下行分发目前未直接使用，保留以统一签名。
 * @param topic 消息 topic，即裁判系统协议里的消息类型（如 "GameStatus"）。
 * @param payload 原始 protobuf 字节串，交给对应消息类型 ParseFromString。
 * @note 按 topic 查表分发；解析失败只记录，不中断后续消息。
 */
void HandleMqttMessage(State &state,
                       // 参数续行：MQTT 客户端引用。
                       RoboGo::io::MqttClient &mqtt_client,
                       // 参数续行：消息 topic。
                       const std::string &topic,
                       // 参数续行：消息 payload。
                       const std::string &payload);

/**
 * @brief 追加一条本车（操作手视角）日志，同时输出到终端日志。
 * @param state 保存日志缓冲区的全局状态。
 * @param type 日志类型：0 普通、1 警告、2 错误。
 * @param text 日志正文。
 */
void AppendVehicleLog(State &state, int type, const std::string &text);

/**
 * @brief 追加一条系统日志（裁判系统事件/判罚等），同时输出到终端日志。
 * @param state 保存日志缓冲区的全局状态。
 * @param type 日志类型：0 普通、1 警告、2 错误。
 * @param text 日志正文；重复事件可能在内部按时间窗折叠。
 */
void AppendSystemLog(State &state, int type, const std::string &text);
