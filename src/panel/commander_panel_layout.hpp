// commander_panel_layout.hpp：指挥台三栏布局、共享绘制原语与建筑数据投影。
//
// 布局数据流：ComputeLayout 每帧根据主视口和 DPI 生成一次 Layout，At 把栏内
// 偏移转成屏幕绝对坐标；各 Draw* 使用同一矩形和缩放因子 s，避免重复推算。
// 建筑数据流：OurBuildings/EnemyBuildings 从 GlobalUnitStatus 读取相对或绝对
// 红蓝字段，投影为统一的 BuildingInfo；缺消息时返回“未知”占位。
// 交互不变量：布局和绘制原语本身不处理点击、不发送指令；未知血量与阵亡严格区分。
#pragma once

// 预编译头：常用标准库、平台和项目声明。
#include <pch.hpp>
// ImVec2/ImDrawList：坐标与立即模式绘图。
#include "imgui.h"
// State/GlobalUnitStatus：建筑和队伍状态来源。
#include "main_window.hpp"
// Colors 与 HUD 文本辅助接口。
#include "ui/hud_primitives.hpp"

// std::array：双方各两行的建筑数据集合。
#include <array>
// uint32_t：协议血量和状态码类型。
#include <cstdint>

namespace RoboGo::panel::detail {

// 引入 HUD 色板类型，简化共享函数签名。
using RoboGo::ui::hud::Colors;

// 血条底槽 / 本车单位块底色；顶栏、建筑行、KPI 控制度带共用。
inline constexpr ImU32 kSlot = RoboGo::ui::WithAlpha(0xFFFFFFFFu, 18);
// 本车单位块的暗红底，用于和其他三个单位区分。
inline constexpr ImU32 kMineBg = IM_COL32(45, 22, 26, 190);

// ---------------- 布局常量（设计稿 1280×800 基准，随 DPI 缩放） ----------------
// 视口左右安全边距，同时参与三栏总宽度计算。
inline constexpr float kPad = 24.0f;
// 顶栏顶部相对视口的 Y 偏移。
inline constexpr float kTopY = 18.0f;
// 顶栏高度。
inline constexpr float kTopH = 48.0f;
// 三栏内容区顶部 Y；位于顶栏下方。
inline constexpr float kColTop = 82.0f;
// 三栏内容区底部预留距离。
inline constexpr float kColBottom = 24.0f;
// 侧栏宽度按视口宽度自适应：大屏放宽以吃掉中栏两侧的空带，小屏保底不挤占中栏。
// 侧栏目标宽度 = 视口宽 × 该比例。
inline constexpr float kSideRatio = 0.20f;
// 侧栏最小设计宽度：再窄指令按钮 / 链路卡会挤；实际下限再乘 s。
inline constexpr float kSideMinW = 260.0f;
// 侧栏最大设计宽度：再宽就是浪费；实际上限再乘 s。
inline constexpr float kSideMaxW = 400.0f;
// 左/中/右三栏之间的水平间距。
inline constexpr float kColGap = 12.0f;
// 分区标题占用的设计高度。
inline constexpr float kSectH = 26.0f;
// 单个机器人单位块的设计高度。
inline constexpr float kUnitH = 52.0f;
// 单位块之间的设计间距；两列网格还复用为水平间距。
inline constexpr float kUnitGap = 8.0f;
// 阵容区、建筑区等大块之间的设计间距。
inline constexpr float kBlockGap = 14.0f;
// 每条建筑血条行的设计高度。
inline constexpr float kBuildH = 22.0f;
// 资源/机制等紧凑键值行的设计高度。
inline constexpr float kKvH = 20.0f;
// 卡片圆角的设计半径。
inline constexpr float kCardRadius = 14.0f;

// 全屏三栏布局的一次性计算结果。
// 思路：1280×800 设计稿里的每个常量都乘 ImGui::GetScale()，在帧首算好后传给所有 Draw*，
//       避免各函数重复计算导致 DPI 下错位。字段分三组：视口原点/尺寸、顶栏、左右中三栏。
struct Layout {
    // 主视口左上角的屏幕绝对坐标；多显示器环境下不一定是 (0,0)。
    ImVec2 origin;
    // 主视口宽高，窗口覆盖和背景清屏使用。
    ImVec2 size;
    // 已缩放的视口安全边距。
    float pad;
    // 顶栏相对视口的 Y 偏移。
    float top_y;
    // 顶栏高度。
    float top_h;
    // 三栏内容区相对视口的 Y 起点。
    float col_y;
    // 三栏内容区可用高度；极小窗口下仍保底下限。
    float col_h;
    // 左栏相对视口原点的 X。
    float left_x;
    // 左栏宽度。
    float left_w;
    // 中栏相对视口原点的 X。
    float mid_x;
    // 中栏宽度，取左右栏和间距之外的剩余宽度。
    float mid_w;
    // 右栏相对视口原点的 X。
    float right_x;
    // 右栏宽度。
    float right_w;
};

/**
 * @brief 按当前视口与 DPI 缩放算出顶栏和三栏的矩形。
 * @param viewport_pos 主视口左上角屏幕坐标。
 * @param viewport_size 主视口尺寸。
 * @param s DPI 缩放因子。
 * @return 包含视口、顶栏和三栏 x/y/宽高的 Layout。
 * @note 左右栏按视口宽的 20% 自适应（夹在 260~400*s），中栏取剩余宽度并保底 240*s；
 *       列高扣掉上下边距并保底 320*s。
 */
Layout ComputeLayout(const ImVec2 &viewport_pos, const ImVec2 &viewport_size, float s);

/**
 * @brief 把「相对视口左上角」的坐标转成屏幕绝对坐标。
 * @param layout 提供视口 origin。
 * @param x 相对视口的 X。
 * @param y 相对视口的 Y。
 * @return origin 与 (x,y) 相加后的屏幕坐标。
 * @note x/y 通常已经是缩放后的像素偏移，本函数不再乘 DPI。
 */
ImVec2 At(const Layout &layout, float x, float y);

// ---------------- 绘制原语 ----------------

/**
 * @brief 画圆角卡片：填充加低对比描边。
 * @param dl 当前窗口绘制列表。
 * @param p 卡片左上角。
 * @param q 卡片右下角。
 * @param c 提供边框色。
 * @param radius 已缩放的圆角半径。
 * @param fill 卡片填充色。
 */
void Card(ImDrawList *dl, ImVec2 p, ImVec2 q, const Colors &c, float radius, ImU32 fill);

/**
 * @brief 画分区小标题和可选的右侧灰色补充文字。
 * @param dl 当前窗口绘制列表。
 * @param p 标题左上角。
 * @param width 分区宽度，右侧文字按 p.x+width 右对齐。
 * @param c HUD 色板。
 * @param title 左侧标题。
 * @param right 右侧文字；nullptr 或空字符串时不绘制。
 */
void SectionLabel(ImDrawList *dl, ImVec2 p, float width, const Colors &c,
                  // 参数续行：标题与右侧文本。
                  const char *title, const char *right);

// 单位块：兵种名（主）+ 血量（右）+ 底部血条；本车高亮、低血琥珀、阵亡弱化。
struct UnitVisual {
    // 主标签，例如编号加兵种名。
    const char *label;
    // 当前血量；known=false 时不据此判断死亡。
    uint32_t hp;
    // 最大血量，用于计算血条比例。
    uint32_t max_hp;
    // 血量数据是否已知。
    bool known;
    // 是否为本车；true 时显示顶部高亮条和特殊底色。
    bool mine;
};

/**
 * @brief 计算单位强调色。
 * @param unit 单位血量信息。
 * @param c HUD 色板，提供阵亡弱化和低血琥珀色。
 * @param team_color 正常状态使用的阵营色。
 * @return 阵亡灰、低血琥珀或阵营色；未知数据保持阵营色，不误报低血。
 */
ImU32 UnitAccent(const UnitVisual &unit, const Colors &c, ImU32 team_color);

/**
 * @brief 绘制单个单位块。
 * @param dl 当前窗口绘制列表。
 * @param p 块左上角。
 * @param width 块宽度。
 * @param unit 标签、血量和本车标志。
 * @param c HUD 色板。
 * @param team_color 阵营色/强调色。
 * @param s DPI 缩放。
 */
void UnitBlock(ImDrawList *dl, ImVec2 p, float width, const UnitVisual &unit,
               // 参数续行：配色、阵营色与缩放。
               const Colors &c, ImU32 team_color, float s);

// 建筑细行：标签 / 血条 / 数值；mirror=true 时数值在左、标签在右（敌方栏镜像）。
struct BuildingLine {
    // 建筑名称，例如“基地”或“前哨”。
    const char *label;
    // 当前血量。
    uint32_t hp;
    // 最大血量，用于血条比例。
    uint32_t max_hp;
};

/**
 * @brief 绘制一条建筑血量行。
 * @param dl 当前窗口绘制列表。
 * @param p 行左上角。
 * @param width 行总宽度。
 * @param line 名称和血量数据。
 * @param c HUD 色板。
 * @param team_color 血条填充色。
 * @param mirror true 时镜像文字位置，并让血条从右向左填充。
 * @param s DPI 缩放。
 */
void BuildingRow(ImDrawList *dl, ImVec2 p, float width, const BuildingLine &line,
                 // 参数续行：配色、阵营色、镜像与缩放。
                 const Colors &c, ImU32 team_color, bool mirror, float s);

/**
 * @brief 绘制紧凑键值行：标签左、数值右。
 * @param dl 当前窗口绘制列表。
 * @param p 行左上角。
 * @param width 行宽度，数值右对齐到 p.x+width。
 * @param c HUD 色板。
 * @param label 左侧键名。
 * @param value 右侧已格式化文本。
 * @param s DPI 缩放。
 * @param value_color 数值颜色；0 时使用 c.text2。
 */
void KvRow(ImDrawList *dl, ImVec2 p, float width, const Colors &c,
           // 参数续行：标签、值、缩放与值颜色。
           const char *label, const char *value, float s, ImU32 value_color = 0);

// ---------------- 数据快照 ----------------
// 一个单位槽位的静态描述：本地数组下标、协议编号、界面兵种名。
struct RobotSlotDef {
    // State 中 red_robots/blue_robots 的数组下标。
    int array_index;
    // 红方协议编号；蓝方显示时通常加 100。
    int id;
    // 阵容块显示的中文兵种标签。
    const char *label;
};

// 与主 HUD 的 kHudRobotLabels 一致：兵种名是主标签，编号只在角标里保留。
// 存 array_index 是为了与 GetUnitHp 的 kRobotTypeToSlot 对齐，避免用 id-1 直接下标（7 号哨兵实际在下标 6）。
inline constexpr RobotSlotDef kRobotSlots[4] = {
        // 1 号重装：数组下标 0。
        {0, 1, "1 重装"},
        // 3 号步兵：数组下标 2。
        {2, 3, "3 步兵3"},
        // 4 号步兵：数组下标 3。
        {3, 4, "4 步兵4"},
        // 7 号哨兵：数组下标 6，不能按 id-1 得到 6 后再错误偏移。
        {6, 7, "7 哨兵"},
};

// 建筑行的完整显示数据（含控制状态文案与附加说明）。
struct BuildingInfo {
    // 建筑名称。
    const char *label;
    // 当前血量。
    uint32_t hp;
    // 最大血量，按基地/前哨协议口径固定。
    uint32_t max_hp;
    // 控制状态文案；空字符串表示不显示徽标。
    const char *control;
    // 控制状态徽标颜色。
    ImU32 control_color;
    // 额外说明，例如基地护甲状态；空字符串表示不画附加徽标。
    const char *extra;
};

/**
 * @brief 前哨站 status 码转「我方/敌方 完全/临时」显示数据。
 * @param label 建筑名称。
 * @param hp 前哨当前血量。
 * @param status 协议状态码：1/2 为我方完全/临时，3/4 为敌方临时/完全。
 * @param ours 我方控制色。
 * @param theirs 敌方控制色。
 * @return 最大血量 1000 的建筑投影；未知状态保留“未知”和中性色。
 */
BuildingInfo MakeOutpostInfo(const char *label, uint32_t hp, uint32_t status,
                             // 参数续行：双方颜色。
                             ImU32 ours, ImU32 theirs);

/**
 * @brief 基地护罩/状态转控制文案与护甲说明。
 * @param label 建筑名称。
 * @param hp 基地当前血量。
 * @param shield 护罩/控制状态：1 为所属方完全控制，2 为对方临时控制。
 * @param own_base true=我方基地，false=敌方基地，决定 shield 的相对语义。
 * @param base_status 基地状态：0=100% 防御增益，1=护甲未展开，2=护甲展开。
 * @param ours 我方控制色。
 * @param theirs 敌方控制色。
 * @return 最大血量 10000 的建筑投影。
 */
BuildingInfo MakeBaseInfo(const char *label, uint32_t hp, uint32_t shield, bool own_base,
                          // 参数续行：基地状态与双方颜色。
                          uint32_t base_status, ImU32 ours, ImU32 theirs);

/**
 * @brief 生成「我方基地 + 我方前哨」两行数据。
 * @param state 全局单位状态来源。
 * @param we_red 我方是否为红方；决定前哨读取 outpost_r 还是 outpost_b。
 * @param ours 我方控制色。
 * @param theirs 敌方控制色。
 * @return 固定顺序的两行；GlobalUnitStatus 未到时返回血量 0、控制未知的占位。
 */
std::array<BuildingInfo, 2> OurBuildings(const State &state, bool we_red, ImU32 ours, ImU32 theirs);

/**
 * @brief 生成「敌方基地 + 敌方前哨」两行数据，是 OurBuildings 的镜像版本。
 * @param state 全局单位状态来源。
 * @param we_red 我方是否为红方；敌方前哨读取相反的红蓝绝对字段。
 * @param ours 我方控制色，用于映射“我方临时控制敌方建筑”。
 * @param theirs 敌方控制色。
 * @return 固定顺序的两行；消息缺失时返回未知占位。
 * @note enemy_base_health/enemy_base_shield 本身就是相对敌方语义，不能再按红蓝交换。
 */
std::array<BuildingInfo, 2> EnemyBuildings(const State &state, bool we_red, ImU32 ours, ImU32 theirs);

}  // namespace RoboGo::panel::detail
