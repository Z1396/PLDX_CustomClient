// commander_panel_left.cpp：指挥台左栏（我方阵容 / 建筑 / 资源与机制 / 现场画面）。
//
// 纵向堆叠的 ImDrawList 立即模式绘制，栏宽与栏高由 Layout 决定，Y 坐标逐块累加；
// 数据全部来自 State 快照（单位血量、GlobalUnitStatus、GlobalLogisticsStatus、图传纹理），只读不写。
// 调用时机：指挥台主绘制函数每帧在 UI 线程调用一次。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"
#include "commander_panel_layout.hpp"

#include "imgui.h"
// WeAreRed
#include "app/team_util.hpp"
#include "ui/hud_primitives.hpp"
// 图传 180° 方向修正（UV 翻转）
#include "ui/video_uv.hpp"

#include <algorithm>
#include <cstdio>

namespace RoboGo::panel::detail {

using RoboGo::app::team_util::WeAreRed;
using RoboGo::ui::hud::AddText;
using RoboGo::ui::hud::AddTextCenteredIn;
using RoboGo::ui::hud::TextSize;
using RoboGo::ui::WithAlpha;

namespace {

/**
 * @brief 画「经济 / 科技 / 加密」与堡垒、能量机关两行摘要。
 * @param p 区块左上角屏幕坐标；width 为栏宽（与上一区块对齐），s 为 DPI 缩放。
 * @note 这是建筑区块的延续：不再单独起「资源与机制」标题，避免左栏出现过多分区标题。
 * @note 思路：全部字段先判 has_value()；mechanism_id 1/2 分别代表己方/对方堡垒被占，只取文案不展开倒计时（由中栏「关键机制」负责显示具体时间）。
 * @note 能量机关只区分「已同步/未激活」两种文案，环数等细节在中栏「关键机制」里显示。
 */
void DrawResources(const State &state, ImDrawList *dl, ImVec2 p, float width,
                   const Colors &c, float s) {
    // width 仅用于与上方建筑区块对齐，绘制本身按文本自适应
    (void) width;
    const uint32_t gold = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->remaining_economy() : 0;
    const uint32_t tech = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->tech_level() : 0;
    const uint32_t encryption = state.global_logistics_status.has_value()
                                        ? state.global_logistics_status->encryption_level() : 0;
    char line1[96];
    std::snprintf(line1, sizeof(line1), "%u 经济   %u 科技   %u 加密", gold, tech, encryption);
    AddText(dl, ImVec2(p.x, p.y + 3.0f * s), c.text2, line1, 11.5f);

    const char *fort = "无占领计时";
    if (state.global_special_mechanism.has_value()) {
        const auto &mechanism = *state.global_special_mechanism;
        for (int i = 0; i < mechanism.mechanism_id_size(); ++i) {
            const uint32_t id = mechanism.mechanism_id(i);
            const int32_t seconds = i < mechanism.mechanism_time_sec_size() ? mechanism.mechanism_time_sec(i) : 0;
            if (id == 1 || id == 2) {
                fort = id == 1 ? "己方堡垒被占" : "对方堡垒被占";
                (void) seconds;
            }
        }
    } else {
        fort = "等待数据";
    }
    char line2[96];
    std::snprintf(line2, sizeof(line2), "堡垒 %s   能量机关 %s", fort,
                  state.rune_status_sync.has_value() ? "已同步" : "未激活");
    AddText(dl, ImVec2(p.x, p.y + (kKvH + 3.0f) * s), c.dim, line2, 11);
}

/**
 * @brief 现场画面预览：有图传时等比居中裁切贴纹理，无信号时画深色底 + 取景环 + 四角框。
 * @param texture/texture_size 图传纹理与其像素尺寸；任一无效即按无信号处理。
 * @param ready 由 IsVideoDisplayReady 判定的「纹理有效且 250ms 内刷新过」。
 * @param inverted 是否需要 180° 方向修正（先裁切 UV 再整体翻转，方向与主画面一致）。
 * @note 有有效帧时按源/目标宽高比做 letterbox 式居中裁切而非拉伸；无信号时保持控件位置始终可见。
 */
void DrawVideoPreview(ImTextureRef texture, const ImVec2 &texture_size, bool ready,
                      bool inverted, ImDrawList *dl, ImVec2 p, float width, float height,
                      const Colors &c, float s) {
    const ImVec2 q(p.x + width, p.y + height);
    dl->AddRectFilled(p, q, IM_COL32(13, 18, 26, 255), kCardRadius * s);
    dl->AddRect(p, q, kLine, kCardRadius * s, 0.5f);

    const bool has_frame = ready && texture.GetTexID() != ImTextureID_Invalid &&
                           texture_size.x > 0.0f && texture_size.y > 0.0f;
    if (has_frame) {
        ImVec2 uv0(0.0f, 0.0f);
        ImVec2 uv1(1.0f, 1.0f);
        const float target_ratio = width / height;
        const float source_ratio = texture_size.x / texture_size.y;
        if (source_ratio > target_ratio) {
            const float visible = target_ratio / source_ratio;
            uv0.x = (1.0f - visible) * 0.5f;
            uv1.x = 1.0f - uv0.x;
        } else {
            const float visible = source_ratio / target_ratio;
            uv0.y = (1.0f - visible) * 0.5f;
            uv1.y = 1.0f - uv0.y;
        }
        // 先裁切再整体翻转，方向与主画面一致
        RoboGo::ui::FlipUv180(inverted, uv0, uv1);
        dl->AddImage(texture, p, q, uv0, uv1);
    } else {
        const float arm = 18.0f * s;
        const ImU32 corner = WithAlpha(0xFFFFFFFFu, 24);
        dl->AddLine(ImVec2(p.x + 14.0f * s, p.y + 14.0f * s + arm), ImVec2(p.x + 14.0f * s, p.y + 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(p.x + 14.0f * s, p.y + 14.0f * s), ImVec2(p.x + 14.0f * s + arm, p.y + 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(q.x - 14.0f * s - arm, p.y + 14.0f * s), ImVec2(q.x - 14.0f * s, p.y + 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(q.x - 14.0f * s, p.y + 14.0f * s), ImVec2(q.x - 14.0f * s, p.y + 14.0f * s + arm), corner, 1.0f);
        dl->AddLine(ImVec2(p.x + 14.0f * s, q.y - 14.0f * s - arm), ImVec2(p.x + 14.0f * s, q.y - 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(p.x + 14.0f * s, q.y - 14.0f * s), ImVec2(p.x + 14.0f * s + arm, q.y - 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(q.x - 14.0f * s - arm, q.y - 14.0f * s), ImVec2(q.x - 14.0f * s, q.y - 14.0f * s), corner, 1.0f);
        dl->AddLine(ImVec2(q.x - 14.0f * s, q.y - 14.0f * s - arm), ImVec2(q.x - 14.0f * s, q.y - 14.0f * s), corner, 1.0f);

        const ImVec2 center(p.x + width * 0.5f, p.y + height * 0.44f);
        const float r = 26.0f * s;
        dl->AddCircle(center, r, WithAlpha(0xFFFFFFFFu, 28), 0, 2.0f * s);
        dl->AddLine(ImVec2(center.x, center.y - r - 8.0f * s), ImVec2(center.x, center.y - r - 1.0f * s),
                    WithAlpha(0xFFFFFFFFu, 70), 1.0f);
        dl->AddLine(ImVec2(center.x, center.y + r + 1.0f * s), ImVec2(center.x, center.y + r + 8.0f * s),
                    WithAlpha(0xFFFFFFFFu, 70), 1.0f);
        AddTextCenteredIn(dl, p.x, q.x, center.y + r + 16.0f * s, c.dim, "暂无图传画面", 11);
    }
    AddText(dl, ImVec2(p.x + 16.0f * s, q.y - 22.0f * s), c.dim,
            has_frame ? "UDP 图传 · 已连接" : "UDP 图传 · 无信号", 10.5f);
}

}  // namespace

/**
 * @brief 阵容区块：2×2 四个单位块 + 右上角「N / 4 存活」。
 * @param ally true 画我方（robot_id = slot.id），false 画敌方（slot.id + 100）。
 * @param team_color 阵营色；本车（robot_id 与 robot_static_status 一致）额外高亮。
 * @note 血量未知的单位按存活计数，与中栏 KPI 口径一致。
 */
void DrawRoster(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
                const bool ally, const Colors &c, const ImU32 team_color, const float s) {
    const bool we_red = WeAreRed(state);
    int alive = 0;
    for (const RobotSlotDef &slot : kRobotSlots) {
        const uint32_t robot_id = (ally == we_red) ? static_cast<uint32_t>(slot.id)
                                                   : static_cast<uint32_t>(slot.id + 100);
        const UnitHp hp = GetUnitHp(state, robot_id);
        if (!hp.known || hp.hp > 0) ++alive;
    }
    char right[32];
    std::snprintf(right, sizeof(right), "%d / 4 存活", alive);
    SectionLabel(dl, p, width, c, ally ? "我方阵容" : "敌方阵容", right);

    // 两列四行：先算半宽，再按 (i%2, i/2) 排版，行高固定 kUnitH。
    const float block_w = (width - kUnitGap * s) * 0.5f;
    const float top = p.y + kSectH * s;
    const uint32_t self_robot_id = state.robot_static_status.has_value() ? state.robot_static_status->robot_id() : 0;
    for (int i = 0; i < 4; ++i) {
        const RobotSlotDef &slot = kRobotSlots[i];
        const uint32_t robot_id = (ally == we_red) ? static_cast<uint32_t>(slot.id)
                                                   : static_cast<uint32_t>(slot.id + 100);
        const UnitHp hp = GetUnitHp(state, robot_id);
        const ImVec2 bp(p.x + static_cast<float>(i % 2) * (block_w + kUnitGap * s),
                        top + static_cast<float>(i / 2) * (kUnitH + kUnitGap) * s);
        UnitVisual unit{slot.label, hp.hp, hp.max_hp, hp.known,
                        ally && robot_id == self_robot_id};
        UnitBlock(dl, bp, block_w, unit, c, team_color, s);
    }
}

/**
 * @brief 建筑区块：基地/前哨两行血条，并只展示第一行（基地）的控制状态徽标。
 * @param buildings 由 OurBuildings/EnemyBuildings 投影好的两行数据。
 * @param mirror true 时数值在左、标签在右（敌方栏镜像）。
 * @return 区块底部的 y 坐标（含 25*s 徽标留白），供左栏继续纵向排版。
 */
float DrawBuildings(ImDrawList *dl, const ImVec2 p, const float width,
                    const std::array<BuildingInfo, 2> &buildings,
                    const Colors &c, const ImU32 team_color, const bool mirror, const float s) {
    SectionLabel(dl, p, width, c, mirror ? "敌方建筑" : "我方建筑", "阵地状态");
    float y = p.y + kSectH * s;
    for (const BuildingInfo &info : buildings) {
        BuildingRow(dl, ImVec2(p.x, y), width, BuildingLine{info.label, info.hp, info.max_hp},
                    c, team_color, mirror, s);
        y += kBuildH * s;
    }
    // 控制状态与基地护甲，两个软徽标。
    float bx = mirror ? p.x + width : p.x;
    for (const BuildingInfo &info : buildings) {
        if (info.control[0] == '\0') continue;
        const float w = SoftBadge(dl, ImVec2(mirror ? bx - TextSize(info.control, 9).x - 12.0f * s : bx,
                                             y + 5.0f * s),
                                  info.control, info.control_color, s);
        if (info.extra[0] != '\0') {
            float extra_x = mirror ? bx - TextSize(info.control, 9).x - 12.0f * s
                                            - TextSize(info.extra, 9).x - 18.0f * s
                                   : bx + w + 6.0f * s;
            SoftBadge(dl, ImVec2(extra_x, y + 5.0f * s), info.extra, c.green, s);
        }
        // 只展示基地的阵地状态，避免两行徽标拥挤
        break;
    }
    return y + 25.0f * s;
}

/**
 * @brief 左栏总装：阵容 → 建筑（含资源摘要）→ 现场画面，按 y 累加纵向排列。
 * @param video_ready/video_inverted 图传就绪与方向修正，直接透传给预览。
 * @param layout ComputeLayout 的结果，决定栏宽与列区总高度。
 * @note 资源摘要不再单独起区块，紧跟在建筑两行之后（6*s 间距），减少一个分区标题的高度。
 * @note 预览高度取栏底剩余空间并保底 170*s：窗口变矮时宁可溢出，也不把预览压成细带。
 */
void DrawLeftColumn(const State &state, const ImTextureRef video_texture, const ImVec2 &video_size,
                    const bool video_ready, const bool video_inverted, const Layout &layout,
                    ImDrawList *dl, const Colors &c, const ImU32 ours, const ImU32 theirs,
                    const float s) {
    const ImVec2 base = At(layout, layout.left_x, layout.col_y);
    const float w = layout.left_w;
    float y = 0.0f;

    DrawRoster(state, dl, ImVec2(base.x, base.y + y), w, true, c, ours, s);
    y += (kSectH + kUnitH * 2.0f + kUnitGap + kBlockGap) * s;

    const float next = DrawBuildings(dl, ImVec2(base.x, base.y + y), w,
                                     OurBuildings(state, WeAreRed(state), ours, theirs),
                                     c, ours, false, s);
    // DrawBuildings 返回绝对 y，减去栏起点换算回栏内相对偏移。
    y = next - base.y;
    // 资源摘要是建筑区块的延续：只留 6*s 间距，不再另起分区标题。
    y += 6.0f * s;
    DrawResources(state, dl, ImVec2(base.x, base.y + y), w, c, s);
    // 两行摘要（每行 kKvH）之后回到正常块间距，再排「现场画面」。
    y += (kKvH * 2.0f + kBlockGap) * s;

    SectionLabel(dl, ImVec2(base.x, base.y + y), w, c, "现场画面", "UDP 图传");
    y += kSectH * s;
    // 剩余高度不足时保底 170*s，避免预览区在矮窗口里被压到无法辨认。
    const float preview_h = std::max(base.y + layout.col_h - (base.y + y) - 4.0f * s, 170.0f * s);
    DrawVideoPreview(video_texture, video_size, video_ready, video_inverted, dl,
                     ImVec2(base.x, base.y + y), w, preview_h, c, s);
}

}  // namespace RoboGo::panel::detail
