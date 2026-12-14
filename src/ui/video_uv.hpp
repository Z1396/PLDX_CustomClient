// video_uv.hpp：视频纹理的 UV 辅助——用采样坐标实现 180° 方向翻转，避免在解码线程重排像素。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]
#include <utility>

namespace RoboGo::ui {

/**
 * @brief 需要 180° 翻转显示时，把纹理 UV 的左上/右下坐标首尾对调。
 * @note 思路：UV 翻转只影响采样，像素数据保持解码器输出原样；关闭时原样返回。
 * @param inverted 是否翻转；uv0/uv1 为 ImGui::AddImage 的左上/右下 UV。
 */
inline void FlipUv180(const bool inverted, ImVec2 &uv0, ImVec2 &uv1) {
    if (!inverted) return;
    std::swap(uv0.x, uv1.x);
    std::swap(uv0.y, uv1.y);
}

}  // namespace RoboGo::ui
