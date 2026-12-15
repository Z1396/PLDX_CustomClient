// commander_panel_map.cpp：指挥台战术地图（底图、雷达点、建筑、点击标记）。
//
// 坐标体系：全部使用 280×150 dm 的绝对场地坐标，绘制时线性映射到地图矩形（不随己方阵营翻转）。
// 交互副作用：左键点击把 clamp 后的 dm 坐标经 CommandActions::MapMarker 下发，并记一个 8 秒渐隐的本地标记。
// 调用时机：指挥台主绘制函数每帧在 UI 线程调用一次，本文件不持有纹理，句柄由调用方传入。
#include "commander_panel_internal.hpp"
#include "commander_panel_controls.hpp"

#include "imgui.h"
#include "imgui_internal.h"
#include "app/team_util.hpp"
#include "io/command_actions.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "ui/format_utils.hpp"
#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"

namespace RoboGo::panel::detail {

using RoboGo::app::team_util::IsRedRobotId;
using RoboGo::app::team_util::RadarRobotIds;
using RoboGo::app::team_util::WeAreRed;
using RoboGo::ui::hud::AddText;
using RoboGo::ui::RatioOf;
using RoboGo::panel::detail::GetUnitHp;
using RoboGo::panel::detail::UnitHp;

// ---------------- 战术地图（项目原设计，绘制与交互完全保留） ----------------

/**
 * @brief 战术地图上一个建筑锚点。
 * @note x/y 为场地 dm 坐标（原点在地图左上角），绘制时按 kMapWidthDm/kMapHeightDm 线性映射。
 * @note red_side 表示该锚点位于红方半场（不是"当前视角的我方"）；阵营配色与控制状态由调用方另行判断。
 */
struct MapAnchor {
    float x;
    float y;
    const char *label;
    bool red_side;
};
// 两个基地在 280×150 dm 场地里的固定坐标（沿用项目原设计，勿按视觉稿改动）。
constexpr MapAnchor kBases[2] = {{22.0f, 27.0f, "红基地", true}, {256.0f, 122.0f, "蓝基地", false}};
// 两个前哨站的固定坐标；与 kBases 同属绝对场地坐标，不随己方阵营翻转。
constexpr MapAnchor kOutposts[2] = {{29.0f, 78.0f, "红前哨", true}, {249.0f, 76.0f, "蓝前哨", false}};

/**
 * @brief 返回小地图底图的 UV 范围。
 * @note 思路：当前底图是完整场地俯视图，直接给 (0,0)-(1,1)；保留 texture_size 形参是为了将来若底图带留白，可在这里统一裁切而不必改所有绘制调用点。
 */
std::pair<ImVec2, ImVec2> MapUvRect(const ImVec2 &texture_size) {
    (void) texture_size;
    return {ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f)};
}

// 本地点击标记的瞬时状态：坐标 + 时间戳；valid=false 表示当前没有标记。
// x/y 为点击换算后 clamp 到 [0,kMapWidthDm]/[0,kMapHeightDm] 的 dm 坐标，time 用于 8 秒渐隐计时。
struct LocalMarker {
    bool valid = false;
    float x = 0.0f;
    float y = 0.0f;
    std::chrono::steady_clock::time_point time{};
};
LocalMarker g_local_marker;

/**
 * @brief 在地图上画一个菱形建筑标记（血条百分比 + 控制状态点 + 名称）。
 * @param hp 当前血量；0 视为已摧毁，额外画红叉。
 * @param max_hp 满血值（基地 10000 / 前哨 1000），用于计算百分比文案。
 * @param has_control 为 true 时在中心画控制色圆点。
 * @param scale DPI 缩放，菱形半径 9*scale。
 * @note 思路：hp==0 额外画一个叉表示已摧毁；has_control=true 时中心点用 control_color；文字用 PushFont/PopFont 临时切到 12px，
 *        避免影响调用方字体状态。
 */
void DrawBuildingMarker(ImDrawList *draw_list, ImVec2 center, const char *label, uint32_t hp, uint32_t max_hp,
                        ImU32 side_color, ImU32 control_color, bool has_control, float scale) {
    const float radius = 9.0f * scale;
    const ImU32 fill = Alpha(side_color, 46);
    const ImVec2 points[4] = {
            ImVec2(center.x, center.y - radius), ImVec2(center.x + radius, center.y),
            ImVec2(center.x, center.y + radius), ImVec2(center.x - radius, center.y),
    };
    draw_list->AddConvexPolyFilled(points, 4, fill);
    draw_list->AddPolyline(points, 4, side_color, 2.0f * scale, ImDrawFlags_Closed);
    if (has_control) draw_list->AddCircleFilled(center, 3.0f * scale, control_color);
    if (hp == 0) {
        draw_list->AddLine(ImVec2(center.x - radius * 0.6f, center.y - radius * 0.6f),
                           ImVec2(center.x + radius * 0.6f, center.y + radius * 0.6f),
                           RoboGo::ui::kTeamRed, 2.0f * scale);
        draw_list->AddLine(ImVec2(center.x - radius * 0.6f, center.y + radius * 0.6f),
                           ImVec2(center.x + radius * 0.6f, center.y - radius * 0.6f),
                           RoboGo::ui::kTeamRed, 2.0f * scale);
    }
    ImGui::PushFont(ImGui::GetFont(), 12);
    const ImVec2 label_size = ImGui::CalcTextSize(label);
    draw_list->AddText(ImVec2(center.x - label_size.x * 0.5f, center.y - radius - label_size.y - 2.0f * scale),
                       side_color, label);
    char hp_text[16];
    std::snprintf(hp_text, sizeof(hp_text), "%d%%", static_cast<int>(RatioOf(hp, max_hp) * 100.0f + 0.5f));
    const ImVec2 hp_size = ImGui::CalcTextSize(hp_text);
    draw_list->AddText(ImVec2(center.x - hp_size.x * 0.5f, center.y + radius + 2.0f * scale),
                       RoboGo::ui::kTextSecondary, hp_text);
    ImGui::PopFont();
}

/**
 * @brief 绘制战术地图并处理左键点击下发标记（本文件唯一的地图交互入口）。
 * @param texture/texture_size 小地图底图纹理与其像素尺寸；TexID 无效时只画纯色底。
 * @param terrain_texture/terrain_texture_size M 键开关的地形叠加层纹理；未开启或无效时跳过。
 * @param size 地图在屏幕上的矩形尺寸（像素，已含 DPI 缩放）。
 * @note 思路：InvisibleButton 撑出交互区 → 依次叠底图/暗化层/地形叠加层(M 键开关)/网格 →画基地与前哨标记 → 按 RadarRobotIds 顺序画雷达单位圆点（含血条与高亮圈）
 *        →画 8 秒渐隐的本地标记 → 悬停时显示十字准线与 dm 坐标，点击则 clamp 到场地范围后调 send_map_marker_now 并记本地标记。
 * @note 注意：所有坐标换算统一除以 kMapWidthDm/kMapHeightDm，服务端收到的是 dm 坐标。
 */
void ShowTacticalMap(const State &state,
                     ImTextureRef texture, const ImVec2 &texture_size,
                     ImTextureRef terrain_texture, const ImVec2 &terrain_texture_size,
                     ImVec2 size) {
    const float scale = ImGui::GetScale();
    const bool we_red = WeAreRed(state);
    const ImU32 ours = we_red ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue;
    const ImU32 theirs = we_red ? RoboGo::ui::kTeamBlue : RoboGo::ui::kTeamRed;

    // 用 InvisibleButton 占位：它同时提供 hover/click 命中判定，省去自建坐标检测。
    ImGui::PushID("CommanderMap");
    ImGui::InvisibleButton("map_area", size);
    ImGui::PopID();

    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    const ImVec2 map_min = ImGui::GetItemRectMin();
    const ImVec2 map_max = ImGui::GetItemRectMax();
    const float map_width = size.x;
    const float map_height = size.y;

    draw_list->AddRectFilled(map_min, map_max, kBg, 6.0f * scale);
    // 底图缺失时保留纯色背景 + 边框，避免地图区域透明露出下层窗口。
    if (texture.GetTexID() != ImTextureID_Invalid && texture_size.x > 0.0f && texture_size.y > 0.0f) {
        const auto [uv_min, uv_max] = MapUvRect(texture_size);
        draw_list->AddImage(texture, map_min, map_max, uv_min, uv_max);
        draw_list->AddRectFilled(map_min, map_max, IM_COL32(8, 16, 24, 96));
        // 地形叠加层由 M 键控制，低 alpha 叠在底图之上，便于对照场地实景。
        if (is_terrain_overlay_enabled() && terrain_texture.GetTexID() != ImTextureID_Invalid
            && terrain_texture_size.x > 0.0f && terrain_texture_size.y > 0.0f) {
            draw_list->AddImage(terrain_texture, map_min, map_max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                IM_COL32(255, 255, 255, 90));
        }
    }
    draw_list->AddRect(map_min, map_max, RoboGo::ui::kBorder, 6.0f * scale, 1.0f, ImDrawFlags_None);

    // 参考网格：横向 4 等分、纵向 3 等分，低 alpha 只做空间参照，不表达真实场地区划。
    for (int i = 1; i < 4; ++i) {
        const float x = map_min.x + map_width * static_cast<float>(i) / 4.0f;
        draw_list->AddLine(ImVec2(x, map_min.y), ImVec2(x, map_max.y), IM_COL32(255, 255, 255, 14), 1.0f);
    }
    for (int i = 1; i < 3; ++i) {
        const float y = map_min.y + map_height * static_cast<float>(i) / 3.0f;
        draw_list->AddLine(ImVec2(map_min.x, y), ImVec2(map_max.x, y), IM_COL32(255, 255, 255, 14), 1.0f);
    }

    if (state.global_unit_status.has_value()) {
        const auto &unit = *state.global_unit_status;
        // 护罩 shield 语义相对于建筑所属方：1=该方完全控制，2=被对方临时控制，0=无控制（不画中心点）。
        for (const MapAnchor &anchor : kBases) {
            const bool own = anchor.red_side == we_red;
            const uint32_t hp = own ? unit.base_health() : unit.enemy_base_health();
            const uint32_t shield = own ? unit.base_shield() : unit.enemy_base_shield();
            ImU32 control_color = RoboGo::ui::kTextSecondary;
            if (own) control_color = shield == 1 ? ours : (shield == 2 ? theirs : RoboGo::ui::kTextSecondary);
            else control_color = shield == 1 ? theirs : (shield == 2 ? ours : RoboGo::ui::kTextSecondary);
            const ImVec2 center(map_min.x + anchor.x / kMapWidthDm * map_width,
                                map_min.y + anchor.y / kMapHeightDm * map_height);
            DrawBuildingMarker(draw_list, center, anchor.label, hp, 10000,
                               anchor.red_side ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue,
                               control_color, shield != 0, scale);
        }
        // 前哨 status 1/2 归我方、3/4 归敌方；max_hp 固定 1000，与协议口径一致。
        for (const MapAnchor &anchor : kOutposts) {
            const uint32_t hp = anchor.red_side ? unit.outpost_r_health() : unit.outpost_b_health();
            const uint32_t status = anchor.red_side ? unit.outpost_r_status() : unit.outpost_b_status();
            ImU32 control_color = RoboGo::ui::kTextSecondary;
            if (status == 1 || status == 2) control_color = ours;
            else if (status == 3 || status == 4) control_color = theirs;
            const ImVec2 center(map_min.x + anchor.x / kMapWidthDm * map_width,
                                map_min.y + anchor.y / kMapHeightDm * map_height);
            DrawBuildingMarker(draw_list, center, anchor.label, hp, 1000,
                               anchor.red_side ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue,
                               control_color, status != 0, scale);
        }
    }

    if (state.radar_info_to_client.has_value()) {
        const auto &radar = *state.radar_info_to_client;
        // radar 条目按 RadarRobotIds 的顺序与本机视角对齐，尾部越界条目直接忽略。
        const std::vector<uint32_t> ids = RadarRobotIds(state, we_red);
        for (int i = 0; i < radar.robots_info_size() && i < static_cast<int>(ids.size()); ++i) {
            const auto &info = radar.robots_info(i);
            // (0,0) 视为无有效坐标（雷达未捕获），跳过该单位。
            if (info.target_pos_x() == 0 && info.target_pos_y() == 0) continue;
            const uint32_t robot_id = ids[i];
            const ImU32 color = IsRedRobotId(robot_id) ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue;
            const ImVec2 center(map_min.x + static_cast<float>(info.target_pos_x()) / kMapWidthDm * map_width,
                                map_min.y + static_cast<float>(info.target_pos_y()) / kMapHeightDm * map_height);
            const float radius = 10.0f * scale;
            // robot_id/100：0 为红方编号、1 为蓝方编号；与自己阵营一致时补一圈白色高亮环。
            if (robot_id / 100 == (we_red ? 0u : 1u)) {
                draw_list->AddCircle(center, radius + 3.0f * scale, IM_COL32(255, 255, 255, 45), 0, 1.5f * scale);
            }
            draw_list->AddCircleFilled(center, radius, Alpha(color, 70));
            draw_list->AddCircleFilled(center, radius - 3.0f * scale, IM_COL32(22, 26, 33, 255));
            draw_list->AddCircle(center, radius, color, 0, 2.0f * scale);
            // is_high_light>0 表示雷达高亮（重点目标），额外加琥珀外圈。
            if (info.is_high_light() > 0) {
                draw_list->AddCircle(center, radius + 5.0f * scale, RoboGo::ui::kWarning, 0, 1.5f * scale);
            }
            char id_text[8];
            std::snprintf(id_text, sizeof(id_text), "%u", robot_id % 100);
            ImGui::PushFont(ImGui::GetFont(), 12);
            const ImVec2 id_size = ImGui::CalcTextSize(id_text);
            draw_list->AddText(ImVec2(center.x - id_size.x * 0.5f, center.y - id_size.y * 0.5f),
                               RoboGo::ui::kTextPrimary, id_text);
            ImGui::PopFont();
            const UnitHp hp = GetUnitHp(state, robot_id);
            if (hp.known) {
                const ImVec2 bar_min(center.x - 13.0f * scale, center.y + radius + 2.0f * scale);
                const ImVec2 bar_max(center.x + 13.0f * scale, center.y + radius + 5.0f * scale);
                draw_list->AddRectFilled(bar_min, bar_max, IM_COL32(40, 46, 58, 255), 1.5f * scale);
                if (hp.hp > 0) {
                    const float fill = (bar_max.x - bar_min.x) * RatioOf(hp.hp, hp.max_hp);
                    draw_list->AddRectFilled(bar_min, ImVec2(bar_min.x + fill, bar_max.y), color, 1.5f * scale);
                }
            }
        }
    }

    // 本地标记生命周期 8 秒：前 6 秒不透明，最后 2 秒线性渐隐，到点自动清除。
    if (g_local_marker.valid) {
        const auto age = std::chrono::steady_clock::now() - g_local_marker.time;
        if (age > std::chrono::seconds(8)) {
            g_local_marker.valid = false;
        } else {
            float alpha = 1.0f;
            if (age > std::chrono::seconds(6)) {
                alpha = 1.0f - static_cast<float>((age - std::chrono::seconds(6)).count()) / 2000.0f;
                alpha = std::clamp(alpha, 0.0f, 1.0f);
            }
            const int a = static_cast<int>(alpha * 255.0f);
            const ImVec2 center(map_min.x + g_local_marker.x / kMapWidthDm * map_width,
                                map_min.y + g_local_marker.y / kMapHeightDm * map_height);
            draw_list->AddCircleFilled(center, 4.0f * scale, Alpha(RoboGo::ui::kWarning, a));
            draw_list->AddCircle(center, 8.0f * scale, Alpha(RoboGo::ui::kWarning, a / 2), 0, 1.5f * scale);
            draw_list->AddLine(ImVec2(center.x - 12.0f * scale, center.y), ImVec2(center.x + 12.0f * scale, center.y),
                               Alpha(RoboGo::ui::kWarning, a), 1.0f);
            draw_list->AddLine(ImVec2(center.x, center.y - 12.0f * scale), ImVec2(center.x, center.y + 12.0f * scale),
                               Alpha(RoboGo::ui::kWarning, a), 1.0f);
            char text[48];
            std::snprintf(text, sizeof(text), "标记 %d,%d", static_cast<int>(g_local_marker.x),
                          static_cast<int>(g_local_marker.y));
            ImGui::PushFont(ImGui::GetFont(), 12);
            draw_list->AddText(ImVec2(center.x + 12.0f * scale, center.y - 6.0f * scale),
                               Alpha(RoboGo::ui::kWarning, a), text);
            ImGui::PopFont();
        }
    }

    // 悬停才画十字准线与 dm 坐标气泡；点击即把坐标 clamp 到场地边界后下发。
    if (ImGui::IsItemHovered()) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        draw_list->AddLine(ImVec2(map_min.x, mouse.y), ImVec2(map_max.x, mouse.y), IM_COL32(255, 255, 255, 40), 1.0f);
        draw_list->AddLine(ImVec2(mouse.x, map_min.y), ImVec2(mouse.x, map_max.y), IM_COL32(255, 255, 255, 40), 1.0f);
        const float map_x = (mouse.x - map_min.x) / map_width * kMapWidthDm;
        const float map_y = (mouse.y - map_min.y) / map_height * kMapHeightDm;
        char text[48];
        std::snprintf(text, sizeof(text), "%.0f, %.0f", map_x, map_y);
        ImGui::PushFont(ImGui::GetFont(), 12);
        const ImVec2 text_size = ImGui::CalcTextSize(text);
        const ImVec2 text_pos(mouse.x + 12.0f * scale, mouse.y + 10.0f * scale);
        draw_list->AddRectFilled(ImVec2(text_pos.x - 4.0f, text_pos.y - 2.0f),
                                 ImVec2(text_pos.x + text_size.x + 4.0f, text_pos.y + text_size.y + 2.0f),
                                 IM_COL32(10, 13, 18, 210), 3.0f);
        draw_list->AddText(text_pos, RoboGo::ui::kTextPrimary, text);
        ImGui::PopFont();
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            const float clamped_x = std::clamp(map_x, 0.0f, kMapWidthDm);
            const float clamped_y = std::clamp(map_y, 0.0f, kMapHeightDm);
            RoboGo::io::CommandActions::Default().MapMarker(clamped_x, clamped_y, true);
            g_local_marker.valid = true;
            g_local_marker.x = clamped_x;
            g_local_marker.y = clamped_y;
            g_local_marker.time = std::chrono::steady_clock::now();
        }
    }
}

}  // namespace RoboGo::panel::detail
