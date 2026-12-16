// video_uv.hpp：视频纹理的 UV 辅助——用采样坐标实现 180° 方向翻转，避免在解码线程重排像素。
//
// 线程模型：纯内联函数，只接收调用方栈上的 ImVec2，可在任意构建界面的线程调用；
//           实际只在主循环的 UI 构建阶段使用。
// 关键不变量：翻转只交换 UV，不修改纹理、顶点或像素缓冲；uv0/uv1 必须是 AddImage 使用的同一对坐标。
#pragma once

// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImVec2：UV 坐标类型，由 ImGui 提供。
#include "imgui.h"
// [/pch-split]
// std::swap：交换 x/y 分量。
#include <utility>

namespace RoboGo::ui {

/**
 * @brief 需要 180° 翻转显示时，把纹理 UV 的左上/右下坐标首尾对调。
 * @param inverted true=旋转 180°；false=保持原坐标。
 * @param uv0 出参：图像左上角 UV，翻转时会被改写。
 * @param uv1 出参：图像右下角 UV，翻转时会被改写。
 * @note 思路：同时交换 u、v，等价于把采样图像旋转 180°；
 *       若只交换 u 会变成水平镜像，只交换 v 会变成垂直镜像。
 */
inline void FlipUv180(const bool inverted, ImVec2 &uv0, ImVec2 &uv1) {
    // 未开启翻转时直接返回，uv0/uv1 保持调用方设置的默认值。
    if (!inverted) return;
    // 交换水平方向：左上 u 与右下 u 对调。
    std::swap(uv0.x, uv1.x);
    // 交换垂直方向：左上 v 与右下 v 对调；两次交换共同形成 180° 旋转。
    std::swap(uv0.y, uv1.y);
}

}  // namespace RoboGo::ui
