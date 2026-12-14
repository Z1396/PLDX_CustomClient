// commander_panel_internal.hpp：指挥台内部子模块共享声明。
#pragma once

#include <pch.hpp>
#include "imgui.h"
#include "app/robot_registry.hpp"
#include "app/team_util.hpp"
#include "commander_panel_layout.hpp"
#include "main_window.hpp"
#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"

namespace RoboGo::io {
class MqttClient;
}  // namespace RoboGo::io

namespace RoboGo::panel::detail {

inline constexpr ImU32 kBg = RoboGo::ui::kSurface0;
inline constexpr float kMapWidthDm = 280.0f;
inline constexpr float kMapHeightDm = 150.0f;

// 协议血量到本地数组的一层只读快照；known 由 max_health>0 推出。
struct UnitHp {
    uint32_t hp = 0;
    uint32_t max_hp = 0;
    bool known = false;
};

inline UnitHp GetUnitHp(const State &state, const uint32_t robot_id) {
    const int type = static_cast<int>(robot_id % 100);
    const int index = (type >= 0 && type < 9)
                              ? RoboGo::app::robot_registry::kRobotTypeToSlot[type]
                              : -1;
    if (index < 0) {
        return {};
    }
    const RobotStatus &robot = RoboGo::app::team_util::IsRedRobotId(robot_id)
                                       ? state.red_robots[index]
                                       : state.blue_robots[index];
    UnitHp result;
    result.hp = robot.health;
    result.max_hp = robot.max_health;
    result.known = robot.max_health > 0;
    return result;
}

// 战术地图（定义在 commander_panel_map.cpp）。
void ShowTacticalMap(const State &state, ImTextureRef texture, const ImVec2 &texture_size,
                     ImTextureRef terrain_texture, const ImVec2 &terrain_texture_size,
                     ImVec2 size);

// 哨兵/飞镖/空中页签（定义在 commander_panel_tabs.cpp）。
void DrawSentryTab(ImDrawList *dl, ImVec2 p, float width,
                   const RoboGo::ui::hud::Colors &c, float s);
void DrawDartTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                 const RoboGo::ui::hud::Colors &c, float s);
void DrawAirTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                const RoboGo::ui::hud::Colors &c, float s);

// 左/右栏共用区块（定义在 commander_panel_left.cpp）。
void DrawRoster(const State &state, ImDrawList *dl, ImVec2 p, float width, bool ally,
                const RoboGo::ui::hud::Colors &c, ImU32 team_color, float s);
float DrawBuildings(ImDrawList *dl, ImVec2 p, float width,
                    const std::array<BuildingInfo, 2> &buildings,
                    const RoboGo::ui::hud::Colors &c, ImU32 team_color, bool mirror, float s);
void DrawLeftColumn(const State &state, ImTextureRef video_texture, const ImVec2 &video_size,
                    bool video_ready, bool video_inverted, const Layout &layout, ImDrawList *dl,
                    const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);

// 中栏（定义在 commander_panel_center.cpp）。
void DrawKpi(const State &state, ImDrawList *dl, ImVec2 p, float width, float height,
             const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);
void DrawEvents(const State &state, ImDrawList *dl, ImVec2 p, float width, float height,
                const RoboGo::ui::hud::Colors &c, float s);
void DrawMechanisms(const State &state, RoboGo::io::MqttClient &mqtt_client,
                    ImDrawList *dl, ImVec2 p, float width, float height,
                    const RoboGo::ui::hud::Colors &c, float s);

// 右栏（定义在 commander_panel_right.cpp）。
void DrawRightColumn(const State &state, RoboGo::io::MqttClient &mqtt_client,
                     bool video_ready, const Layout &layout, ImDrawList *dl,
                     const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);

}  // namespace RoboGo::panel::detail
