// commander_panel.hpp：指挥手全屏综合指挥台的对外绘制接口。
//
// 布局：主视口内依次绘制全宽顶栏，以及左（我方）、中（地图/KPI/事件/机制）、
// 右（敌方/指令）三栏；具体矩形由 commander_panel_layout.hpp 的 Layout 描述。
// 数据流：State 是只读比赛快照；纹理句柄和尺寸由平台层传入；MqttClient 只用于
// 顶栏连接状态、退出登录，以及经子模块下发的指令。
// 交互不变量：本接口不持有纹理所有权、不写回 State；所有尺寸按 DPI 缩放，
// 地图保持 280:150 的场地比例，缺失数据不得被解释成有效实时值。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImTextureRef/ImVec2：纹理句柄与二维尺寸、坐标类型。
#include "imgui.h"
// [/pch-split]
// State：比赛阶段、双方机器人、建筑、经济、日志等只读快照。
#include "main_window.hpp"
// MqttClient：读取连接状态，并在指挥手退出时清空 client_id。
#include "io/mqtt_client.hpp"

/**
 * @brief 绘制全屏综合指挥台；指挥手登录后自动进入，其它身份也可从开局面板打开。
 * @param state 主线程维护的全部比赛数据，本帧只读。
 * @param mqtt_client MQTT 客户端；顶栏读取连接状态，子模块通过指令门面间接触发发送。
 * @param video_texture_ref 当前主图传纹理；无效句柄由左栏按无信号处理。
 * @param video_size 图传源纹理像素尺寸，用于保持预览宽高比和裁切 UV。
 * @param video_ready 图传是否在有效时效内刷新；false 时显示无信号占位。
 * @param video_inverted 是否将现场预览旋转 180°；只改变 UV，不改变视频数据。
 * @param map_texture_ref 战术地图底图纹理；无效时只画地图底色。
 * @param map_texture_size 地图底图原始像素尺寸；当前 UV 取整幅，尺寸仅作有效性检查。
 * @param map_terrain_texture_ref 地形分层叠加纹理；受 M 键开关和纹理有效性共同控制。
 * @param map_terrain_texture_size 地形层原始像素尺寸，用于判断纹理是否可用。
 * @note 所有纹理的生命周期归平台/渲染层，本函数只在当前 ImGui 帧内引用，不保存句柄。
 */
void ShowCommanderPanel(const State &state,
                        // 传入可修改引用是因为退出登录会调用 set_client_id("")；绘制本身不修改比赛状态。
                        RoboGo::io::MqttClient &mqtt_client,
                        // 图传纹理按值传递轻量句柄，不在此取得所有权。
                        ImTextureRef video_texture_ref,
                        // 图传源尺寸按只读引用传递。
                        const ImVec2 &video_size,
                        // 图传就绪标志由调用方根据纹理和刷新时间判定。
                        bool video_ready,
                        // 方向标志只影响预览 UV。
                        bool video_inverted,
                        // 地图底图句柄。
                        ImTextureRef map_texture_ref,
                        // 地图底图尺寸。
                        const ImVec2 &map_texture_size,
                        // 地形叠加层句柄，可能为无效纹理。
                        ImTextureRef map_terrain_texture_ref,
                        // 地形叠加层尺寸。
                        const ImVec2 &map_terrain_texture_size);
