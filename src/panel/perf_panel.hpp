// perf_panel.hpp：性能浮层声明。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]

// 数据来源为 app::perf::Snapshot 的一次性只读快照；F12 显隐状态也由 app::perf 维护。
// 显示顺序为网络 UDP、重组、解码、RGBA 显示，以及界面/整帧/Present 近似指标。
namespace RoboGo::panel {

/**
 * @brief 绘制性能浮层（默认隐藏，F12 呼出）。
 * @note 说明：内部自行判断可见性，调用方可以每帧无条件调用。
 */
void ShowPerformancePanel();

}  // namespace RoboGo::panel
