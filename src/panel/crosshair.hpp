// crosshair.hpp：准星绘制面板，声明 ShowCrosshair 接口。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]
// 引入主窗口头文件（提供 State 类型与 ImGui/ImVec 等依赖）
#include "main_window.hpp"
/**
 * @brief 在屏幕中心绘制十字准星 + 单圈枪管热量环 + 热量数值。
 * @note 思路：ImDrawList 直接画固定的白色底环 + 从 12 点逆时针的热量弧，按 1/2、3/4 上限分档换色；内层血量环、中层缓冲环、棕色余辉、火花线与事件涟漪均已移除。
 */
// 绘制顺序：四段十字线、固定底环、12 点刻度、热量弧、热量数值，最后按原始热量决定是否显示 OVERHEAT。
// 数据来源为 robot_dynamic_status.current_heat 与 robot_static_status.max_heat；缺失时显示占位文本。
void ShowCrosshair(const State &state);
