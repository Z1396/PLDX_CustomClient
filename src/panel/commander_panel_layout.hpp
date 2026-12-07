// commander_panel_layout.hpp：指挥台三栏布局、共享绘制原语与建筑数据投影。
#pragma once

#include <pch.hpp>
#include "imgui.h"
#include "main_window.hpp"
#include "ui/hud_primitives.hpp"

#include <array>
#include <cstdint>

namespace RoboGo::panel::detail {

using RoboGo::ui::hud::Colors;

// 血条底槽 / 本车单位块底色；顶栏、建筑行、KPI 控制度带共用。
inline constexpr ImU32 kSlot = RoboGo::ui::WithAlpha(0xFFFFFFFFu, 18);
inline constexpr ImU32 kMineBg = IM_COL32(45, 22, 26, 190);

// ---------------- 布局常量（设计稿 1280×800 基准，随 DPI 缩放） ----------------
inline constexpr float kPad = 24.0f;
inline constexpr float kTopY = 18.0f;
inline constexpr float kTopH = 48.0f;
inline constexpr float kColTop = 82.0f;
inline constexpr float kColBottom = 24.0f;
// 侧栏宽度按视口宽度自适应：大屏放宽以吃掉中栏两侧的空带，小屏保底不挤占中栏。
inline constexpr float kSideRatio = 0.20f;   // 侧栏目标宽度 = 视口宽 × 该比例
inline constexpr float kSideMinW = 260.0f;   // 保底：再窄指令按钮 / 链路卡会挤
inline constexpr float kSideMaxW = 400.0f;   // 上限：再宽就是浪费
inline constexpr float kColGap = 12.0f;
inline constexpr float kSectH = 26.0f;
inline constexpr float kUnitH = 52.0f;
inline constexpr float kUnitGap = 8.0f;
inline constexpr float kBlockGap = 14.0f;
inline constexpr float kBuildH = 22.0f;
inline constexpr float kKvH = 20.0f;
inline constexpr float kCardRadius = 14.0f;

// 全屏三栏布局的一次性计算结果。
// 思路：1280×800 设计稿里的每个常量都乘 ImGui::GetScale()，在帧首算好后传给所有 Draw*，
//       避免各函数重复计算导致 DPI 下错位。字段分三组：视口原点/尺寸、顶栏、左右中三栏。
struct Layout {
    ImVec2 origin;
    ImVec2 size;
    float pad;
    float top_y;
    float top_h;
    float col_y;
    float col_h;
    float left_x;
    float left_w;
    float mid_x;
    float mid_w;
    float right_x;
    float right_w;
};

/**
 * @brief 按当前视口与 DPI 缩放算出顶栏和三栏的矩形。
 * @note 左右栏按视口宽的 20% 自适应（夹在 260~400*s），中栏取剩余宽度并保底 240*s；列高扣掉上下边距并保底 320*s。
 */
Layout ComputeLayout(const ImVec2 &viewport_pos, const ImVec2 &viewport_size, float s);

/**
 * @brief 把「相对视口左上角」的设计坐标转成屏幕绝对坐标。
 */
ImVec2 At(const Layout &layout, float x, float y);

// ---------------- 绘制原语 ----------------
// 圆角卡片（填充 + 0.5px 低对比描边）。
void Card(ImDrawList *dl, ImVec2 p, ImVec2 q, const Colors &c, float radius, ImU32 fill);

// 分区小标题：左标题 + 右对齐灰色补充文字（right 为空则不画）。
void SectionLabel(ImDrawList *dl, ImVec2 p, float width, const Colors &c,
                  const char *title, const char *right);

// 单位块：兵种名（主）+ 17px 血量（右）+ 底部血条；本车高亮、低血琥珀、阵亡弱化。
struct UnitVisual {
    const char *label;
    uint32_t hp;
    uint32_t max_hp;
    bool known;
    bool mine;
};

// 阵亡弱化 → 低于 40% 琥珀警示 → 其余用阵营色；未知数据时保持阵营色，不误报低血。
ImU32 UnitAccent(const UnitVisual &unit, const Colors &c, ImU32 team_color);
void UnitBlock(ImDrawList *dl, ImVec2 p, float width, const UnitVisual &unit,
               const Colors &c, ImU32 team_color, float s);

// 建筑细行：标签 / 血条 / 数值；mirror=true 时数值在左、标签在右（敌方栏镜像）。
struct BuildingLine {
    const char *label;
    uint32_t hp;
    uint32_t max_hp;
};
void BuildingRow(ImDrawList *dl, ImVec2 p, float width, const BuildingLine &line,
                 const Colors &c, ImU32 team_color, bool mirror, float s);

// 紧凑键值行：标签左、数值右；value_color 为 0 时用 c.text2。
void KvRow(ImDrawList *dl, ImVec2 p, float width, const Colors &c,
           const char *label, const char *value, float s, ImU32 value_color = 0);

// ---------------- 数据快照 ----------------
// 一个单位槽位的静态描述：本地数组下标、协议编号、界面兵种名。
struct RobotSlotDef {
    int array_index;
    int id;
    const char *label;
};

// 与主 HUD 的 kHudRobotLabels 一致：兵种名是主标签，编号只在角标里保留。
// 存 array_index 是为了与 GetUnitHp 的 kRobotTypeToSlot 对齐，避免用 id-1 直接下标（7 号哨兵实际在下标 6）。
inline constexpr RobotSlotDef kRobotSlots[4] = {
        {0, 1, "1 重装"},
        {2, 3, "3 步兵3"},
        {3, 4, "4 步兵4"},
        {6, 7, "7 哨兵"},
};

// 建筑行的完整显示数据（含控制状态文案与附加说明）。
struct BuildingInfo {
    const char *label;
    uint32_t hp;
    uint32_t max_hp;
    const char *control;
    ImU32 control_color;
    const char *extra;
};

// 前哨站 status 码 → 「我方/敌方 完全/临时」；未知值保留「未知」+ 中性色。
BuildingInfo MakeOutpostInfo(const char *label, uint32_t hp, uint32_t status,
                             ImU32 ours, ImU32 theirs);

// 基地护罩/状态 → 控制文案与护甲说明；own_base 决定 shield 的相对语义。
BuildingInfo MakeBaseInfo(const char *label, uint32_t hp, uint32_t shield, bool own_base,
                          uint32_t base_status, ImU32 ours, ImU32 theirs);

// 「我方基地 + 我方前哨」两行数据（GlobalUnitStatus 未到时返回占位）。
std::array<BuildingInfo, 2> OurBuildings(const State &state, bool we_red, ImU32 ours, ImU32 theirs);

// 「敌方基地 + 敌方前哨」两行数据，是 OurBuildings 的镜像版本。
std::array<BuildingInfo, 2> EnemyBuildings(const State &state, bool we_red, ImU32 ours, ImU32 theirs);

}  // namespace RoboGo::panel::detail
