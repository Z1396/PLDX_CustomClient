// mini_map.hpp：小地图面板，声明 ShowMiniMap 接口。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]
// 提供 State（雷达/路径数据）
#include "main_window.hpp"
// 提供 MqttClient（标记模式下下发坐标）
#include "io/mqtt_client.hpp"
/**
 * @brief 绘制战场小地图，显示双方机器人位置与建筑，并支持标记模式点击下发坐标。
 * @note 2027 起**不再绘制哨兵路径**（形状完全由数据决定，画在 200px 的小图上容易和标记点混淆）；
 *       路径数据仍照常解析进 State，需要时可以在 DrawMapLayers 里恢复。
 * @note 参数：state 提供雷达/路径数据；mqtt_client 用于发送地图标记；mini_map_texture_ref/size 为地图底图纹理及其尺寸；mini_map_terrain_texture_ref/size
 *        为地形分层叠加层（2027 高度掩膜上色版，按 M 键开关）。
 */
void ShowMiniMap(const State &state,
                 // mqtt_client：标记模式下发送地图坐标的 MQTT 客户端
                 RoboGo::io::MqttClient &mqtt_client,
                 // mini_map_texture_ref：地图底图纹理引用
                 ImTextureRef mini_map_texture_ref,
                 // mini_map_texture_size：底图原始像素尺寸，用于屏幕坐标换算
                 const ImVec2 &mini_map_texture_size,
                 // 地形分层叠加层引用（可空）
                 ImTextureRef mini_map_terrain_texture_ref,
                 // 叠加层原始像素尺寸
                 const ImVec2 &mini_map_terrain_texture_size);
