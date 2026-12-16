// crosshair.cpp：准星 + 单圈枪管热量环。
//
// 画四段式十字准星、一圈固定白色底环，以及唯一一条从 12 点逆时针增长的枪管热量弧；
// 环下方显示「当前热量 / 上限」，超热量时额外显示 OVERHEAT。
// 数据流：只读 State::robot_dynamic_status.current_heat（10Hz 推送）与
// robot_static_status.max_heat；两者任一缺失即按「无数据」显示 `-- / --`。
// 设计要点：
// · 热量按 1/2、3/4、满上限分档换色（淡青白 → 淡黄 → 红 → 亮红），与官方说明一致；
// · g_shown_heat 是文件内静态平滑值：每帧按 dt*8 向目标比例靠拢，避免 10Hz 数据
// 直接驱动弧长造成肉眼可见的跳动；dt 被 clamp 到 0.1s，防止切窗口回来时猛跳；
// · 弧用 72 段折线近似（kArcSegments），AddPolyline 走 ImGui 1.92.8 的新签名
// (col, thickness, flags)，旧签名参数顺序已废弃；
// · 数值颜色与弧颜色解耦：只在 ≥3/4 或超热量时提高对比度，常态保持低干扰。
// 依赖：ImGui（imgui_internal.h 提供 GetScale）、ui/hud_primitives.hpp（居中文字）、ui/theme.hpp。
// 注意：本文件只读 State，不发送任何上行指令；窗口带 NoBackground/NoDecoration，
// 绘制坐标取窗口中心而非视口中心，由主窗口负责把该窗口摆到屏幕中央。
// 2027-11-06 按 DJI 官方《RoboMaster 青少年对抗赛 选手端界面说明》重做热量环；
// 2027-11-08 按要求收敛成「一圈」：只保留枪管热量，从 12 点逆时针增长，
// 按 1/2、3/4 上限分档换色，超热量整圈变红。
// 内层血量环、中层缓冲环、棕色余辉、血量火花线、事件涟漪全部移除。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
// [/pch-split]
#include "crosshair.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"
namespace {

using RoboGo::ui::hud::AddTextCenteredIn;  // 复用指定横向区间内居中绘制文本的 HUD 原语。

constexpr float kHeatRingRadius = 76.0f;  // 热量环基础半径 76px，实际绘制时乘 DPI 缩放。
constexpr int kArcSegments = 72;  // 底环和热量弧均用 72 段折线近似圆周。
constexpr float kPi = 3.14159265358979323846f;  // 圆周率常量，用于把比例换算成弧度。

// 平滑后的热量比例：协议按 10Hz 推送，直接画会让弧长一跳一跳。
float g_shown_heat = 0.0f;

// 一次热量读取的只读快照：当前值、上限、以及「数据是否可信」。
// valid 由 maximum>0 推出，避免把「尚未收到 RobotStaticStatus」误判成超热量。
struct HeatReading {
    float current = 0.0f;  // 当前枪管热量，直接取协议浮点值。
    uint32_t maximum = 0;  // 枪管热量上限，取自机器人静态状态。
    bool valid = false;  // 数据是否完整且上限大于 0；无效时不计算比例。
};

/**
 * @brief 从 State 读当前枪管热量与上限。
 * @note 思路：dynamic / static 两个 optional 任一缺失都返回 valid=false，调用方据此显示 `-- / --`，不对 0 上限做除法。
 * @return HeatReading 值类型。
 */
HeatReading ReadHeat(const State &state) {
    HeatReading reading;  // 先构造无效快照，valid 保持 false。
    if (!state.robot_dynamic_status.has_value() || !state.robot_static_status.has_value()) {  // 动态热量或静态上限任一未收到，都不能生成可信比例。
        return reading;  // 提前返回默认快照，调用方显示占位符。
    }
    reading.current = state.robot_dynamic_status->current_heat();  // 读取最近一次 10Hz 动态状态中的当前热量。
    reading.maximum = state.robot_static_status->max_heat();  // 读取静态配置中的最大热量。
    reading.valid = reading.maximum > 0;  // 只有上限为正才允许除法和超热判断。
    return reading;  // 返回当前值、上限和有效性的只读快照。
}

// 官方分档配色：正常淡青白 → 1/2 上限淡黄 → 3/4 上限红 → 超热量整圈红。
// 思路：四档边界为 0.5 / 0.75 / 1.0，分别对应官方说明中的 1/2、3/4 上限与超热量；
//       超热量单独用更亮的红，让操作手一眼能区分「接近上限」与「已经超了」。
ImU32 HeatColor(float ratio) {
    if (ratio >= 1.0f) return IM_COL32(255, 96, 84, 255);  // 达到或超过上限：使用最亮红色表示超热量。
    if (ratio >= 0.75f) return IM_COL32(245, 96, 84, 245);  // 达到 3/4 上限但未满：使用红色预警。
    if (ratio >= 0.5f) return IM_COL32(240, 226, 140, 245);  // 达到 1/2 上限但低于 3/4：使用淡黄色提醒。
    return IM_COL32(186, 222, 242, 235);  // 低于 1/2：使用常态淡青白色。
}

}  // namespace

/**
 * @brief 在屏幕中心绘制十字准星 + 单圈热量环 + 热量数值。
 * @param state 只读全局状态。
 * @note 思路：窗口中心取 ImGui 的窗口矩形中心；热量目标值经 g_shown_heat 平滑后驱动弧长，弧从 12 点(-π/2)逆时针延展，用 72 段折线近似整圈；底环恒显，
 *        保证无数据时控件位置仍可见。数值行与 OVERHEAT 文案用居中绘制，不随弧长变化。
 * @note 注意：不发送任何上行指令；ImGui::PushFont/PopFont 只在 hud 原语内部成对出现。
 */
void ShowCrosshair(const State &state) {
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration  // 准星窗口禁止导航、装饰、移动、背景和布局保存，但保留输入属性。
                                          | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground  // 不创建系统标题栏或装饰。
                                          | ImGuiWindowFlags_NoSavedSettings;  // 无背景且不保存窗口位置到 imgui.ini。
    if (!ImGui::Begin("CrosshairWindow", nullptr, window_flags)) {  // Begin 失败时不获取窗口绘制资源。
        ImGui::End();  // 失败路径也必须 End，保持 ImGui 窗口栈平衡。
        return;  // 提前结束本帧准星绘制。
    }

    ImDrawList *draw_list = ImGui::GetWindowDrawList();  // 获取窗口自己的绘制列表；窗口位置由主窗口布局控制。
    const ImVec2 window_pos = ImGui::GetWindowPos();  // 窗口左上角坐标。
    const ImVec2 window_size = ImGui::GetWindowSize();  // 窗口宽高。
    const ImVec2 center(window_pos.x + window_size.x * 0.5f, window_pos.y + window_size.y * 0.5f);  // 以窗口矩形中心作为准星和圆环中心，而非直接取视口中心。
    const float s = ImGui::GetScale();  // 读取当前 DPI 缩放。
    const float radius = kHeatRingRadius * s;  // 计算缩放后的环半径。

    // 热量比例平滑：每帧向目标值靠拢，避免 10Hz 数据造成弧长抖动。
    const HeatReading heat = ReadHeat(state);
    const float heat_target = heat.valid  // 有效数据才计算目标热量比例。
                                      ? std::clamp(heat.current / static_cast<float>(heat.maximum), 0.0f, 1.0f)  // 当前热量除以上限，并钳到 0~1；超过上限的部分由 overheat 单独提示。
                                      : 0.0f;  // 无数据时目标为 0，但底环和占位文字仍显示。
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);  // 帧间隔限制在 0~0.1s，防止切回窗口后的大 dt 造成平滑跳变。
    g_shown_heat += (heat_target - g_shown_heat) * std::min(1.0f, dt * 8.0f);  // 指数趋近目标：每帧最多按 dt*8 的比例追赶，系数限制为 1。

    // 四段式十字准星（中心留空，位于环内）。
    const float arm = 10.0f * s;
    const float gap = 3.0f * s;  // 准星每段从中心向外的长度为 10px。
    const ImU32 cross_color = IM_COL32(225, 235, 248, 235);  // 准星中心留空半径为 3px。
    draw_list->AddLine(ImVec2(center.x - arm, center.y), ImVec2(center.x - gap, center.y), cross_color, 1.0f);  // 左侧线段：从 -arm 到 -gap。
    draw_list->AddLine(ImVec2(center.x + gap, center.y), ImVec2(center.x + arm, center.y), cross_color, 1.0f);  // 右侧线段：从 +gap 到 +arm。
    draw_list->AddLine(ImVec2(center.x, center.y - arm), ImVec2(center.x, center.y - gap), cross_color, 1.0f);  // 上方线段：y 从 -arm 到 -gap。
    draw_list->AddLine(ImVec2(center.x, center.y + gap), ImVec2(center.x, center.y + arm), cross_color, 1.0f);  // 下方线段：y 从 +gap 到 +arm。

    // 固定的白色底环：不随数据变化，数据缺失时也能看到控件位置。
    draw_list->AddCircle(center, radius, IM_COL32(255, 255, 255, 30), kArcSegments, 7.0f * s);

    // 12 点小刻度：标定弧的起点，也提示逆时针方向。
    draw_list->AddLine(ImVec2(center.x, center.y - radius - 9.0f * s),
                       ImVec2(center.x, center.y - radius - 3.0f * s),  // 刻度从环外 9px 画到环外 3px，与 12 点起点对齐。
                       IM_COL32(238, 242, 247, 110), 1.2f * s);  // 使用低透明白色和 1.2px 缩放线宽。

    // 全环唯一一条热量弧：从 12 点逆时针延展。
    if (g_shown_heat > 0.002f) {
        const float top = -kPi * 0.5f;  // 只在平滑热量比例大于极小阈值时画弧，避免 0 附近产生不可见图元和多余顶点。
        ImVec2 points[kArcSegments + 1];  // 12 点对应 -π/2 弧度。
        for (int i = 0; i <= kArcSegments; ++i) {  // 顶点数组包含首尾共 kArcSegments+1 个点。
            const float step = static_cast<float>(i) / static_cast<float>(kArcSegments);  // 逐段生成 0~kArcSegments 的顶点。
            const float angle = top - g_shown_heat * 2.0f * kPi * (1.0f - step);  // step 是当前顶点在整段弧中的归一化位置。
            points[i] = ImVec2(center.x + std::cos(angle) * radius,  // 从 12 点逆时针计算角度；(1-step) 使 i=0 位于弧末端、i=kArcSegments 回到起点。
                               center.y + std::sin(angle) * radius);  // 用余弦计算顶点 x，并用半径缩放。
        }  // 用正弦计算顶点 y；屏幕坐标 y 向下，因此角度减小对应逆时针。
        // ImGui 1.92.8 起签名是 (col, thickness, flags)，旧的 (col, flags, thickness) 已废弃。
        draw_list->AddPolyline(points, kArcSegments + 1, HeatColor(g_shown_heat),
                               7.0f * s, ImDrawFlags_None);  // 以 7px 缩放线宽和无额外标志绘制连续折线。
    }

    // 环下方数值行：常态淡灰，超过 3/4 上限或超热量时才提高对比度。
    char value_text[48];
    if (heat.valid) {  // 有效数据显示实际当前热量和上限。
        std::snprintf(value_text, sizeof(value_text), "热量 %.0f / %u", heat.current, heat.maximum);  // 当前值保留 0 位小数，上限按无符号整数显示。
    } else {  // 数据缺失或上限无效时显示双横线。
        std::snprintf(value_text, sizeof(value_text), "热量 -- / --");  // 占位文案明确两个字段均不可用。
    }
    const bool overheat = heat.valid && heat.current >= static_cast<float>(heat.maximum);  // 超热依据原始当前值是否达到上限，而不是平滑后的显示比例。
    const ImU32 value_color = overheat ? IM_COL32(255, 120, 108, 255)  // 超热时数值使用亮红色。
                                       : (g_shown_heat >= 0.75f ? IM_COL32(245, 150, 110, 255)  // 未超热但平滑比例达到 3/4 时使用橙色预警。
                                                                : RoboGo::ui::kTextTertiary);  // 其余情况使用低干扰三级文字色。
    const float label_y = center.y + radius + 10.0f * s;  // 数值行位于环底下方 10px。
    AddTextCenteredIn(draw_list, center.x - 90.0f * s, center.x + 90.0f * s, label_y,  // 在中心左右各 90px 的区间内居中绘制，避免数值长度改变位置。
                      value_color, value_text, 11);  // 以 11px 字号绘制热量文本。

    if (overheat) {  // 仅在原始数据达到或超过上限时显示 OVERHEAT。
        AddTextCenteredIn(draw_list, center.x - 70.0f * s, center.x + 70.0f * s,  // 在中心左右各 70px 内居中，纵向位于中心下方半径的 45%。
                          center.y + radius * 0.45f, IM_COL32(255, 120, 108, 255),  // 使用与超热一致的亮红色。
                          "OVERHEAT", 10);  // 以 10px 字号绘制固定英文提示。
    }

    ImGui::End();  // 结束准星窗口，与 Begin 配对。
}
