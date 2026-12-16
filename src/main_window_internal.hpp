// main_window_internal.hpp：主窗口内部的覆盖层绘制函数。
//
// 使用范围：仅 main_window.cpp 与 main_window_overlays.cpp 等主窗口内部实现包含；
//           各业务面板不应依赖这里的覆盖层细节。
// 线程模型：所有函数都在 ImGui 帧构建阶段由主线程调用。

#pragma once

// 预编译头：提供标准库类型与常用宏。
#include <pch.hpp>

// ImTextureRef：视频纹理句柄类型。
#include "imgui.h"

// State 只以引用出现，这里前置声明即可，避免把头文件中的完整状态定义暴露给所有调用方。
struct State;

// 应用层内部实现命名空间：detail 表示不是公共业务接口。
namespace RoboGo::app::detail {

/**
 * @brief 绘制 F5 盲操覆盖层。
 * @param state 全局比赛状态，用于显示阶段、HP、弹量与热量。
 * @param video_texture_ref UDP 视频纹理句柄。
 * @param video_ready 当前视频是否可显示。
 * @param video_inverted 是否按 180° 翻转显示。
 * @note 仅在盲操模式开启且 F3 协议页未显示时绘制；不改变控制链路。
 */
void ShowBlindOverlay(const State &state, ImTextureRef video_texture_ref, bool video_ready,
                      // 参数续行：视频方向翻转标记。
                      bool video_inverted);

/**
 * @brief 绘制图传断流提示遮罩。
 * @param video_ready 当前视频是否在超时阈值内刷新。
 * @param texture_valid 是否曾经拥有有效纹理；用于区分“冻结最后一帧”和“从未收到画面”。
 * @note 只在比赛模式且视频未就绪时显示，不接管输入。
 */
void ShowVideoHealthMask(bool video_ready, bool texture_valid);

}  // namespace RoboGo::app::detail
