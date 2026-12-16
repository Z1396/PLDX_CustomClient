// commander_panel_controls.hpp：指挥台共享的按钮原语、模式主题和跨模块页签状态。
//
// 布局：SoftBadge 按文本宽度生成软徽标；DeckButton 使用屏幕绝对矩形；
// GridButton 把列/行/跨度换算成矩形后复用 DeckButton。
// 数据流：kModeThemes 是只读主题表，g_active_tab 是唯一的进程内 UI 页签状态；
// 点击是否产生协议指令由各页签传入的 on_click 决定，本模块不直接发布 MQTT。
// 不变量：g_active_tab 只取 0~2 并与 kModeThemes 下标对应；DPI 由调用方缩放，
// 禁用按钮不产生点击，但仍可在悬停时显示原因。
#pragma once

// 预编译头提供标准库与项目常用基础类型。
#include <pch.hpp>
// ImDrawList/ImVec2：立即模式绘制与矩形坐标。
#include "imgui.h"
// Colors：HUD 统一色板。
#include "ui/hud_primitives.hpp"

namespace RoboGo::panel::detail {

// 引入 HUD 颜色类型，供本命名空间内的控件接口直接使用。
using RoboGo::ui::hud::Colors;

// 控件默认描边色：白色、alpha 12/255，所有“细线”共用。
inline constexpr ImU32 kLine = RoboGo::ui::WithAlpha(0xFFFFFFFFU, 12);
// 哨兵页主色（紫）：同时作为 TabOn / Primary 的默认强调色。
inline constexpr ImU32 kPurple = IM_COL32(160, 143, 214, 255);

// 页签主题：name 为中文页签名，code 为英文短码（用于角标），accent 为该页强调色。
struct ModeTheme {
    // 面向操作手的中文页签名称。
    const char *name;
    // 顶栏/回执使用的英文模式短码，不参与协议。
    const char *code;
    // 当前模式的按钮、标记和色带强调色。
    ImU32 accent;
};

// 三套模式主题，下标与 g_active_tab 一一对应：0 哨兵 / 1 飞镖 / 2 空中。
inline constexpr ModeTheme kModeThemes[3] = {
        // 哨兵：紫色主题。
        {"哨兵", "SENTRY", kPurple},
        // 飞镖：青色主题。
        {"飞镖", "DART", IM_COL32(112, 190, 214, 255)},
        // 空中：绿色主题。
        {"空中", "AIR", IM_COL32(146, 202, 160, 255)},
};

// 0 哨兵 / 1 飞镖 / 2 空中
// 跨子模块共享的当前页签，取值 0~2 并直接索引 kModeThemes；只在页签切换处写入。
inline int g_active_tab = 0;

// 按钮语义：Ghost=默认弱化、Primary=主操作、Danger=破坏性或需谨慎操作、
// TabOn/TabOff=页签选中/未选中（只影响配色，不影响布局）。
enum class ButtonKind { Ghost, Primary, Danger, TabOn, TabOff };

/**
 * @brief 覆盖颜色 alpha 通道（0~255），保留 RGB。
 * @param color 原 ImU32 颜色。
 * @param alpha 新的透明度，调用方负责传入合法范围。
 * @return 替换 alpha 后的颜色。
 */
ImU32 Alpha(ImU32 color, int alpha);

/**
 * @brief ImU32 颜色转 ImGui 的 0~1 浮点 RGBA。
 * @param color 输入的 32 位打包颜色。
 * @return 可用于 PushStyleColor 的 ImVec4。
 */
ImVec4 Col(ImU32 color);

/**
 * @brief 在指定位置画软徽标。
 * @param dl 当前窗口的绘制列表。
 * @param p 徽标左上角屏幕坐标。
 * @param text 徽标文本。
 * @param color 徽标强调色，背景、描边和文字分别派生透明度。
 * @param s DPI 缩放。
 * @return 徽标实际宽度（像素），便于后续横向排列。
 */
float SoftBadge(ImDrawList *dl, ImVec2 p, const char *text, ImU32 color, float s);

/**
 * @brief 按绝对矩形绘制通用按钮。
 * @param label ImGui 按钮文本/标识。
 * @param p 左上角屏幕坐标。
 * @param size 按钮宽高（像素，已缩放）。
 * @param kind 决定默认、悬停、按下等配色。
 * @param enabled false 时禁用点击，但仍允许悬停查看 tooltip。
 * @param tooltip 可选提示；nullptr 表示不显示。
 * @param accent 非 0 时覆盖部分 kind 的强调色。
 * @return 本帧是否被点击；禁用时不会返回 true。
 * @note 颜色和样式在函数内成对压栈/出栈，不污染后续 ImGui 控件。
 */
bool DeckButton(const char *label, ImVec2 p, ImVec2 size, ButtonKind kind, bool enabled = true,
                // 参数续行：提示文本与强调色。
                const char *tooltip = nullptr, ImU32 accent = 0);

/**
 * @brief 按行列网格放置按钮，并在点击时执行回调。
 * @param label 按钮文本。
 * @param origin 网格左上角屏幕坐标。
 * @param width 网格总宽度。
 * @param row_h 单行高度。
 * @param gap 行与列的间距。
 * @param columns 总列数，用于计算单元格宽度。
 * @param row 目标行，从 0 开始。
 * @param col 目标列，从 0 开始。
 * @param col_span 横向跨越的列数，必须与网格布局匹配。
 * @param kind 按钮视觉语义。
 * @param enabled 是否允许点击。
 * @param tooltip 禁用原因或操作说明，可为 nullptr。
 * @param on_click 仅在本帧点击时执行的回调；具体指令由调用方决定。
 * @note 强调色取当前页签 kModeThemes[g_active_tab].accent。
 */
void GridButton(const char *label, ImVec2 origin, float width, float row_h, float gap,
                // 参数续行：列行号与跨列。
                int columns, int row, int col, int col_span, ButtonKind kind, bool enabled,
                // 参数续行：提示文本与点击回调。
                const char *tooltip, const std::function<void()> &on_click);

}  // namespace RoboGo::panel::detail
