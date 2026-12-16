// commander_panel_internal.hpp：指挥台各拆分实现共享的内部声明与单位血量投影。
//
// 布局数据流：这里只声明地图、左右栏、中栏和指令页签的绘制入口；各 .cpp 共享
// 场地尺寸、颜色、单位槽位映射和 GetUnitHp，不共同写回 State。
// 交互不变量：所有 Draw* 都在 UI 线程每帧调用；指令由各实现经 CommandActions
// 或既有发送函数处理。robot_id 的类型段必须经注册表映射到队伍数组槽位，不能直接减 1。
#pragma once

// 预编译头：标准容器、整数类型及项目公共依赖。
#include <pch.hpp>
// ImDrawList/ImVec2：共享绘制函数使用的绘制列表和坐标类型。
#include "imgui.h"
// kRobotTypeToSlot：协议机器人类型到 State 队伍数组下标的统一映射。
#include "app/robot_registry.hpp"
// IsRedRobotId：按编号百位判断红蓝阵营。
#include "app/team_util.hpp"
// Layout、Colors、建筑数据类型等布局层声明。
#include "commander_panel_layout.hpp"
// State、RobotStatus、BuildingInfo 等比赛数据定义。
#include "main_window.hpp"
// HUD 文本和绘制辅助函数。
#include "ui/hud_primitives.hpp"
// 统一颜色与视觉令牌。
#include "ui/theme.hpp"

namespace RoboGo::io {
// 仅以引用出现在绘制接口中，头文件无需包含完整 MqttClient 定义。
class MqttClient;
}  // namespace RoboGo::io

// 指挥台各拆分实现共享的内部细节命名空间。
namespace RoboGo::panel::detail {

// 指挥台深色背景色，窗口清屏与地图缺图底色共用。
inline constexpr ImU32 kBg = RoboGo::ui::kSurface0;
// 战术地图场地逻辑宽度，单位 dm；屏幕 X 按 x/280 线性映射。
inline constexpr float kMapWidthDm = 280.0f;
// 战术地图场地逻辑高度，单位 dm；屏幕 Y 按 y/150 线性映射。
inline constexpr float kMapHeightDm = 150.0f;

// 协议血量到本地绘制层的只读快照；known 由 max_health>0 推出。
struct UnitHp {
    // 当前生命值；数据未知时保持默认 0，但此时不能直接当成阵亡。
    uint32_t hp = 0;
    // 最大生命值；同时用于判断该单位状态是否已知。
    uint32_t max_hp = 0;
    // 是否收到可用的血量上限；false 时显示占位且不绘制血条填充。
    bool known = false;
};

/**
 * @brief 按协议 robot_id 读取对应阵营、对应槽位的血量快照。
 * @param state 只读比赛状态，包含 red_robots/blue_robots。
 * @param robot_id 完整协议编号；个位/类型段用于找槽位，百位用于区分红蓝。
 * @return 当前血量、最大血量和 known；非法类型或槽位返回全默认值。
 * @note 先取 robot_id % 100，再用 kRobotTypeToSlot 转换。这样 7 号哨兵使用
 *       注册表中的实际数组下标，而不是错误地假定所有编号连续占用数组。
 */
inline UnitHp GetUnitHp(const State &state, const uint32_t robot_id) {
    // 编号末两位是机器人类型/编号段；先转 int 以检查注册表下标范围。
    const int type = static_cast<int>(robot_id % 100);
    // 仅 0~8 可查询类型映射表；其余编号标记为非法并使用 -1。
    const int index = (type >= 0 && type < 9)
                              // 三元续行：按机器人类型查槽位。
                              ? RoboGo::app::robot_registry::kRobotTypeToSlot[type]
                              // 三元续行：未知类型返回 -1。
                              : -1;
    // 注册表返回负数表示该类型没有本地状态槽位。
    if (index < 0) {
        // 返回 hp=0、max_hp=0、known=false，调用方据此显示未知而非阵亡。
        return {};
    }
    // 红方编号走 red_robots，否则走 blue_robots；IsRedRobotId 统一处理百位规则。
    const RobotStatus &robot = RoboGo::app::team_util::IsRedRobotId(robot_id)
                                       // 三元续行：取红方机器人数组。
                                       ? state.red_robots[index]
                                       // 三元续行：取蓝方机器人数组。
                                       : state.blue_robots[index];
    // 构造待返回快照，先保留默认 known=false。
    UnitHp result;
    // 复制当前生命值。
    result.hp = robot.health;
    // 复制最大生命值。
    result.max_hp = robot.max_health;
    // 上限大于 0 才认为血量数据有效，避免用 0 作分母或将未初始化状态误判为死亡。
    result.known = robot.max_health > 0;
    // 返回值快照，不暴露 State 中机器人对象的引用。
    return result;
}

/**
 * @brief 绘制指挥台中栏的战术地图并处理点击标记。
 * @param state 建筑、雷达和血量等只读数据。
 * @param texture 底图纹理句柄。
 * @param texture_size 底图尺寸，用于有效性检查。
 * @param terrain_texture 地形叠加纹理句柄。
 * @param terrain_texture_size 地形纹理尺寸。
 * @param size 已按 DPI 缩放的地图屏幕尺寸。
 */
void ShowTacticalMap(const State &state, ImTextureRef texture, const ImVec2 &texture_size,
                     // 参数续行：地形纹理与尺寸。
                     ImTextureRef terrain_texture, const ImVec2 &terrain_texture_size,
                     // 参数续行：地图窗口尺寸。
                     ImVec2 size);

/**
 * @brief 绘制哨兵页签的指令按钮网格。
 * @param dl 当前绘制列表；保留给页面级绘制，当前实现未直接使用。
 * @param p 网格左上角屏幕坐标。
 * @param width 网格总宽度。
 * @param c HUD 色板；保留以统一子模块接口。
 * @param s DPI 缩放。
 */
void DrawSentryTab(ImDrawList *dl, ImVec2 p, float width,
                   // 参数续行：配色与缩放。
                   const RoboGo::ui::hud::Colors &c, float s);

/**
 * @brief 绘制飞镖选靶、闸门和发射入口。
 * @param state 飞镖闸门/目标同步状态。
 * @param dl 当前窗口绘制列表，用于底部闸门文本。
 * @param p 网格左上角屏幕坐标。
 * @param width 网格总宽度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 */
void DrawDartTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                 // 参数续行：配色与缩放。
                 const RoboGo::ui::hud::Colors &c, float s);

/**
 * @brief 绘制空中系统监视信息；不提供可用的下行控制按钮。
 * @param state 雷达快照，用于读取约定槽位中的空中系统位置。
 * @param dl 当前窗口绘制列表。
 * @param p 内容左上角屏幕坐标。
 * @param width 区域宽度，用于右对齐“仅监视”徽标。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 */
void DrawAirTab(const State &state, ImDrawList *dl, ImVec2 p, float width,
                // 参数续行：配色与缩放。
                const RoboGo::ui::hud::Colors &c, float s);

/**
 * @brief 绘制左/右栏共用的四单位阵容块。
 * @param state 双方机器人状态和本车静态编号。
 * @param dl 当前窗口绘制列表。
 * @param p 区块左上角。
 * @param width 区块总宽度。
 * @param ally true=我方阵容，false=敌方阵容。
 * @param c HUD 色板。
 * @param team_color 该阵容的队色。
 * @param s DPI 缩放。
 */
void DrawRoster(const State &state, ImDrawList *dl, ImVec2 p, float width, bool ally,
                // 参数续行：配色、阵营色与缩放。
                const RoboGo::ui::hud::Colors &c, ImU32 team_color, float s);

/**
 * @brief 绘制基地/前哨建筑行及其首行控制徽标。
 * @param dl 当前窗口绘制列表。
 * @param p 区块左上角。
 * @param width 区块宽度。
 * @param buildings 已按敌我和红蓝绝对字段投影好的两行数据。
 * @param c HUD 色板。
 * @param team_color 血条颜色。
 * @param mirror 是否按敌方右栏镜像布局。
 * @param s DPI 缩放。
 * @return 建筑区块结束处的绝对 Y 坐标，供调用方继续纵向排版。
 */
float DrawBuildings(ImDrawList *dl, ImVec2 p, float width,
                    // 参数续行：建筑信息数组。
                    const std::array<BuildingInfo, 2> &buildings,
                    // 参数续行：配色、阵营色、镜像与缩放。
                    const RoboGo::ui::hud::Colors &c, ImU32 team_color, bool mirror, float s);

/**
 * @brief 总装左栏：我方阵容、建筑、资源摘要和现场图传。
 * @param state 比赛与图传之外的状态数据。
 * @param video_texture 现场画面纹理。
 * @param video_size 视频源尺寸。
 * @param video_ready 是否有近期有效帧。
 * @param video_inverted 是否旋转 180°。
 * @param layout 已计算的三栏布局。
 * @param dl 当前窗口绘制列表。
 * @param c HUD 色板。
 * @param ours 我方队色。
 * @param theirs 敌方队色；本函数保留统一接口，当前左栏主要使用 ours。
 * @param s DPI 缩放。
 */
void DrawLeftColumn(const State &state, ImTextureRef video_texture, const ImVec2 &video_size,
                    // 参数续行：图传就绪与翻转标记。
                    bool video_ready, bool video_inverted, const Layout &layout, ImDrawList *dl,
                    // 参数续行：布局、绘制列表、配色与缩放。
                    const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);

/**
 * @brief 绘制中栏 KPI 卡。
 * @param state 控制度、伤害、单位血量和经济快照。
 * @param dl 当前窗口绘制列表。
 * @param p 卡片左上角。
 * @param width 卡片宽度。
 * @param height 卡片高度。
 * @param c HUD 色板。
 * @param ours 我方控制度带颜色。
 * @param theirs 敌方控制度带颜色。
 * @param s DPI 缩放。
 */
void DrawKpi(const State &state, ImDrawList *dl, ImVec2 p, float width, float height,
             // 参数续行：配色、双方颜色与缩放。
             const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);

/**
 * @brief 绘制中栏最近事件列表。
 * @param state 系统日志和车辆日志。
 * @param dl 当前窗口绘制列表。
 * @param p 列表左上角。
 * @param width 预留列表宽度。
 * @param height 可用高度，超出的行不绘制。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 */
void DrawEvents(const State &state, ImDrawList *dl, ImVec2 p, float width, float height,
                // 参数续行：配色与缩放。
                const RoboGo::ui::hud::Colors &c, float s);

/**
 * @brief 绘制关键机制状态及能量机关激活确认入口。
 * @param state 能量机关、飞镖、哨兵姿态和基地状态。
 * @param mqtt_client 保留的客户端参数；实际发送统一走 CommandActions。
 * @param dl 当前窗口绘制列表。
 * @param p 卡片左上角。
 * @param width 卡片宽度。
 * @param height 卡片高度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 */
void DrawMechanisms(const State &state, RoboGo::io::MqttClient &mqtt_client,
                    // 参数续行：绘制列表与位置宽高。
                    ImDrawList *dl, ImVec2 p, float width, float height,
                    // 参数续行：配色与缩放。
                    const RoboGo::ui::hud::Colors &c, float s);

/**
 * @brief 总装右栏：敌方阵容、镜像建筑和指挥指令区。
 * @param state 比赛状态和指令回执。
 * @param layout 已计算的三栏布局。
 * @param dl 当前窗口绘制列表。
 * @param c HUD 色板。
 * @param ours 我方队色，用于把敌方控制的建筑显示为我方控制。
 * @param theirs 敌方队色。
 * @param s DPI 缩放。
 */
void DrawRightColumn(const State &state, const Layout &layout, ImDrawList *dl,
                     // 参数续行：配色、双方颜色与缩放。
                     const RoboGo::ui::hud::Colors &c, ImU32 ours, ImU32 theirs, float s);

}  // namespace RoboGo::panel::detail
