// commander_panel_right.cpp：指挥台右栏（敌方阵容 / 镜像建筑 / 指挥指令区）。
//
// 布局：从 Layout.right_x、col_y 开始纵向排列敌方阵容、建筑和指令台；
// 指令台由三段模式页签、当前模式按钮网格和一条回执组成，底部空间足够时显示规则提示。
// 数据流：State 提供敌方血量、建筑、飞镖/空中状态及哨兵指令回执；g_active_tab
// 是唯一跨帧页签 UI 状态；具体指令由 commander_panel_tabs.cpp 经 CommandActions 下发。
// 不变量：敌方建筑使用镜像文字与从右向左血条；MQTT/图传/雷达状态已移至顶栏，
// 本文件的“链路正常”只是既有静态文案，不是对本帧连接状态的独立检测。
#include "commander_panel_internal.hpp"
// DeckButton 未在本文件直接使用，但保留共享控件接口与主题常量。
#include "commander_panel_controls.hpp"
// 布局尺寸和建筑数据投影。
#include "commander_panel_layout.hpp"

// ImGui 光标、InvisibleButton 与绘制接口。
#include "imgui.h"
// WeAreRed：选择敌方前哨的绝对红蓝字段。
#include "app/team_util.hpp"
// HUD 文本辅助。
#include "ui/hud_primitives.hpp"
// Tint：选中页签文字的提亮混合。
#include "ui/theme.hpp"

// std::snprintf：模式角标和回执文本格式化。
#include <cstdio>

namespace RoboGo::panel::detail {

// 己方阵营判断。
using RoboGo::app::team_util::WeAreRed;
// HUD 左对齐文本。
using RoboGo::ui::hud::AddText;
// HUD 右对齐文本。
using RoboGo::ui::hud::AddTextRightAligned;
// HUD 文本尺寸测量。
using RoboGo::ui::hud::TextSize;
// 按 alpha 生成颜色。
using RoboGo::ui::WithAlpha;

// 文件内部辅助绘制函数。
namespace {

/**
 * @brief 绘制“哨兵 / 飞镖 / 空中”三段模式切换控件。
 * @param dl 当前窗口绘制列表。
 * @param p 控件左上角。
 * @param width 控件总宽，三等分。
 * @param h 控件高度。
 * @param c HUD 色板。
 * @param active 当前选中索引 0~2。
 * @param s DPI 缩放。
 * @return 本帧点击的段索引；未点击时返回原 active。
 * @note 每段用 InvisibleButton 接管点击，外观全部自绘；PushID(i) 避免三段 ID 冲突。
 */
int DrawModeTabs(ImDrawList *dl, ImVec2 p, float width, float h,
                 // 参数续行：配色、活动模式与缩放。
                 const Colors &c, int active, float s) {
    // 每段宽度为总宽的三分之一。
    const float w = width / 3.0f;
    // 整个分段控件右下角。
    const ImVec2 q(p.x + width, p.y + h);
    // 整条胶囊的弱填充背景。
    dl->AddRectFilled(p, q, WithAlpha(0xFFFFFFFFu, 4), 8.0f * s);
    // 整条胶囊的细边框。
    dl->AddRect(p, q, kLine, 8.0f * s, 0.5f);
    // result 先保留当前页签，只有点击某段时才改变。
    int result = active;
    // 依次绘制三个段。
    for (int i = 0; i < 3; ++i) {
        // 第 i 段左上角 X 为 p.x+i*w。
        const ImVec2 a(p.x + w * static_cast<float>(i), p.y);
        // 第 i 段右下角 X 为 p.x+(i+1)*w。
        const ImVec2 b(p.x + w * static_cast<float>(i + 1), p.y + h);
        // 当前段是否选中。
        const bool on = (i == active);
        // 当前段主题色。
        const ImU32 accent = kModeThemes[i].accent;
        // 仅选中段绘制高亮底、描边和底部指示线。
        if (on) {
            // 选中段半透明主题底。
            dl->AddRectFilled(a, b, Alpha(accent, 46), 7.0f * s);
            // 选中段主题描边。
            dl->AddRect(a, b, Alpha(accent, 100), 7.0f * s, 0.5f);
            // 底部短指示线，左右各缩进 12*s。
            dl->AddRectFilled(ImVec2(a.x + 12.0f * s, b.y - 3.0f * s),
                              // 参数续行：高亮线位置与颜色。
                              ImVec2(b.x - 12.0f * s, b.y - 1.0f * s), accent, 1.0f * s);
        }
        // 几何标记中心位于段左侧 14*s、垂直居中。
        const ImVec2 mark(a.x + 14.0f * s, p.y + h * 0.5f);
        // 选中时使用主题色，未选中使用低对比白。
        const ImU32 mark_color = on ? accent : WithAlpha(0xFFFFFFFFu, 60);
        // 标记外接半径。
        const float r = 3.5f * s;
        // i==0：哨兵菱形。
        if (i == 0) {
            // 上、右、下、左四个顶点。
            const ImVec2 pts[4] = {
                    // 参数续行：菱形标记顶点续行。
                    ImVec2(mark.x, mark.y - r), ImVec2(mark.x + r, mark.y),
                    // 参数续行：菱形标记顶点续行。
                    ImVec2(mark.x, mark.y + r), ImVec2(mark.x - r, mark.y)};
            // 画实心菱形。
            dl->AddConvexPolyFilled(pts, 4, mark_color);
        // i==1：飞镖三角形。
        } else if (i == 1) {
            // 顶点在上、底边在下。
            dl->AddTriangleFilled(ImVec2(mark.x, mark.y - r),
                                 // 参数续行：标记阴影顶点续行。
                                 ImVec2(mark.x - r, mark.y + r),
                                 // 参数续行：标记阴影顶点续行。
                                 ImVec2(mark.x + r, mark.y + r), mark_color);
        // i==2：空中圆点。
        } else {
            // 画实心圆。
            dl->AddCircleFilled(mark, r, mark_color);
        }
        // 测量中文页签名称以做垂直居中。
        const ImVec2 label_size = TextSize(kModeThemes[i].name, 11);
        // 文本位于几何标记右侧 24*s，Y 按文本高度居中。
        AddText(dl, ImVec2(a.x + 24.0f * s, p.y + (h - label_size.y) * 0.5f),
                // 三元续行：激活时高亮主题色。
                on ? RoboGo::ui::Tint(accent, 0.25f, 0.45f) : c.dim,
                // 参数续行：模式名称与字号。
                kModeThemes[i].name, 11);
        // 每段使用独立 ID 作用域。
        ImGui::PushID(i);
        // 将不可见按钮定位到该段左上角。
        ImGui::SetCursorScreenPos(a);
        // 提交覆盖整段的按钮；点击时把 result 设为当前索引。
        if (ImGui::InvisibleButton("mode_tab", ImVec2(w, h))) result = i;
        // 结束该段 ID 作用域。
        ImGui::PopID();
    }
    // 返回本帧选择结果，供调用方写回 g_active_tab。
    return result;
}

/**
 * @brief 绘制指挥指令区：标题、模式页签、当前页内容和回执。
 * @param state 飞镖/空中/哨兵回执等状态。
 * @param dl 当前窗口绘制列表。
 * @param p 指令区左上角。
 * @param width 指令区宽度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 当前模式由 g_active_tab 决定；按钮网格固定按四行预留高度。
 */
void DrawCommandDeck(const State &state, ImDrawList *dl, ImVec2 p, float width,
                     // 参数续行：配色与缩放。
                     const Colors &c, float s) {
    // 当前模式主题；g_active_tab 约定为 0~2。
    const ModeTheme &theme = kModeThemes[g_active_tab];
    // 左侧分区标题。
    SectionLabel(dl, p, width, c, "指挥指令", nullptr);
    // 右上角模式短码和中文名缓冲区。
    char mode_hint[64];
    // 生成“SENTRY · 哨兵”等文本。
    std::snprintf(mode_hint, sizeof(mode_hint), "%s · %s", theme.code, theme.name);
    // 模式文本右对齐，并使用当前主题强调色。
    AddTextRightAligned(dl, p.x + width, p.y + 1.0f, Alpha(theme.accent, 220), mode_hint, 10.5f);
    // y 从标题下方开始。
    float y = p.y + kSectH * s;

    // 绘制三段页签，并将本帧点击结果写回共享状态。
    g_active_tab = DrawModeTabs(dl, ImVec2(p.x, y), width, 25.0f * s, c, g_active_tab, s);
    // 页签高度 25*s，下方再留 9*s。
    y += 25.0f * s + 9.0f * s;

    // 在网格上方画当前模式色带，Y 位于 y-5*s 到 y-3*s。
    dl->AddRectFilled(ImVec2(p.x, y - 5.0f * s), ImVec2(p.x + width, y - 3.0f * s),
                      // 参数续行：主题强调线与线宽。
                      Alpha(theme.accent, 130), 1.0f * s);

    // 各页签网格均从当前 y 开始。
    const ImVec2 grid_origin(p.x, y);
    // 0：哨兵指令。
    if (g_active_tab == 0) DrawSentryTab(dl, grid_origin, width, c, s);
    // 1：飞镖选靶、闸门和发射。
    else if (g_active_tab == 1) DrawDartTab(state, dl, grid_origin, width, c, s);
    // 2 或其他值：空中监视（共享状态正常只会是 0~2）。
    else DrawAirTab(state, dl, grid_origin, width, c, s);
    // 为四行网格预留高度：每行 29*s、行间距 6*s；后续回执定位不依赖实际按钮数量。
    y += (29.0f + 6.0f) * 4.0f * s;

    // 回执卡片左上角。
    const ImVec2 rp(p.x, y);
    // 回执卡片右下角，高度 34*s。
    const ImVec2 rq(p.x + width, y + 34.0f * s);
    // 画回执底板。
    Card(dl, rp, rq, c, 9.0f * s, WithAlpha(0xFFFFFFFFu, 7));
    // 左侧 3*s 宽主题色标，标识当前指令模式。
    dl->AddRectFilled(ImVec2(rp.x + 2.0f * s, rp.y + 7.0f * s),
                      // 参数续行：提示文本标记位置与颜色。
                      ImVec2(rp.x + 5.0f * s, rq.y - 7.0f * s), Alpha(theme.accent, 170), 1.5f * s);
    // 回执文本缓冲区。
    char receipt[96];
    // 仅根据 sentry_ctrl_result 显示“上一条指令”；其他模式没有独立回执分支。
    if (state.sentry_ctrl_result.has_value()) {
        // 显示指令 ID 和结果码原始数值，不猜测结果码含义。
        std::snprintf(receipt, sizeof(receipt), "上一条指令 #%u · 结果 %u",
                      // 参数续行：哨兵控制结果编号。
                      state.sentry_ctrl_result->command_id(), state.sentry_ctrl_result->result_code());
    // 未收到哨兵回执时显示暂无。
    } else {
        // 无指令回执时显示占位文本。
        std::snprintf(receipt, sizeof(receipt), "暂无指令回执");
    }
    // 回执正文位于色标右侧。
    AddText(dl, ImVec2(rp.x + 14.0f * s, rp.y + 10.0f * s), c.text2, receipt, 10.5f);
    // 右侧“链路正常”为既有静态提示，并未在此读取 MQTT 连接状态。
    AddTextRightAligned(dl, rq.x - 12.0f * s, rp.y + 10.0f * s, c.dim, "链路正常", 10.5f);
}

}  // namespace

/**
 * @brief 总装右栏并定位底部规则提示。
 * @param state 比赛状态和指令回执。
 * @param layout 三栏布局。
 * @param dl 绘制列表。
 * @param c HUD 色板。
 * @param ours 我方颜色，用于敌方建筑中“我方临时控制”的映射。
 * @param theirs 敌方颜色。
 * @param s DPI 缩放。
 */
void DrawRightColumn(const State &state, const Layout &layout, ImDrawList *dl,
                     // 参数续行：配色、双方颜色与缩放。
                     const Colors &c, const ImU32 ours, const ImU32 theirs, const float s) {
    // 右栏起点。
    const ImVec2 base = At(layout, layout.right_x, layout.col_y);
    // 右栏宽度。
    const float w = layout.right_w;
    // y 为相对 base.y 的内容偏移。
    float y = 0.0f;

    // 敌方阵容：ally=false，队色使用 theirs。
    DrawRoster(state, dl, ImVec2(base.x, base.y + y), w, false, c, theirs, s);
    // 阵容占用高度与左栏一致。
    y += (kSectH + kUnitH * 2.0f + kUnitGap + kBlockGap) * s;

    // 敌方建筑使用 EnemyBuildings 的相对敌方血量和相反红蓝前哨字段。
    const float next = DrawBuildings(dl, ImVec2(base.x, base.y + y), w,
                                     // 参数续行：敌方建筑信息。
                                     EnemyBuildings(state, WeAreRed(state), ours, theirs),
                                     // 参数续行：建筑绘制参数。
                                     c, theirs, true, s);
    // 绝对返回 Y 转相对偏移，再加一个块间距。
    y = next - base.y + kBlockGap * s;

    // 指令页签是右栏主要操作区；连接状态已并入顶栏。
    DrawCommandDeck(state, dl, ImVec2(base.x, base.y + y), w, c, s);
    // 按标题、页签、四行网格和回执高度推进 y，用于判断底部提示是否有空间。
    y += (kSectH + 25.0f + 9.0f + (29.0f + 6.0f) * 4.0f + 34.0f + 12.0f) * s;

    // 底部规则提示固定靠近列底，三行短句避免窄栏裁切。
    const float note_top = base.y + layout.col_h - 46.0f * s;
    // 只有提示顶部仍在指令内容下方至少 40*s 时才绘制，空间不足整体省略。
    if (note_top > base.y + y + 40.0f * s) {
        // 第一条规则。
        AddText(dl, ImVec2(base.x, note_top), c.dim, "命中固定目标不扣群体血；", 10.0f);
        // 第二条规则。
        AddText(dl, ImVec2(base.x, note_top + 14.0f * s), c.dim, "4 发全中触发对方护甲展开。", 10.0f);
        // 第三条：空中系统仅监视。
        AddText(dl, ImVec2(base.x, note_top + 28.0f * s), c.dim, "空中系统全自动，仅监视。", 10.0f);
    }
}

}  // namespace RoboGo::panel::detail
