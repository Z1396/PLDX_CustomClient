// commander_panel_left.cpp：指挥台左栏（我方阵容 / 建筑 / 资源与机制 / 现场画面）。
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
 * @note 思路：全部字段先判 has_value()；mechanism_id 1/2 分别代表己方/对方堡垒被占，只取文案不展开倒计时（由中栏「关键机制」负责显示具体时间）。
 */
void DrawResources(const State &state, ImDrawList *dl, ImVec2 p, float width,
                   const Colors &c, float s) {
    SectionLabel(dl, p, width, c, "资源与机制", "实时");
    const uint32_t gold = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->remaining_economy() : 0;
    const uint32_t tech = state.global_logistics_status.has_value()
                                  ? state.global_logistics_status->tech_level() : 0;
    const uint32_t encryption = state.global_logistics_status.has_value()
                                        ? state.global_logistics_status->encryption_level() : 0;
    char line1[96];
    std::snprintf(line1, sizeof(line1), "%u 经济   %u 科技   %u 加密", gold, tech, encryption);
    AddText(dl, ImVec2(p.x, p.y + kSectH * s + 3.0f * s), c.text2, line1, 11.5f);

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
    AddText(dl, ImVec2(p.x, p.y + (kSectH + kKvH) * s + 3.0f * s), c.dim, line2, 11);
}

// 现场画面：有图传时等比贴纹理；无图传时保留深色配色 + 取景环 + 四角框。
// 思路：有有效帧时按纹理与目标的宽高比算 UV 裁剪（letterbox 思路，居中裁切而非拉伸），
//       无信号时画深色底 + 取景环 + 四角框，保证控件位置始终可见。
// 参数：ready —— 由 IsVideoDisplayReady 判定的「纹理有效且 250ms 内刷新过」。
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
                                  info.control, info.control_color, c, s);
        if (info.extra[0] != '\0') {
            float extra_x = mirror ? bx - TextSize(info.control, 9).x - 12.0f * s
                                            - TextSize(info.extra, 9).x - 18.0f * s
                                   : bx + w + 6.0f * s;
            SoftBadge(dl, ImVec2(extra_x, y + 5.0f * s), info.extra, c.green, c, s);
        }
        // 只展示基地的阵地状态，避免两行徽标拥挤
        break;
    }
    return y + 25.0f * s;
}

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
    y = next - base.y + kBlockGap * s;

    DrawResources(state, dl, ImVec2(base.x, base.y + y), w, c, s);
    y += (kSectH + kKvH * 2.0f + kBlockGap) * s;

    SectionLabel(dl, ImVec2(base.x, base.y + y), w, c, "现场画面", "UDP 图传");
    y += kSectH * s;
    const float preview_h = std::max(base.y + layout.col_h - (base.y + y) - 4.0f * s, 170.0f * s);
    DrawVideoPreview(video_texture, video_size, video_ready, video_inverted, dl,
                     ImVec2(base.x, base.y + y), w, preview_h, c, s);
}

}  // namespace RoboGo::panel::detail
