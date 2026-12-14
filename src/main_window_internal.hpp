// main_window_internal.hpp：主窗口内部的覆盖层绘制函数。

#pragma once

#include <pch.hpp>

#include "imgui.h"

struct State;

namespace RoboGo::app::detail {

// F5 盲操覆盖层。
void ShowBlindOverlay(const State &state, ImTextureRef video_texture_ref, bool video_ready,
                      bool video_inverted);

// 图传断流遮罩。
void ShowVideoHealthMask(bool video_ready, bool texture_valid);

}  // namespace RoboGo::app::detail
