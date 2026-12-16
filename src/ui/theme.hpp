// ui/theme.hpp：2027 自定义终端统一视觉令牌（header-only，无 .cpp，无需改 CMake 源列表）。
//
// 设计原则：
//   1) 60/30/10 —— 大面积只用三级中性表面，降饱和语义色只用于状态与关键数值；
//   2) 低对比描边（alpha 0.08~0.15）+ 8/12 圆角，替代 1px 硬边框与直角矩形；
//   3) 纯色绘制，不加模糊/阴影/渐变（ImGui 软件绘制，帧预算 16.6ms）；
//   4) 关键数值保持高对比，赛场强光下仍要 1 秒读清。
//
// 注意：IM_COL32 打包为 ABGR，取通道时按 r=bits0-7 / g=bits8-15 / b=bits16-23 / a=bits24-31。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
// [/pch-split]

namespace RoboGo::ui {

// ---------------- 表面与文字 ----------------
// 页面最底层背景：视频未覆盖的区域、窗口底色。
constexpr ImU32 kSurface0 = IM_COL32(11, 16, 24, 255);
// 卡片 / 子窗口 / 弹出层表面。
constexpr ImU32 kSurface1 = IM_COL32(26, 34, 48, 255);
// 悬浮 / 控件 / 选中态表面。
constexpr ImU32 kSurface2 = IM_COL32(36, 46, 62, 255);
// 主要正文与关键数值。
constexpr ImU32 kTextPrimary = IM_COL32(230, 235, 242, 255);
// 次级说明文字。
constexpr ImU32 kTextSecondary = IM_COL32(138, 152, 171, 255);
// 弱化、禁用与提示文字。
constexpr ImU32 kTextTertiary = IM_COL32(100, 112, 130, 255);
// 低对比描边：白色 alpha 38/255，约 0.15。
constexpr ImU32 kBorder = IM_COL32(255, 255, 255, 38);
// 分隔线：白色 alpha 26/255，约 0.10。
constexpr ImU32 kSeparator = IM_COL32(255, 255, 255, 26);

// ---------------- 语义色（降饱和） ----------------
// 红方队伍/血量等危险语义。
constexpr ImU32 kTeamRed = IM_COL32(229, 72, 77, 255);
// 蓝方队伍/信息链接。
constexpr ImU32 kTeamBlue = IM_COL32(78, 168, 255, 255);
// 主操作 / 在线 / 成功。
constexpr ImU32 kAccent = IM_COL32(72, 180, 140, 255);
// 退出登录等破坏性操作。
constexpr ImU32 kDanger = IM_COL32(200, 76, 72, 255);
// 警告 / 标记。
constexpr ImU32 kWarning = IM_COL32(217, 164, 65, 255);
// 哨兵 / 飞镖指令。
constexpr ImU32 kSentry = IM_COL32(150, 135, 210, 255);

// ---------------- 形状 ----------------
// 控件圆角：按钮、输入框、滚动条。
constexpr float kRadiusControl = 8.0f;
// 卡片与窗口圆角。
constexpr float kRadiusCard = 12.0f;

/**
 * @brief 替换 ImU32 颜色的 alpha 通道，保留 RGB。
 * @param color 原颜色（IM_COL32 的 ABGR 打包值）。
 * @param alpha 新透明度，0=完全透明，255=不透明；调用方负责传入合法范围。
 * @return 替换 alpha 后的颜色。
 * @note constexpr 以便用于其它全局常量的初始化。
 */
constexpr ImU32 WithAlpha(ImU32 color, int alpha) {
    // 低 24 位是 BGR 颜色通道，掩码清除高 8 位 alpha；再把新 alpha 移到 bit24~31。
    return (color & 0x00FFFFFFu) | (static_cast<ImU32>(alpha) << 24);
}

/**
 * @brief 把高饱和色向亮度靠近（desaturate），再整体提亮/压暗（lift）。
 * @param color 输入颜色。
 * @param desaturate 去饱和比例，0=原色，1=完全灰度。
 * @param lift 向白色提升的比例；负数会向黑色方向变化。
 * @return 处理后的颜色，alpha 保持不变。
 * @note 用于保留色相语义、去掉刺眼感，例如紫色指令按钮和彩色面板标题。
 */
constexpr ImU32 Tint(ImU32 color, float desaturate, float lift) {
    // 从 ABGR 打包值中依次取出 R/G/B/A 通道：IM_COL32 的 R 在最低 8 位，A 在最高 8 位。
    const int r = static_cast<int>(color & 0xFFu);
    // 提取绿色通道：右移 8 位后掩码 0xFF。
    const int g = static_cast<int>((color >> 8) & 0xFFu);
    // 提取蓝色通道：右移 16 位后掩码 0xFF。
    const int b = static_cast<int>((color >> 16) & 0xFFu);
    // 提取 alpha 通道：右移 24 位后掩码 0xFF。
    const int a = static_cast<int>((color >> 24) & 0xFFu);
    // Rec.709 亮度权重，作为去饱和时靠拢的灰度值。
    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    // 逐通道处理；constexpr lambda 使整个函数可在编译期求值。
    auto channel = [&](int value) constexpr -> int {
        // 先在原色与亮度之间插值：desaturate 越大越接近灰色。
        const float muted = value * (1.0f - desaturate) + lum * desaturate;
        // 再向白色 (255) 插值；lift 为负时等价于向小于 255 的方向移动。
        const float lifted = muted + (255.0f - muted) * lift;
        // 转 int 后夹紧到 0~255，防止浮点越界导致打包颜色回绕。
        int result = static_cast<int>(lifted);
        // 下限钳制到 0，防止浮点下溢得到负值。
        if (result < 0) result = 0;
        // 上限钳制到 255，防止浮点上溢导致打包颜色回绕。
        if (result > 255) result = 255;
        // 返回夹紧后的单通道值。
        return result;
    };
    // 重新打包四个通道，alpha 原样保留。
    return IM_COL32(channel(r), channel(g), channel(b), a);
}

/**
 * @brief ImU32 转 ImVec4，供 ImGuiStyle 的浮点颜色数组使用。
 * @param color ABGR 打包颜色。
 * @return 0.0f~1.0f 的 RGBA 浮点颜色。
 * @note 运行时调用 ImGui 转换函数，因此不声明 constexpr。
 */
inline ImVec4 V(ImU32 color) {
    // 使用 ImGui 内置转换，避免手动处理通道顺序和 sRGB 细节。
    return ImGui::ColorConvertU32ToFloat4(color);
}

// 应用全局主题。必须在 StyleColorsDark() 之后、ScaleAllSizes() 之前调用，
// 这样这里设置的尺寸会一并按 DPI 缩放。
inline void ApplyGlobalTheme(ImGuiStyle &style) {
    // 颜色数组别名：ImGui 用 ImGuiCol_* 下标访问，避免每处写 style.Colors。
    ImVec4 *c = style.Colors;
    // 普通文字使用主文字色。
    c[ImGuiCol_Text] = V(kTextPrimary);
    // 禁用文字使用最弱字阶。
    c[ImGuiCol_TextDisabled] = V(kTextTertiary);
    // 顶层窗口底色。
    c[ImGuiCol_WindowBg] = V(kSurface0);
    // 子窗口与卡片背景。
    c[ImGuiCol_ChildBg] = V(kSurface1);
    // 弹出层与下拉框背景。
    c[ImGuiCol_PopupBg] = V(kSurface1);
    // 普通控件/窗口描边。
    c[ImGuiCol_Border] = V(kBorder);
    // 关闭边框阴影，保持纯色扁平风格。
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    // 输入框/框架默认、悬停、激活三种表面。
    c[ImGuiCol_FrameBg] = V(WithAlpha(kSurface2, 200));
    // 输入框悬停：提高 surface2 不透明度到 250。
    c[ImGuiCol_FrameBgHovered] = V(WithAlpha(kSurface2, 250));
    // 输入框激活：直接使用不透明 surface2。
    c[ImGuiCol_FrameBgActive] = V(kSurface2);
    // 标题栏默认、激活、折叠状态。
    c[ImGuiCol_TitleBg] = V(kSurface1);
    // 活动标题栏：使用 surface2 与正文区区分。
    c[ImGuiCol_TitleBgActive] = V(kSurface2);
    // 折叠标题栏：使用 surface1 表示非活动。
    c[ImGuiCol_TitleBgCollapsed] = V(kSurface1);
    // 菜单栏与卡片同色。
    c[ImGuiCol_MenuBarBg] = V(kSurface1);
    // 滚动条轨道半透明，避免抢占视觉注意力。
    c[ImGuiCol_ScrollbarBg] = V(WithAlpha(kSurface0, 180));
    // 滚动条滑块默认、悬停、拖动三种状态。
    c[ImGuiCol_ScrollbarGrab] = V(WithAlpha(kSurface2, 220));
    // 滚动条滑块悬停：使用不透明 surface2。
    c[ImGuiCol_ScrollbarGrabHovered] = V(kSurface2);
    // 滚动条滑块拖动：使用主操作色强调。
    c[ImGuiCol_ScrollbarGrabActive] = V(kAccent);
    // 复选框勾、滑块及其激活态统一使用主操作色。
    c[ImGuiCol_CheckMark] = V(kAccent);
    // 滑块手柄默认使用主操作色。
    c[ImGuiCol_SliderGrab] = V(kAccent);
    // 滑块手柄激活使用主操作色。
    c[ImGuiCol_SliderGrabActive] = V(kAccent);
    // 按钮默认、悬停、按下三种状态。
    c[ImGuiCol_Button] = V(WithAlpha(kSurface2, 140));
    // 按钮悬停：提高 surface2 不透明度到 225。
    c[ImGuiCol_ButtonHovered] = V(WithAlpha(kSurface2, 225));
    // 按钮按下：使用不透明 surface2。
    c[ImGuiCol_ButtonActive] = V(kSurface2);
    // 可选中标题/列表项的默认、悬停、激活状态；激活用主操作色。
    c[ImGuiCol_Header] = V(WithAlpha(kSurface2, 140));
    // 可选项悬停：提高 surface2 不透明度到 220。
    c[ImGuiCol_HeaderHovered] = V(WithAlpha(kSurface2, 220));
    // 可选项激活：使用主操作色强调。
    c[ImGuiCol_HeaderActive] = V(kAccent);
    // 分隔线默认、悬停、激活。
    c[ImGuiCol_Separator] = V(kSeparator);
    // 分隔线悬停：白色 alpha 40。
    c[ImGuiCol_SeparatorHovered] = V(WithAlpha(0xFFFFFFFFu, 40));
    // 分隔线激活：白色 alpha 60。
    c[ImGuiCol_SeparatorActive] = V(WithAlpha(0xFFFFFFFFu, 60));
    // 窗口右下角缩放手柄的三档透明度。
    c[ImGuiCol_ResizeGrip] = V(WithAlpha(0xFFFFFFFFu, 30));
    // 缩放手柄悬停：白色 alpha 60。
    c[ImGuiCol_ResizeGripHovered] = V(WithAlpha(0xFFFFFFFFu, 60));
    // 缩放手柄激活：白色 alpha 90。
    c[ImGuiCol_ResizeGripActive] = V(WithAlpha(0xFFFFFFFFu, 90));
    // 标签页默认与悬停背景。
    c[ImGuiCol_Tab] = V(WithAlpha(kSurface1, 200));
    // 标签页悬停：surface2 半透明。
    c[ImGuiCol_TabHovered] = V(WithAlpha(kSurface2, 235));
    // 1.92 名称（旧名 TabActive 已废弃）：选中标签及其顶部指示线。
    c[ImGuiCol_TabSelected] = V(kSurface2);
    // 选中标签顶部指示线：主操作色半透明。
    c[ImGuiCol_TabSelectedOverline] = V(WithAlpha(kAccent, 200));
    // 旧名 TabUnfocused：未聚焦标签页。
    c[ImGuiCol_TabDimmed] = V(kSurface1);
    // 旧名 TabUnfocusedActive：未聚焦但曾选中的标签及指示线。
    c[ImGuiCol_TabDimmedSelected] = V(WithAlpha(kSurface2, 200));
    // 未聚焦但选中标签顶部指示线：更淡的主操作色。
    c[ImGuiCol_TabDimmedSelectedOverline] = V(WithAlpha(kAccent, 110));
    // 折线图默认使用主操作色，悬停时用警告色强调。
    c[ImGuiCol_PlotLines] = V(kAccent);
    // 折线图悬停：使用警告色强调。
    c[ImGuiCol_PlotLinesHovered] = V(kWarning);
    // 柱状图采用与折线图一致的配色规则。
    c[ImGuiCol_PlotHistogram] = V(kAccent);
    // 柱状图悬停：使用警告色强调。
    c[ImGuiCol_PlotHistogramHovered] = V(kWarning);
    // 表头背景与两级表格边框。
    c[ImGuiCol_TableHeaderBg] = V(kSurface1);
    // 表格强边框：白色 alpha 30。
    c[ImGuiCol_TableBorderStrong] = V(WithAlpha(0xFFFFFFFFu, 30));
    // 表格弱边框：白色 alpha 16。
    c[ImGuiCol_TableBorderLight] = V(WithAlpha(0xFFFFFFFFu, 16));
    // 奇数行透明，让下层背景透出。
    c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    // 偶数行使用微弱的 surface1 叠加，形成隔行可读性。
    c[ImGuiCol_TableRowBgAlt] = V(WithAlpha(kSurface1, 120));
    // 文本选中背景使用半透明主操作色。
    c[ImGuiCol_TextSelectedBg] = V(WithAlpha(kAccent, 90));
    // 文本链接使用蓝方色，与普通正文区分。
    c[ImGuiCol_TextLink] = V(kTeamBlue);
    // 树形控件连接线使用普通边框色。
    c[ImGuiCol_TreeLines] = V(kBorder);
    // 拖放目标高亮背景与边框。
    c[ImGuiCol_DragDropTarget] = V(WithAlpha(kAccent, 160));
    // 拖放目标背景：主操作色低透明度填充。
    c[ImGuiCol_DragDropTargetBg] = V(WithAlpha(kAccent, 40));
    // 未保存标记使用警告色。
    c[ImGuiCol_UnsavedMarker] = V(kWarning);
    // 1.92 名称（旧名 NavHighlight 已废弃）：键盘/手柄导航光标。
    c[ImGuiCol_NavCursor] = V(WithAlpha(kAccent, 160));
    // 窗口导航高亮与背景压暗。
    c[ImGuiCol_NavWindowingHighlight] = V(WithAlpha(0xFFFFFFFFu, 120));
    // 窗口导航遮罩：深蓝黑半透明。
    c[ImGuiCol_NavWindowingDimBg] = ImVec4(0.05f, 0.07f, 0.10f, 0.65f);
    // 模态窗口背后的遮罩，比窗口导航遮罩略深。
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.04f, 0.06f, 0.09f, 0.70f);

    // 顶层窗口与卡片使用 12px 圆角。
    style.WindowRounding = kRadiusCard;
    // 子窗口圆角略小于顶层卡片。
    style.ChildRounding = 10.0f;
    // 输入框、按钮等控件使用 8px 圆角。
    style.FrameRounding = kRadiusControl;
    // 弹出层圆角与子窗口一致。
    style.PopupRounding = 10.0f;
    // 滚动条与滑块手柄沿用控件圆角。
    style.ScrollbarRounding = kRadiusControl;
    // 手柄圆角沿用控件圆角。
    style.GrabRounding = kRadiusControl;
    // 窗口/子窗口/弹出层只保留 0.5px 细边，降低硬边框感。
    style.WindowBorderSize = 0.5f;
    // 子窗口 0.5px 细边。
    style.ChildBorderSize = 0.5f;
    // 弹出层 0.5px 细边。
    style.PopupBorderSize = 0.5f;
    // 输入框和按钮不画边框，靠背景色差区分。
    style.FrameBorderSize = 0.0f;
    // 垂直节奏保持接近 ImGui 默认：开局面板是「固定高度 + 底部固定区让位」的自校准布局，
    // 内边距/行距调大会把后面的分区行挤出内容区（实测会丢掉「性能选择」）。
    // 留白感靠圆角、低对比边框和表面层级营造，不靠放大 padding。
    // 窗口内边距保持紧凑，给固定布局留出足够高度。
    style.WindowPadding = ImVec2(12.0f, 12.0f);
    // 控件内边距：水平 8、垂直 4。
    style.FramePadding = ImVec2(8.0f, 4.0f);
    // 相邻控件间距：水平 8、垂直 4。
    style.ItemSpacing = ImVec2(8.0f, 4.0f);
    // 同一行内控件的间距略小。
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    // 滑块/滚动条手柄的最小尺寸，保证可点按。
    style.GrabMinSize = 10.0f;
}

}  // namespace RoboGo::ui
