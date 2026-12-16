// 面板布局与通用 ImGui 样式/子窗口工具：供各功能面板复用统一的标题、按钮样式与一行多面板布局。
#pragma once

// 预编译头，集中提供 ImGui/标准库依赖
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]

// 面板工具统一放在 RoboGo::panel 命名空间
namespace RoboGo::panel {

// 按钮层级：一屏只保留一个 Primary（实心主操作），其余为 Secondary（幽灵按钮）。
// Selected 用于队伍/机器人选中态（保留红蓝色相但降饱和），Danger 仅用于退出登录等破坏性操作。
enum class ButtonVariant {
    Secondary,  // 次级操作：半透明中性背景，弱视觉权重
    Selected,   // 队伍/机器人等选中态：保留传入色相并降饱和
    Primary,    // 主操作：实心强调色，一屏原则上只出现一个
    Danger,     // 破坏性操作：低饱和红色警示
};

// 按钮配色与尺寸样式：常态/悬停/按下三色 + 内边距 + 圆角 + 层级。
struct ButtonStyle {
    // 常态背景色
    ImVec4 button_color;
    // 鼠标悬停时的背景色
    ImVec4 hovered_color;
    // 鼠标按下时的背景色
    ImVec4 active_color;
    // 按钮内边距（横向、纵向）
    ImVec2 padding = ImVec2(12.0f, 8.0f);
    // 按钮圆角半径（统一主题下由 kRadiusControl 接管）
    float rounding = 6.0f;
    // 层级；带默认值，旧常量的聚合初始化无需改动
    ButtonVariant variant = ButtonVariant::Secondary;
};

// 一行中一个子面板的单元：是否可见 + 渲染回调（接收分配到的宽度）。
struct PanelRowItem {
    // 是否参与排版：false 时该子面板不占宽度
    bool visible = false;
    // 渲染回调，参数为分配到的宽度
    std::function<void(float)> render;
};

// RAII 风格的 ImGui 样式栈管理：析构时按计数统一 Pop，避免遗漏。
class ScopedStyle {
// 公有接口：外部通过这些方法压栈
public:
    // 默认构造：计数为 0，不压入任何样式
    ScopedStyle() = default;
    // 禁止拷贝：计数与 ImGui 样式栈一一对应，拷贝会导致重复 Pop
    ScopedStyle(const ScopedStyle &) = delete;
    // 禁止拷贝赋值，原因同上
    ScopedStyle &operator=(const ScopedStyle &) = delete;
    // 移动构造：转移计数并把源对象清零，保证只会 Pop 一次
    ScopedStyle(ScopedStyle &&other) noexcept;
    // 移动赋值：先弹出自身已压样式，再接管对方计数
    ScopedStyle &operator=(ScopedStyle &&other) noexcept;
    // 析构：按计数自动 Pop，提前 return 也不会泄漏样式栈
    ~ScopedStyle();

    /**
     * @brief 压入一个颜色样式（如 ImGuiCol_Text / ImGuiCol_Border），并累加颜色计数。参数 index：ImGui 颜色枚举项；color：要覆盖的 RGBA
     *        颜色。
     */
    void PushColor(ImGuiCol index, const ImVec4 &color);
    /**
     * @brief 压入一个标量样式变量（如圆角、边框宽度），并累加变量计数。参数 index：ImGui 样式枚举项；value：目标数值。
     */
    void PushVar(ImGuiStyleVar index, float value);
    /**
     * @brief 压入一个二维样式变量（如内边距 ImVec2），并累加变量计数。参数 index：ImGui 样式枚举项；value：目标二维数值。
     */
    void PushVar(ImGuiStyleVar index, const ImVec2 &value);

// 私有实现细节
private:
    /**
     * @brief 按记录的计数把已压入的样式全部弹出并清零计数（析构与移动赋值时调用），防止样式栈泄漏。
     */
    void Reset();

    // 已压入的颜色数量，析构时按此计数 Pop
    int color_count_ = 0;
    // 已压入的样式变量数量，析构时按此计数 Pop
    int var_count_ = 0;
};

// RAII 风格的子窗口：构造 BeginChild，析构 EndChild。
class ScopedChildWindow {
// 公有接口
public:
    // 构造即 BeginChild：border 控制边框，flags 透传给 ImGui
    ScopedChildWindow(const char *name, const ImVec2 &size, bool border = false, ImGuiWindowFlags flags = 0);
    // 禁止拷贝：子窗口必须严格配对 Begin/End
    ScopedChildWindow(const ScopedChildWindow &) = delete;
    // 禁止拷贝赋值，原因同上
    ScopedChildWindow &operator=(const ScopedChildWindow &) = delete;
    // 析构即 EndChild，保证与构造配对
    ~ScopedChildWindow();
};

// 带标题的命名子面板：构造时先开启子窗口（成员 child_ 先于函数体构造），再在窗口内画彩色标题。
class ScopedTitledPanel {
// 公有接口
public:
    // 参数：panel_id 子窗口标识；panel_width 面板宽度；title 标题；color 标题颜色
    ScopedTitledPanel(const char *panel_id, float panel_width, const char *title, const ImVec4 &color);

// 私有成员
private:
    // 底层子窗口，生命周期与本节面板绑定（构造 BeginChild、析构 EndChild）
    ScopedChildWindow child_;
};

// 构造仅修改文字颜色的 ScopedStyle。
ScopedStyle MakeTextColorStyle(const ImVec4 &color);
// 构造输入框（FrameBg 等）样式。
ScopedStyle MakeInputStyle();
// 按 ButtonStyle 构造按钮样式（三色 + 内边距 + 圆角）。
ScopedStyle MakeButtonStyle(const ButtonStyle &button_style);
// 构造鼠标灵敏度滑块样式。
ScopedStyle MakeMouseSensitivitySliderStyle();
// 构造窗口背景/圆角/内边距样式。
ScopedStyle MakeWindowStyle(const ImVec4 &background_color, float rounding, const ImVec2 &padding);

// 绘制一段带颜色的面板标题（文字 + 分隔线 + 间距）。
// title 为以空字符结尾的标题文本；color 是调用方的语义色，内部会统一柔化降饱和。
void DrawPanelTitle(const char *title, const ImVec4 &color);

// 把若干可见子面板横向排成一行，并均分宽度（隐藏不可见项）。name 为子窗口标识，frame_row_count 控制行高。
void ShowPanelRow(const char *name, float frame_row_count, std::initializer_list<PanelRowItem> panels);

// 估算一行（含 frame_row_count 个「行高+行间距」再加上一条分隔线）的像素高度。
// 供 ShowPanelRow 等需要把"N 行内容塞进一个固定高子窗口"时使用，避免各处手算 GetFrameHeightWithSpacing 造成偏差。
float EstimateRowHeight(float frame_row_count);

// 取单行「行高+行间距」的像素高度（ImGui 当前字号/缩放下的标准控件行高）。
float EstimateLineHeight();

}  // namespace RoboGo::panel
