// mini_map.hpp：战场小地图面板的对外接口。
//
// 布局：独立的无边框浮动 ImGui 窗口，地图内容铺满窗口，外框和提示层由实现绘制。
// 数据流：State 提供雷达目标；MqttClient 仅在标记模式的有效点击时用于下发坐标；
// 底图与地形纹理及尺寸由平台层提供，本接口不拥有纹理。
// 交互不变量：屏幕位置按 280×150 场地逻辑尺寸线性映射；阵营未知时不画敌人，
// 地形层受 M 键开关控制；2027 起不绘制哨兵路径，避免与本地标记混淆。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImTextureRef/ImVec2：纹理句柄、尺寸和坐标类型。
#include "imgui.h"
// [/pch-split]
// State：雷达机器人位置与机器人静态身份快照。
#include "main_window.hpp"
// MqttClient：标记模式下发送地图坐标。
#include "io/mqtt_client.hpp"

/**
 * @brief 绘制战场小地图，显示双方机器人位置，并支持标记模式点击下发坐标。
 * @param state 只读比赛状态；无雷达数据或阵营未知时不绘制单位。
 * @param mqtt_client 标记模式下发送地图坐标的 MQTT 客户端。
 * @param mini_map_texture_ref 地图底图纹理；无效时使用纯色底。
 * @param mini_map_texture_size 底图原始像素尺寸，用于有效性检查；当前 UV 取整幅。
 * @param mini_map_terrain_texture_ref 地形分层叠加纹理，可无效。
 * @param mini_map_terrain_texture_size 地形层原始像素尺寸。
 * @note 2027 起不再绘制哨兵路径；路径数据仍解析进 State，本接口不消费它。
 * @note 地形叠加层由 M 键和纹理有效性共同决定是否显示；本地点击标记仅为 UI 反馈，
 *       保存于实现内部并在 8 秒后淡出，不写回 State。
 */
void ShowMiniMap(const State &state,
                 // 标记点击时传递给 send_map_marker 的客户端引用。
                 RoboGo::io::MqttClient &mqtt_client,
                 // 底图纹理句柄。
                 ImTextureRef mini_map_texture_ref,
                 // 底图原始像素尺寸，用于判断纹理是否可用。
                 const ImVec2 &mini_map_texture_size,
                 // 地形分层叠加层引用，可为无效句柄。
                 ImTextureRef mini_map_terrain_texture_ref,
                 // 地形叠加层原始像素尺寸。
                 const ImVec2 &mini_map_terrain_texture_size);
