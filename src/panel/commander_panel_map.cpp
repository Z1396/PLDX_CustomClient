// commander_panel_map.cpp：指挥台战术地图（底图、地形层、建筑、雷达单位、标记与点击）。
//
// 布局与坐标：地图使用 280×150 dm 的绝对场地坐标，原点在场地地图左上角。
// 建筑锚点、雷达目标、悬停坐标和本地标记都通过 x/280*map_width、y/150*map_height
// 映射到当前屏幕矩形；不随己方阵营翻转，也不在本层旋转。
// 绘制顺序：纯色底 → 有效底图与暗化层 → M 键控制的地形层 → 边框/网格 →
// 基地和前哨 → 雷达机器人及血条 → 本地点击标记 → 悬停准星和坐标。
// 交互数据流：InvisibleButton 提供 hover/click；左键把 clamp 后的 dm 坐标交给
// CommandActions::MapMarker(x,y,true)，即包含哨兵，并记录 8 秒本地渐隐反馈。
// 不变量：地图比例由总装处保持；(0,0) 雷达点视为未定位；GlobalUnitStatus 缺失时
// 不画建筑；纹理句柄和尺寸无效时不贴图；本文件不拥有纹理、不写回 State。
#include "commander_panel_internal.hpp"
// Alpha：建筑和标记的半透明颜色。
#include "commander_panel_controls.hpp"

// ImGui 立即模式窗口、InvisibleButton 和输入接口。
#include "imgui.h"
// ImGui 内部字体/文本相关能力。
#include "imgui_internal.h"
// IsRedRobotId/RadarRobotIds/WeAreRed：阵营与雷达槽位顺序。
#include "app/team_util.hpp"
// CommandActions::MapMarker：统一地图指令出口。
#include "io/command_actions.hpp"
// is_terrain_overlay_enabled：读取 M 键地形层开关。
#include "keyboard_mouse_state_manager.hpp"
// RatioOf：建筑和单位血量比例。
#include "ui/format_utils.hpp"
// HUD 文本辅助。
#include "ui/hud_primitives.hpp"
// 队伍色、警告色和边框等主题令牌。
#include "ui/theme.hpp"

namespace RoboGo::panel::detail {

// 按完整机器人编号判断红蓝。
using RoboGo::app::team_util::IsRedRobotId;
// 按己方视角生成雷达条目对应的机器人 ID 顺序。
using RoboGo::app::team_util::RadarRobotIds;
// 读取己方阵营。
using RoboGo::app::team_util::WeAreRed;
// HUD 文本绘制。
using RoboGo::ui::hud::AddText;
// 安全计算当前/最大血量比例。
using RoboGo::ui::RatioOf;
// GetUnitHp：按编号读取本地队伍数组中的血量。
using RoboGo::panel::detail::GetUnitHp;
// UnitHp：血量快照类型。
using RoboGo::panel::detail::UnitHp;

// ---------------- 战术地图锚点与本地标记 ----------------

/**
 * @brief 战术地图上一个固定建筑锚点。
 * @note x/y 为场地 dm 坐标（原点在地图左上角），绘制时按 kMapWidthDm/kMapHeightDm 线性映射。
 * @note red_side 表示该锚点位于红方半场（不是“当前视角的我方”）；阵营配色与控制状态另行判断。
 */
struct MapAnchor {
    // 场地 X，单位 dm，范围 0~280。
    float x;
    // 场地 Y，单位 dm，范围 0~150。
    float y;
    // 锚点名称，直接显示在建筑标记上方。
    const char *label;
    // 是否属于红方半场；用于选择绝对红蓝血量字段和队伍色。
    bool red_side;
};

// 两个基地在 280×150 dm 场地里的固定坐标（沿用项目原设计，勿按视觉稿改动）。
constexpr MapAnchor kBases[2] = {{22.0f, 27.0f, "红基地", true}, {256.0f, 122.0f, "蓝基地", false}};
// 两个前哨站的固定坐标；与 kBases 同属绝对场地坐标，不随己方阵营翻转。
constexpr MapAnchor kOutposts[2] = {{29.0f, 78.0f, "红前哨", true}, {249.0f, 76.0f, "蓝前哨", false}};

/**
 * @brief 返回小地图底图的 UV 范围。
 * @param texture_size 底图原始尺寸；当前完整场地纹理不需要裁剪，因此未使用。
 * @return 左上角 (0,0)、右下角 (1,1) 的 UV 对。
 * @note 保留 texture_size 形参是为了将来若底图带留白，可在这里统一裁切而不必改所有调用点。
 */
std::pair<ImVec2, ImVec2> MapUvRect(const ImVec2 &texture_size) {
    // 显式标记形参未使用，避免编译警告；不改变接口。
    (void) texture_size;
    // 使用整张纹理，不做镜像、旋转或像素边距裁剪。
    return {ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f)};
}

// 本地点击标记的瞬时状态：坐标 + 时间戳；valid=false 表示当前没有标记。
// x/y 为点击换算后 clamp 到 [0,kMapWidthDm]/[0,kMapHeightDm] 的 dm 坐标，time 用于 8 秒渐隐计时。
struct LocalMarker {
    // 当前是否存在可绘制的本地标记。
    bool valid = false;
    // 最近点击的场地 X（dm）。
    float x = 0.0f;
    // 最近点击的场地 Y（dm）。
    float y = 0.0f;
    // 最近点击时间，使用单调时钟避免系统时间调整影响淡出。
    std::chrono::steady_clock::time_point time{};
};

// 指挥台地图唯一的本地标记；跨帧保留，但不进入 State、不参与业务判断。
LocalMarker g_local_marker;

/**
 * @brief 画一个菱形建筑标记、控制中心点、摧毁叉、名称和血量百分比。
 * @param draw_list 当前窗口绘制列表。
 * @param center 已映射到屏幕的菱形中心。
 * @param label 建筑名称。
 * @param hp 当前血量；0 时额外画红叉。
 * @param max_hp 最大血量，用于计算百分比（基地 10000、前哨 1000）。
 * @param side_color 建筑所属半场的队伍色。
 * @param control_color 控制状态中心点颜色。
 * @param has_control 是否绘制控制中心点；false 时不画。
 * @param scale DPI 缩放。
 * @note 文字绘制前后临时 PushFont/PopFont，避免影响调用方后续文本字号。
 */
void DrawBuildingMarker(ImDrawList *draw_list, ImVec2 center, const char *label, uint32_t hp, uint32_t max_hp,
                        // 参数续行：占据点绘制配色与尺寸参数。
                        ImU32 side_color, ImU32 control_color, bool has_control, float scale) {
    // 菱形外接半径，随 DPI 缩放。
    const float radius = 9.0f * scale;
    // 所属队伍色的低 alpha 填充。
    const ImU32 fill = Alpha(side_color, 46);
    // 按上、右、下、左顺序构造四个顶点。
    const ImVec2 points[4] = {
            // 参数续行：菱形顶点续行。
            ImVec2(center.x, center.y - radius), ImVec2(center.x + radius, center.y),
            // 参数续行：菱形顶点续行。
            ImVec2(center.x, center.y + radius), ImVec2(center.x - radius, center.y),
    };
    // 画实心菱形。
    draw_list->AddConvexPolyFilled(points, 4, fill);
    // 画闭合菱形描边，线宽 2*scale。
    draw_list->AddPolyline(points, 4, side_color, 2.0f * scale, ImDrawFlags_Closed);
    // 有控制状态时在中心画控制色圆点；has_control 为 false 则跳过。
    if (has_control) draw_list->AddCircleFilled(center, 3.0f * scale, control_color);
    // hp==0 视为已摧毁，在菱形上叠加红色叉。
    if (hp == 0) {
        // 叉的左上到右下线段，端点缩进半径的 0.6 倍。
        draw_list->AddLine(ImVec2(center.x - radius * 0.6f, center.y - radius * 0.6f),
                           // 参数续行：红方标记续行。
                           ImVec2(center.x + radius * 0.6f, center.y + radius * 0.6f),
                           // 参数续行：红方标记颜色与线宽。
                           RoboGo::ui::kTeamRed, 2.0f * scale);
        // 叉的左下到右上线段。
        draw_list->AddLine(ImVec2(center.x - radius * 0.6f, center.y + radius * 0.6f),
                           // 参数续行：红方标记续行。
                           ImVec2(center.x + radius * 0.6f, center.y - radius * 0.6f),
                           // 参数续行：红方标记颜色与线宽。
                           RoboGo::ui::kTeamRed, 2.0f * scale);
    }
    // 临时使用 12px 字体绘制建筑文字。
    ImGui::PushFont(ImGui::GetFont(), 12);
    // 测量名称尺寸，以便水平居中于锚点。
    const ImVec2 label_size = ImGui::CalcTextSize(label);
    // 名称放在菱形上方，底边与菱形顶点间隔 2*scale。
    draw_list->AddText(ImVec2(center.x - label_size.x * 0.5f, center.y - radius - label_size.y - 2.0f * scale),
                       // 参数续行：阵营色与标签。
                       side_color, label);
    // 血量百分比文本缓冲区。
    char hp_text[16];
    // RatioOf 得到比例，乘 100 后加 0.5 并转 int，实现四舍五入到整数百分比。
    std::snprintf(hp_text, sizeof(hp_text), "%d%%", static_cast<int>(RatioOf(hp, max_hp) * 100.0f + 0.5f));
    // 测量百分比文本宽度。
    const ImVec2 hp_size = ImGui::CalcTextSize(hp_text);
    // 百分比放在菱形下方 2*scale 处并水平居中。
    draw_list->AddText(ImVec2(center.x - hp_size.x * 0.5f, center.y + radius + 2.0f * scale),
                       // 参数续行：文本颜色与血量文本。
                       RoboGo::ui::kTextSecondary, hp_text);
    // 恢复调用方原字体/字号。
    ImGui::PopFont();
}

/**
 * @brief 绘制战术地图并处理左键点击标记。
 * @param state 全局建筑状态、雷达信息和机器人血量。
 * @param texture 底图纹理句柄。
 * @param texture_size 底图尺寸。
 * @param terrain_texture 地形叠加纹理句柄。
 * @param terrain_texture_size 地形纹理尺寸。
 * @param size 地图屏幕尺寸，单位像素。
 * @note 本函数每帧由指挥台中栏调用；发送不要求先进入小地图标记模式，
 *       但实际发布仍受 CommandService 的 MapClickCmd 校验和 3 秒策略限制。
 */
void ShowTacticalMap(const State &state,
                     // 参数续行：地图纹理与尺寸。
                     ImTextureRef texture, const ImVec2 &texture_size,
                     // 参数续行：地形纹理与尺寸。
                     ImTextureRef terrain_texture, const ImVec2 &terrain_texture_size,
                     // 参数续行：地图窗口尺寸。
                     ImVec2 size) {
    // 当前 DPI 缩放，用于圆点、线宽、字体位置等。
    const float scale = ImGui::GetScale();
    // 己方是否红方，决定 ours/theirs 以及 base/shield 的相对读取。
    const bool we_red = WeAreRed(state);
    // 我方队色。
    const ImU32 ours = we_red ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue;
    // 敌方队色。
    const ImU32 theirs = we_red ? RoboGo::ui::kTeamBlue : RoboGo::ui::kTeamRed;

    // PushID 与 PopID 为这个 InvisibleButton 建立局部 ID 作用域，避免其他地图控件冲突。
    ImGui::PushID("CommanderMap");
    // 用不可见按钮覆盖整个地图，提供 hover、点击和 item rect。
    ImGui::InvisibleButton("map_area", size);
    // 结束局部 ID 作用域。
    ImGui::PopID();

    // 使用当前窗口绘制列表；按钮只负责交互，所有外观由本函数自绘。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    // 取按钮矩形左上角，作为地图屏幕原点。
    const ImVec2 map_min = ImGui::GetItemRectMin();
    // 取按钮矩形右下角。
    const ImVec2 map_max = ImGui::GetItemRectMax();
    // 使用调用方给定的宽高做坐标归一化，与 item rect 保持一致。
    const float map_width = size.x;
    // 地图屏幕高度。
    const float map_height = size.y;

    // 先铺深色圆角底，纹理缺失时也不会透明。
    draw_list->AddRectFilled(map_min, map_max, kBg, 6.0f * scale);
    // 只有底图句柄有效且尺寸为正时才贴图；尺寸检查防止无效纹理资源。
    if (texture.GetTexID() != ImTextureID_Invalid && texture_size.x > 0.0f && texture_size.y > 0.0f) {
        // 取当前底图 UV；纹理尺寸参数目前不产生裁切。
        const auto [uv_min, uv_max] = MapUvRect(texture_size);
        // 将完整底图拉伸到地图矩形；总装处已保持 280:150 比例。
        draw_list->AddImage(texture, map_min, map_max, uv_min, uv_max);
        // 叠加暗色半透明层，提高雷达点、建筑和文字的可读性。
        draw_list->AddRectFilled(map_min, map_max, IM_COL32(8, 16, 24, 96));
        // 地形层仅在 M 键开启、句柄有效且尺寸为正时绘制。
        if (is_terrain_overlay_enabled() && terrain_texture.GetTexID() != ImTextureID_Invalid
            // 条件续行：地形纹理尺寸有效。
            && terrain_texture_size.x > 0.0f && terrain_texture_size.y > 0.0f) {
            // 地形层同样铺满矩形，UV 为整幅；白色 modulate 的 alpha=90 控制叠加透明度。
            draw_list->AddImage(terrain_texture, map_min, map_max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                // 参数续行：地形叠加透明度。
                                IM_COL32(255, 255, 255, 90));
        }
    }
    // 在最外层画 1px 地图边框，圆角与底色一致。
    draw_list->AddRect(map_min, map_max, RoboGo::ui::kBorder, 6.0f * scale, 1.0f, ImDrawFlags_None);

    // 参考网格：横向 4 等分，只画内部 3 条竖线。
    for (int i = 1; i < 4; ++i) {
        // X = 左边 + 总宽*i/4；使用 float 避免整数除法。
        const float x = map_min.x + map_width * static_cast<float>(i) / 4.0f;
        // 从地图顶边到底边画低 alpha 竖线。
        draw_list->AddLine(ImVec2(x, map_min.y), ImVec2(x, map_max.y), IM_COL32(255, 255, 255, 14), 1.0f);
    }
    // 纵向 3 等分，只画内部 2 条横线。
    for (int i = 1; i < 3; ++i) {
        // Y = 顶边 + 总高*i/3。
        const float y = map_min.y + map_height * static_cast<float>(i) / 3.0f;
        // 从左到右画低 alpha 横线。
        draw_list->AddLine(ImVec2(map_min.x, y), ImVec2(map_max.x, y), IM_COL32(255, 255, 255, 14), 1.0f);
    }

    // 仅在收到 GlobalUnitStatus 时绘制建筑，避免把缺失数据当成真实 0 血建筑。
    if (state.global_unit_status.has_value()) {
        // 取得建筑状态只读引用。
        const auto &unit = *state.global_unit_status;
        // 遍历红、蓝两个固定基地锚点。
        for (const MapAnchor &anchor : kBases) {
            // anchor.red_side==we_red 表示该基地是己方基地。
            const bool own = anchor.red_side == we_red;
            // 己方读 base_health，敌方读 enemy_base_health；后者本身已是相对敌方语义。
            const uint32_t hp = own ? unit.base_health() : unit.enemy_base_health();
            // 同样按 own 选择己方/敌方基地护罩字段。
            const uint32_t shield = own ? unit.base_shield() : unit.enemy_base_shield();
            // 默认控制点为中性灰；shield==0 时不画点，此颜色不会被使用。
            ImU32 control_color = RoboGo::ui::kTextSecondary;
            // 己方基地：1=我方完全控制，2=敌方临时控制。
            if (own) control_color = shield == 1 ? ours : (shield == 2 ? theirs : RoboGo::ui::kTextSecondary);
            // 敌方基地：1=敌方完全控制，2=我方临时控制，颜色相对我方反转。
            else control_color = shield == 1 ? theirs : (shield == 2 ? ours : RoboGo::ui::kTextSecondary);
            // 场地 dm 坐标线性映射到屏幕：X 除 280，Y 除 150。
            const ImVec2 center(map_min.x + anchor.x / kMapWidthDm * map_width,
                                // 参数续行：锚点地图 Y 坐标。
                                map_min.y + anchor.y / kMapHeightDm * map_height);
            // 画基地标记；最大血量按 10000，shield!=0 时显示中心控制点。
            DrawBuildingMarker(draw_list, center, anchor.label, hp, 10000,
                               // 三元续行：按阵营取颜色。
                               anchor.red_side ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue,
                               // 参数续行：占据点绘制参数。
                               control_color, shield != 0, scale);
        }
        // 遍历红、蓝前哨；前哨血量/状态字段是绝对红蓝，不使用 own/enemy 相对字段。
        for (const MapAnchor &anchor : kOutposts) {
            // 红方锚点读 outpost_r，蓝方锚点读 outpost_b。
            const uint32_t hp = anchor.red_side ? unit.outpost_r_health() : unit.outpost_b_health();
            // 状态同样按绝对红蓝选择。
            const uint32_t status = anchor.red_side ? unit.outpost_r_status() : unit.outpost_b_status();
            // 未知状态默认中性灰。
            ImU32 control_color = RoboGo::ui::kTextSecondary;
            // status 1/2 都是我方控制（完全/临时）。
            if (status == 1 || status == 2) control_color = ours;
            // status 3/4 都是敌方控制（临时/完全）。
            else if (status == 3 || status == 4) control_color = theirs;
            // 前哨锚点从 dm 映射到屏幕，不随阵营翻转。
            const ImVec2 center(map_min.x + anchor.x / kMapWidthDm * map_width,
                                // 参数续行：锚点地图 Y 坐标。
                                map_min.y + anchor.y / kMapHeightDm * map_height);
            // 画前哨标记；最大血量 1000，status!=0 时显示控制点。
            DrawBuildingMarker(draw_list, center, anchor.label, hp, 1000,
                               // 三元续行：按阵营取颜色。
                               anchor.red_side ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue,
                               // 参数续行：占据点绘制参数。
                               control_color, status != 0, scale);
        }
    }

    // 仅在收到 RadarInfoToClient 时绘制机器人。
    if (state.radar_info_to_client.has_value()) {
        // 取得雷达 repeated 信息的只读引用。
        const auto &radar = *state.radar_info_to_client;
        // radar 条目按 RadarRobotIds 的顺序与本机视角对齐；具体红蓝排序由工具函数统一处理。
        const std::vector<uint32_t> ids = RadarRobotIds(state, we_red);
        // 遍历雷达条目和 ID 列表的较小长度，尾部越界条目直接忽略。
        for (int i = 0; i < radar.robots_info_size() && i < static_cast<int>(ids.size()); ++i) {
            // 取第 i 个雷达目标信息。
            const auto &info = radar.robots_info(i);
            // (0,0) 视为无有效坐标（雷达未捕获），跳过该单位，避免全部堆到地图左上角。
            if (info.target_pos_x() == 0 && info.target_pos_y() == 0) continue;
            // 取该槽位对应的完整机器人编号。
            const uint32_t robot_id = ids[i];
            // 单位颜色按编号百位判断绝对红蓝，而不是按“我方/敌方”推断。
            const ImU32 color = IsRedRobotId(robot_id) ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue;
            // 雷达坐标也是场地 dm，分别按 280/150 映射，强制转 float 避免整数除法。
            const ImVec2 center(map_min.x + static_cast<float>(info.target_pos_x()) / kMapWidthDm * map_width,
                                // 参数续行：目标位置地图 Y 坐标。
                                map_min.y + static_cast<float>(info.target_pos_y()) / kMapHeightDm * map_height);
            // 单位圆环半径 10*scale。
            const float radius = 10.0f * scale;
            // robot_id/100：0 为红方编号、1 为蓝方编号；与自己阵营一致时补一圈淡白高亮环。
            if (robot_id / 100 == (we_red ? 0u : 1u)) {
                // 白色环半径比主体大 3*scale，alpha=45，线宽 1.5*scale。
                draw_list->AddCircle(center, radius + 3.0f * scale, IM_COL32(255, 255, 255, 45), 0, 1.5f * scale);
            }
            // 先画队伍色半透明实心圆作为外圈。
            draw_list->AddCircleFilled(center, radius, Alpha(color, 70));
            // 再画深色内芯，形成环形视觉。
            draw_list->AddCircleFilled(center, radius - 3.0f * scale, IM_COL32(22, 26, 33, 255));
            // 画队伍色外描边。
            draw_list->AddCircle(center, radius, color, 0, 2.0f * scale);
            // is_high_light>0 表示雷达高亮/重点目标，额外加琥珀外圈。
            if (info.is_high_light() > 0) {
                // 金色圈半径再大 5*scale，避免与我方白环重叠。
                draw_list->AddCircle(center, radius + 5.0f * scale, RoboGo::ui::kWarning, 0, 1.5f * scale);
            }
            // 编号文本缓冲区。
            char id_text[8];
            // 只显示 robot_id%100，去掉红蓝百位。
            std::snprintf(id_text, sizeof(id_text), "%u", robot_id % 100);
            // 临时切换到 12px 字体。
            ImGui::PushFont(ImGui::GetFont(), 12);
            // 测量编号尺寸以居中。
            const ImVec2 id_size = ImGui::CalcTextSize(id_text);
            // 在圆心绘制编号，XY 都减去文本尺寸的一半。
            draw_list->AddText(ImVec2(center.x - id_size.x * 0.5f, center.y - id_size.y * 0.5f),
                               // 参数续行：文本颜色与编号文本。
                               RoboGo::ui::kTextPrimary, id_text);
            // 恢复字体。
            ImGui::PopFont();
            // 从本地机器人状态读取该编号血量；未知时 known=false。
            const UnitHp hp = GetUnitHp(state, robot_id);
            // 仅在血量数据已知时绘制小血条，未知不画空条冒充 0 血。
            if (hp.known) {
                // 血条左端位于圆心下 radius+2*scale，左右各 13*scale。
                const ImVec2 bar_min(center.x - 13.0f * scale, center.y + radius + 2.0f * scale);
                // 血条右端和下端，厚度 3*scale。
                const ImVec2 bar_max(center.x + 13.0f * scale, center.y + radius + 5.0f * scale);
                // 先画暗色血条底槽。
                draw_list->AddRectFilled(bar_min, bar_max, IM_COL32(40, 46, 58, 255), 1.5f * scale);
                // 已知且 hp>0 时才填充。
                if (hp.hp > 0) {
                    // 填充宽度按 hp/max_hp 比例计算。
                    const float fill = (bar_max.x - bar_min.x) * RatioOf(hp.hp, hp.max_hp);
                    // 从左向右画队伍色血量。
                    draw_list->AddRectFilled(bar_min, ImVec2(bar_min.x + fill, bar_max.y), color, 1.5f * scale);
                }
            }
        }
    }

    // 本地标记生命周期 8 秒：前 6 秒不透明，最后 2 秒线性渐隐，到点自动清除。
    if (g_local_marker.valid) {
        // 计算距上次点击的单调时钟时长。
        const auto age = std::chrono::steady_clock::now() - g_local_marker.time;
        // 超过 8 秒后标记失效。
        if (age > std::chrono::seconds(8)) {
            // 清 valid，后续帧不再进入绘制。
            g_local_marker.valid = false;
        // 未过期时计算透明度并绘制。
        } else {
            // 默认完全不透明。
            float alpha = 1.0f;
            // 年龄超过 6 秒进入最后 2 秒淡出区间。
            if (age > std::chrono::seconds(6)) {
                // age-6s 的毫秒 count 除以 2000ms，得到 0→1 的消退进度，再用 1 减。
                alpha = 1.0f - static_cast<float>((age - std::chrono::seconds(6)).count()) / 2000.0f;
                // 限制到 [0,1]，防止时钟精度或边界造成越界 alpha。
                alpha = std::clamp(alpha, 0.0f, 1.0f);
            }
            // 浮点透明度转 0~255 的整数 alpha。
            const int a = static_cast<int>(alpha * 255.0f);
            // 本地标记的 dm 坐标按与建筑/雷达完全相同的方式映射。
            const ImVec2 center(map_min.x + g_local_marker.x / kMapWidthDm * map_width,
                                // 参数续行：本地标记地图 Y 坐标。
                                map_min.y + g_local_marker.y / kMapHeightDm * map_height);
            // 画中心实心点。
            draw_list->AddCircleFilled(center, 4.0f * scale, Alpha(RoboGo::ui::kWarning, a));
            // 画外圈，透明度减半。
            draw_list->AddCircle(center, 8.0f * scale, Alpha(RoboGo::ui::kWarning, a / 2), 0, 1.5f * scale);
            // 画水平十字线，左右各 12*scale。
            draw_list->AddLine(ImVec2(center.x - 12.0f * scale, center.y), ImVec2(center.x + 12.0f * scale, center.y),
                               // 参数续行：警告色与线宽。
                               Alpha(RoboGo::ui::kWarning, a), 1.0f);
            // 画垂直十字线，上下各 12*scale。
            draw_list->AddLine(ImVec2(center.x, center.y - 12.0f * scale), ImVec2(center.x, center.y + 12.0f * scale),
                               // 参数续行：警告色与线宽。
                               Alpha(RoboGo::ui::kWarning, a), 1.0f);
            // 坐标文本缓冲区。
            char text[48];
            // 显示 clamp 后本地坐标的整数部分。
            std::snprintf(text, sizeof(text), "标记 %d,%d", static_cast<int>(g_local_marker.x),
                          // 参数续行：本地标记 Y 坐标调试输出。
                          static_cast<int>(g_local_marker.y));
            // 临时使用 12px 字体。
            ImGui::PushFont(ImGui::GetFont(), 12);
            // 文本放在中心右侧 12*scale，Y 上移 6*scale。
            draw_list->AddText(ImVec2(center.x + 12.0f * scale, center.y - 6.0f * scale),
                               // 参数续行：警告色与文本。
                               Alpha(RoboGo::ui::kWarning, a), text);
            // 恢复字体。
            ImGui::PopFont();
        }
    }

    // 悬停才画十字准线与 dm 坐标气泡；点击也只在 item hovered 时处理。
    if (ImGui::IsItemHovered()) {
        // 读取当前鼠标屏幕坐标。
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        // 横贯地图的水平线，Y 跟随鼠标。
        draw_list->AddLine(ImVec2(map_min.x, mouse.y), ImVec2(map_max.x, mouse.y), IM_COL32(255, 255, 255, 40), 1.0f);
        // 纵贯地图的垂直线，X 跟随鼠标。
        draw_list->AddLine(ImVec2(mouse.x, map_min.y), ImVec2(mouse.x, map_max.y), IM_COL32(255, 255, 255, 40), 1.0f);
        // 屏幕 X 反向换算为场地 X：相对位置/地图宽*280。
        const float map_x = (mouse.x - map_min.x) / map_width * kMapWidthDm;
        // 屏幕 Y 反向换算为场地 Y：相对位置/地图高*150。
        const float map_y = (mouse.y - map_min.y) / map_height * kMapHeightDm;
        // 悬停坐标文本缓冲区。
        char text[48];
        // 以整数附近的 %.0f 显示当前 dm 坐标；悬停本身不 clamp，离开场地前按钮不会 hover。
        std::snprintf(text, sizeof(text), "%.0f, %.0f", map_x, map_y);
        // 临时切换 12px 字体以测量和绘制气泡。
        ImGui::PushFont(ImGui::GetFont(), 12);
        // 测量坐标文本尺寸。
        const ImVec2 text_size = ImGui::CalcTextSize(text);
        // 气泡文字默认位于鼠标右下，偏移 12*scale/10*scale。
        const ImVec2 text_pos(mouse.x + 12.0f * scale, mouse.y + 10.0f * scale);
        // 画气泡深色底，四周留 4px/2px。
        draw_list->AddRectFilled(ImVec2(text_pos.x - 4.0f, text_pos.y - 2.0f),
                                 // 参数续行：标签背景位置。
                                 ImVec2(text_pos.x + text_size.x + 4.0f, text_pos.y + text_size.y + 2.0f),
                                 // 参数续行：标签背景颜色与圆角。
                                 IM_COL32(10, 13, 18, 210), 3.0f);
        // 画坐标文字。
        draw_list->AddText(text_pos, RoboGo::ui::kTextPrimary, text);
        // 恢复字体。
        ImGui::PopFont();
        // 仅在本帧左键按下时发送；IsMouseClicked 的默认重复模式由 ImGui 配置决定。
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            // 将 X 限制在 [0,280]，避免边界浮点误差产生越界协议坐标。
            const float clamped_x = std::clamp(map_x, 0.0f, kMapWidthDm);
            // 将 Y 限制在 [0,150]。
            const float clamped_y = std::clamp(map_y, 0.0f, kMapHeightDm);
            // 经统一动作门面立即下发 MapClickCmd；include_sentry=true 表示包含哨兵。
            // 未绑定客户端时门面直接返回；实际限频、校验和发布由下层既有服务处理。
            RoboGo::io::CommandActions::Default().MapMarker(clamped_x, clamped_y, true);
            // 无论底层是否因限频/未连接而暂缓发布，都记录本地点击反馈；该标记不代表服务端回执。
            g_local_marker.valid = true;
            // 保存 clamp 后的 X，保证反馈点不越出地图。
            g_local_marker.x = clamped_x;
            // 保存 clamp 后的 Y。
            g_local_marker.y = clamped_y;
            // 记录点击时刻，驱动 8 秒生命周期。
            g_local_marker.time = std::chrono::steady_clock::now();
        }
    }
}

}  // namespace RoboGo::panel::detail
