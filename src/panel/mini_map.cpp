// mini_map.cpp：战场小地图面板实现。
//
// 布局：独立无边框浮动窗口，InvisibleButton 覆盖整个窗口作为交互区；地图内容
// 从 GetWindowPos() 到 GetWindowPos()+GetWindowSize()，外框画在内容矩形之外。
// 坐标数据流：雷达目标与点击位置共用 280×150 的场地逻辑坐标；绘制时
// screen = view.min + map/kMapSize*view.size，点击时执行逆变换。
// 图层：纯色底 → 有效底图 → 暗化层 → M 键控制的地形层 → 内/外边框 →
// 雷达单位 → 本地标记 → 标记模式提示和准星。
// 交互不变量：阵营未知或无雷达消息时不画单位；(0,0) 视为未定位；只有标记模式、
// 悬停和左键同时成立才调用 send_map_marker；本地标记只表示点击反馈，不是发送回执。
// 2027 起不绘制哨兵路径；路径数据仍由协议层解析进 State，本文件不消费。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
// ImGui 窗口、绘图、输入和样式接口。
#include "imgui.h"
// ImGui 临时文本缓冲区等内部辅助。
#include "imgui_internal.h"
// [/pch-split]
// 本文件对应的 ShowMiniMap 声明。
#include "mini_map.hpp"
// is_marker_mode：标记模式开关；is_terrain_overlay_enabled：M 键地形层状态。
#include "keyboard_mouse_state_manager.hpp"
// WeAreRed、RadarRobotIds、IsRedRobotId：阵营判断和雷达槽位映射。
#include "app/team_util.hpp"
// 2027 统一颜色与视觉令牌。
#include "ui/theme.hpp"

// 无名命名空间：小地图内部常量、本地标记和辅助函数，不对外暴露符号。
namespace {

// 地图逻辑宽度，与雷达坐标系 X 范围一致，单位为场地地图坐标（协议数值按原单位使用）。
constexpr float kMapWidth = 280.0f;
// 地图逻辑高度，与雷达坐标系 Y 范围一致。
constexpr float kMapHeight = 150.0f;

// 2027 UI 改版：队色降饱和；外框降低 alpha，去掉刺眼红框；底图蒙层加深，
// 让灰白 CAD 底图与深色界面统一到同一套视觉语言。
// 红方单位描边。
constexpr ImU32 kTeamRedColor = RoboGo::ui::kTeamRed;
// 蓝方单位描边。
constexpr ImU32 kTeamBlueColor = RoboGo::ui::kTeamBlue;
// 红方圆环的半透明填充。
constexpr ImU32 kTeamRedFillColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamRed, 72);
// 蓝方圆环的半透明填充。
constexpr ImU32 kTeamBlueFillColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamBlue, 72);

// 贴图缺失时的深色底，保证地图区域不透明。
constexpr ImU32 kMapBackgroundColor = RoboGo::ui::kSurface0;
// 压暗底图的半透明蒙层。
constexpr ImU32 kMapOverlayColor = IM_COL32(8, 12, 18, 96);
// 己方红方时的内边框色。
constexpr ImU32 kMapInnerBorderRedColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamRed, 40);
// 己方蓝方时的内边框色。
constexpr ImU32 kMapInnerBorderBlueColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamBlue, 40);
// 阵营未知时的中性灰内边框。
constexpr ImU32 kMapInnerBorderUnknownColor = IM_COL32(170, 178, 190, 40);
// 己方红方时的外边框色。
constexpr ImU32 kMapOuterBorderRedColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamRed, 70);
// 己方蓝方时的外边框色。
constexpr ImU32 kMapOuterBorderBlueColor = RoboGo::ui::WithAlpha(RoboGo::ui::kTeamBlue, 70);
// 阵营未知时的中性灰外边框。
constexpr ImU32 kMapOuterBorderUnknownColor = IM_COL32(170, 178, 190, 70);
// 标记模式激活时，外边框改用警告色。
constexpr ImU32 kMapMarkerBorderColor = RoboGo::ui::kWarning;

// 单位圆环内芯色，形成“描边环 + 深色中心”的效果。
constexpr ImU32 kUnitCoreColor = RoboGo::ui::kSurface0;
// 单位编号文字色。
constexpr ImU32 kUnitTextColor = RoboGo::ui::kTextPrimary;
// 雷达高亮/重点目标的外圈颜色。
constexpr ImU32 kHighlightColor = RoboGo::ui::kWarning;

// 标记点相关配色：与“标记模式”边框同属警示语义，统一降饱和。
// 标记点坐标文字色。
constexpr ImU32 kMarkerPinTextColor = IM_COL32(232, 220, 196, 255);
// 标记模式顶部提示条底色。
constexpr ImU32 kMarkerHintBackground = IM_COL32(32, 28, 20, 210);
// 标记模式提示文字色。
constexpr ImU32 kMarkerHintTextColor = RoboGo::ui::kWarning;
// 标记模式悬停准星颜色。
constexpr ImU32 kMarkerCrosshairColor = RoboGo::ui::WithAlpha(RoboGo::ui::kWarning, 190);

// 标记点总保留时长：下发后留在地图上 8 秒。
constexpr auto kMarkerVisibleDuration = std::chrono::seconds(8);
// 最后 2 秒线性淡出，避免“点完就什么都不剩”。
constexpr auto kMarkerFadeDuration = std::chrono::seconds(2);

// 最近一次本地下发的标记点。放在小地图内部而不是放进 State：
// 它是纯 UI 反馈（“我刚才点的那一下发到哪了”），不参与业务判断，也不受网络线程影响。
struct LocalMapMarker {
    // 是否存在可绘制的本地标记。
    bool valid = false;
    // 地图逻辑 X，点击时保存并 clamp 到 0~kMapWidth。
    float map_x = 0.0f;
    // 地图逻辑 Y，点击时保存并 clamp 到 0~kMapHeight。
    float map_y = 0.0f;
    // 点击/下发时刻，使用 steady_clock 计算保留和淡出时间。
    std::chrono::steady_clock::time_point send_time{};
};

// 全局唯一的最近本地标记实例；跨帧保留，不随 State 更新。
LocalMapMarker g_local_map_marker;

/**
 * @brief 返回地图内边框颜色，未识别阵营时给中性灰。
 * @param team_known 是否已从机器人静态状态确认阵营。
 * @param is_red_team 己方是否红方；仅在 team_known 时有效。
 * @return 对应队伍或未知状态的边框色。
 */
ImU32 GetMapInnerBorderColor(bool team_known, bool is_red_team) {
    // 尚未确定己方阵营时不能盲目采用红/蓝。
    if (!team_known) {
        // 返回中性灰内边框。
        return kMapInnerBorderUnknownColor;
    }
    // 已知阵营：红方用红，否则用蓝。
    return is_red_team ? kMapInnerBorderRedColor : kMapInnerBorderBlueColor;
}

/**
 * @brief 返回地图外边框颜色，未识别阵营时给中性灰。
 * @param team_known 是否已确认阵营。
 * @param is_red_team 己方是否红方。
 * @return 对应队伍或未知状态的外边框色。
 */
ImU32 GetMapOuterBorderColor(bool team_known, bool is_red_team) {
    // 阵营未知时使用中性灰。
    if (!team_known) {
        // 返回未知状态外边框。
        return kMapOuterBorderUnknownColor;
    }
    // 已知阵营时返回红/蓝外边框。
    return is_red_team ? kMapOuterBorderRedColor : kMapOuterBorderBlueColor;
}

/**
 * @brief 返回小地图底图的 UV 矩形。
 * @param texture_size 底图尺寸；当前标准场地纹理无需裁切，因此未使用。
 * @return 整幅纹理的左上 (0,0) 和右下 (1,1)。
 * @note 2027 官方场地资源为完整无白边俯视图，UV 直接取满。旧图的像素裁切常量
 *       已不再需要；保留此函数便于集中管理未来可能的 UV 调整。
 */
std::pair<ImVec2, ImVec2> GetMiniMapUvRect(const ImVec2 &texture_size) {
    // 显式忽略纹理尺寸；整幅 UV 与尺寸无关。
    (void) texture_size;
    // 左上 → 右下，覆盖整张底图。
    return {ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f)};
}

}  // namespace

// 小地图绘制辅助函数的第二个无名命名空间；类型和函数仍只在本翻译单元可见。
namespace {

// 地图区域：屏幕坐标左上角与尺寸。
struct MapView {
    // 地图内容矩形左上角，也是坐标映射原点。
    ImVec2 min;
    // 地图内容矩形宽高（像素）。
    ImVec2 size;
};

// 小地图使用的两张纹理及其原始尺寸。
struct MapTextures {
    // 底图句柄。
    ImTextureRef base;
    // 底图原始像素尺寸，用于有效性检查。
    ImVec2 base_size;
    // 地形叠加层句柄。
    ImTextureRef terrain;
    // 地形层原始像素尺寸。
    ImVec2 terrain_size;
};

/**
 * @brief 绘制底色、底图、暗化层、地形层和内外边框。
 * @param draw_list 窗口内容绘制列表。
 * @param foreground_draw_list 前景绘制列表，用于把外边框放在最上层。
 * @param view 地图屏幕矩形。
 * @param textures 底图和地形纹理。
 * @param scale DPI 缩放。
 * @param terrain_enabled M 键是否开启地形层。
 * @param team_known 己方阵营是否已知。
 * @param is_red_team 己方是否红方。
 * @param marker_mode_active 标记模式是否激活；激活时外框使用警告色。
 * @note 地形层只在底图成功绘制后叠加；外边框位于内容矩形之外，不改变坐标映射。
 */
void DrawMapLayers(ImDrawList *draw_list, ImDrawList *foreground_draw_list, const MapView &view,
                   // 参数续行：地图纹理、缩放与地形开关。
                   const MapTextures &textures, float scale, bool terrain_enabled,
                   // 参数续行：阵营已知/红方与标记模式。
                   bool team_known, bool is_red_team, bool marker_mode_active) {
    // 地图内容左上角。
    const ImVec2 map_min = view.min;
    // 地图内容右下角由 min+size 计算。
    const ImVec2 map_max(view.min.x + view.size.x, view.min.y + view.size.y);

    // 外边框与内容之间的间隙，随 DPI 缩放。
    const float outer_border_gap = 3.0f * scale;
    // 外边框线宽，随 DPI 缩放。
    const float outer_border_thickness = 1.5f * scale;
    // 外边框左上角再向外扩 gap 和半个线宽，使完整描边位于内容区之外。
    const ImVec2 outer_border_min(map_min.x - outer_border_gap - outer_border_thickness * 0.5f,
                                  // 参数续行：外边框顶部位置。
                                  map_min.y - outer_border_gap - outer_border_thickness * 0.5f);
    // 外边框右下角同样向外扩展。
    const ImVec2 outer_border_max(map_max.x + outer_border_gap + outer_border_thickness * 0.5f,
                                  // 参数续行：外边框底部位置。
                                  map_max.y + outer_border_gap + outer_border_thickness * 0.5f);

    // 先铺不透明底色；底图缺失时这就是最终背景。
    draw_list->AddRectFilled(map_min, map_max, kMapBackgroundColor);
    // 底图句柄有效且宽高为正时才绘制，避免无效纹理。
    if (textures.base.GetTexID() != ImTextureID_Invalid
        // 条件续行：基础地图纹理尺寸有效。
        && textures.base_size.x > 0.0f && textures.base_size.y > 0.0f) {
        // 取整幅底图 UV。
        const auto [uv_min, uv_max] = GetMiniMapUvRect(textures.base_size);
        // 将底图贴满地图内容矩形。
        draw_list->AddImage(textures.base, map_min, map_max, uv_min, uv_max);
        // 叠加半透明暗色层，提升后续单位和文字对比度。
        draw_list->AddRectFilled(map_min, map_max, kMapOverlayColor);
        // 地形分层画在暗色蒙层之上，颜色才不会被压灰。叠加层自带 alpha、地面区域透明。
        // 还需同时满足 M 键开启、纹理有效和尺寸为正。
        if (terrain_enabled
            // 条件续行：地形纹理已加载。
            && textures.terrain.GetTexID() != ImTextureID_Invalid
            // 条件续行：地形纹理尺寸有效。
            && textures.terrain_size.x > 0.0f && textures.terrain_size.y > 0.0f) {
            // 整幅叠加地形纹理，modulate alpha=90 降低不透明度，避免高地颜色盖过底图。
            draw_list->AddImage(textures.terrain, map_min, map_max,
                                // 参数续行：地形纹理 UV 范围。
                                ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                // 参数续行：地形叠加透明度。
                                IM_COL32(255, 255, 255, 90));
        }
    }
    // 沿内容矩形画 1px 内边框，颜色表达己方阵营或未知状态。
    draw_list->AddRect(map_min, map_max, GetMapInnerBorderColor(team_known, is_red_team));
    // 外边框画在内容区之外的前景层，避免被底图或后续单位覆盖，也不改变点击坐标范围。
    foreground_draw_list->AddRect(outer_border_min, outer_border_max,
                                  // 三元续行：标记模式边框色。
                                  marker_mode_active ? kMapMarkerBorderColor
                                                     // 三元续行：常规状态边框色。
                                                     : GetMapOuterBorderColor(team_known, is_red_team),
                                  // 参数续行：边框参数。
                                  0.0f, outer_border_thickness, 0);
}

/**
 * @brief 绘制雷达单位：圆环、编号和可选高亮外圈。
 * @param state 雷达信息来源。
 * @param draw_list 窗口绘制列表。
 * @param view 地图屏幕矩形。
 * @param scale DPI 缩放。
 * @param team_known 己方阵营是否已知。
 * @param is_red_team 己方是否红方，用于 RadarRobotIds 的排序。
 * @note 雷达 repeated 条目顺序与 RadarRobotIds 对齐；坐标 (0,0) 跳过。
 */
void DrawUnits(const State &state, ImDrawList *draw_list, const MapView &view, float scale,
               // 参数续行：阵营已知与红方标记。
               bool team_known, bool is_red_team) {
    // 阵营未知时无法可靠解释编号，或尚无雷达消息时，直接不画单位。
    if (!team_known || !state.radar_info_to_client.has_value()) {
        // 提前返回，保持地图背景和边框可见。
        return;
    }
    // 取得雷达信息只读引用。
    const auto &radar_info = *state.radar_info_to_client;
    // 槽位映射集中在 team_util::RadarRobotIds（与指挥台一致），按我方红蓝决定排序。
    const std::vector<uint32_t> robot_ids = RoboGo::app::team_util::RadarRobotIds(state, is_red_team);

    // ImFormatStringToTempBuffer 输出的文本迭代器，供 AddText 的区间重载使用。
    const char *text_begin, *text_end;
    // 遍历雷达条目和 ID 列表的较小长度，忽略没有对应编号的尾部条目。
    for (int i = 0; i < radar_info.robots_info_size() && i < static_cast<int>(robot_ids.size()); ++i) {
        // 当前槽位的雷达目标。
        const auto &robot_info = radar_info.robots_info(i);
        // 当前槽位对应的完整机器人编号。
        const uint32_t robot_id = robot_ids[i];

        // X、Y 同时为 0 视为未定位，不画在场地角落。
        if (robot_info.target_pos_x() == 0 && robot_info.target_pos_y() == 0) {
            // 继续处理下一个雷达条目。
            continue;
        }

        // 场地 X → 屏幕 X：相对位置除以 280，再乘地图宽。
        const float screen_x = view.min.x + static_cast<float>(robot_info.target_pos_x()) / kMapWidth * view.size.x;
        // 场地 Y → 屏幕 Y：相对位置除以 150，再乘地图高。
        const float screen_y = view.min.y + static_cast<float>(robot_info.target_pos_y()) / kMapHeight * view.size.y;

        // 按完整编号判断绝对红蓝，而不是按当前雷达槽位的敌我位置推断。
        const bool is_red = RoboGo::app::team_util::IsRedRobotId(robot_id);
        // 选择单位描边色。
        const ImU32 unit_color = is_red ? kTeamRedColor : kTeamBlueColor;
        // 选择外圈半透明填充色。
        const ImU32 unit_fill_color = is_red ? kTeamRedFillColor : kTeamBlueFillColor;
        // 单位图标半径 10*scale。
        const float unit_radius = 10.0f * scale;
        // 圆心屏幕坐标。
        const ImVec2 unit_center(screen_x, screen_y);

        // 先画队伍色半透明实心圆，作为外圈。
        draw_list->AddCircleFilled(unit_center, unit_radius, unit_fill_color);
        // 再画较小的深色内芯，形成圆环。
        draw_list->AddCircleFilled(unit_center, unit_radius - 2.0f * scale, kUnitCoreColor);

        // is_high_light>0 表示被高亮（如被锁定），在外侧加金圈。
        if (robot_info.is_high_light() > 0) {
            // 金圈半径比主体大 3*scale，线宽 2*scale。
            draw_list->AddCircle(unit_center, unit_radius + 3.0f * scale, kHighlightColor, 0, 2.0f * scale);
        }
        // 最后画队伍色外描边。
        draw_list->AddCircle(unit_center, unit_radius, unit_color, 0, 2.0f * scale);

        // 生成只含编号末两位的文本；小于 100 原样，否则减去百位 100。
        ImFormatStringToTempBuffer(&text_begin, &text_end, "%d",
                                   // 三元续行：红方编号换算。
                                   robot_id < 100 ? robot_id : robot_id - 100);
        // 临时使用 12px 字体。
        ImGui::PushFont(ImGui::GetFont(), 12);
        // 测量编号文本尺寸。
        const ImVec2 text_size = ImGui::CalcTextSize(text_begin, text_end);
        // 以屏幕坐标为中心绘制编号。
        draw_list->AddText(ImVec2(screen_x - text_size.x / 2, screen_y - text_size.y / 2),
                           // 参数续行：单位文本颜色与文本范围。
                           kUnitTextColor, text_begin, text_end);
        // 恢复原字体。
        ImGui::PopFont();
    }
}

/**
 * @brief 绘制最近一次本地标记点，并在 8 秒生命周期后淡出/清除。
 * @param draw_list 窗口绘制列表。
 * @param view 地图屏幕矩形。
 * @param scale DPI 缩放。
 * @note 该点只表示本地点击位置，不等待服务端回执；坐标文本在右侧空间不足时翻到左侧。
 */
void DrawLocalMarker(ImDrawList *draw_list, const MapView &view, float scale) {
    // 从未点击或标记已被清除时不绘制。
    if (!g_local_map_marker.valid) {
        // 提前返回。
        return;
    }
    // 计算距点击时刻的时长。
    const auto marker_age = std::chrono::steady_clock::now() - g_local_map_marker.send_time;
    // 超过 8 秒后不再显示。
    if (marker_age > kMarkerVisibleDuration) {
        // 顺手复位 valid，避免每帧重复进入过期分支。
        g_local_map_marker.valid = false;
        // 本帧也不再绘制。
        return;
    }

    // 默认完全不透明。
    float alpha = 1.0f;
    // 最后 2 秒，即年龄超过 6 秒后开始淡出。
    if (marker_age > kMarkerVisibleDuration - kMarkerFadeDuration) {
        // 计算进入淡出阶段后的时长。
        const auto elapsed_in_fade = marker_age - (kMarkerVisibleDuration - kMarkerFadeDuration);
        // 1 - 已淡出时长/2 秒，得到从 1 降到 0 的透明度。
        alpha = 1.0f - static_cast<float>(elapsed_in_fade.count())
                        // 参数续行：标记淡出时长换算。
                        / static_cast<float>(kMarkerFadeDuration.count());
        // 夹到 [0,1]，防止边界误差产生非法颜色 alpha。
        alpha = std::clamp(alpha, 0.0f, 1.0f);
    }
    // 浮点透明度转 0~255。
    const int pin_alpha = static_cast<int>(alpha * 255.0f);
    // 本地标记 X 按 280 场地宽映射到屏幕。
    const float pin_x = view.min.x + g_local_map_marker.map_x / kMapWidth * view.size.x;
    // 本地标记 Y 按 150 场地高映射到屏幕。
    const float pin_y = view.min.y + g_local_map_marker.map_y / kMapHeight * view.size.y;
    // 标记圆心。
    const ImVec2 pin_center(pin_x, pin_y);
    // 标记点要“小到不挡地形”：地图只有 200 多像素高，大半径会盖住通道。
    // 半径取 2.5*scale，靠亮点和细准线表达位置，而不是靠大面积圆。
    const float pin_radius = 2.5f * scale;

    // 外层低透明度光晕，半径为点半径加 2*scale。
    draw_list->AddCircleFilled(pin_center, pin_radius + 2.0f * scale, IM_COL32(255, 176, 64, pin_alpha / 5));
    // 中心实心亮点。
    draw_list->AddCircleFilled(pin_center, pin_radius, IM_COL32(255, 176, 64, pin_alpha));
    // 细外圈描边。
    draw_list->AddCircle(pin_center, pin_radius + 1.5f * scale, IM_COL32(255, 214, 130, pin_alpha), 0, 1.0f * scale);
    // 水平准线，左右各 6*scale。
    draw_list->AddLine(ImVec2(pin_x - 6.0f * scale, pin_y), ImVec2(pin_x + 6.0f * scale, pin_y),
                       // 参数续行：标记图钉颜色与线宽。
                       IM_COL32(255, 214, 130, pin_alpha), 1.0f * scale);
    // 垂直准线，上下各 6*scale。
    draw_list->AddLine(ImVec2(pin_x, pin_y - 6.0f * scale), ImVec2(pin_x, pin_y + 6.0f * scale),
                       // 参数续行：标记图钉颜色与线宽。
                       IM_COL32(255, 214, 130, pin_alpha), 1.0f * scale);

    // 文本起止迭代器，供 ImGui 文本区间接口使用。
    const char *text_begin, *text_end;
    // 生成“标记 x,y”文本，数值截断为整数显示。
    ImFormatStringToTempBuffer(&text_begin, &text_end, "标记 %d,%d",
                               // 参数续行：本地标记地图 X 坐标。
                               static_cast<int>(g_local_map_marker.map_x),
                               // 参数续行：本地标记地图 Y 坐标。
                               static_cast<int>(g_local_map_marker.map_y));
    // 临时使用 12px 字体。
    ImGui::PushFont(ImGui::GetFont(), 12);
    // 测量标记文本宽度和高度。
    const ImVec2 pin_text_size = ImGui::CalcTextSize(text_begin, text_end);
    // 默认画在标记点右侧 7*scale。
    float pin_text_x = pin_x + 7.0f * scale;
    // 若文字右缘越过地图右边界，则翻到标记点左侧。
    if (pin_text_x + pin_text_size.x > view.min.x + view.size.x) {
        // 左移到点左侧，并留出同样的 7*scale 间距。
        pin_text_x = pin_x - 7.0f * scale - pin_text_size.x;
    }
    // 垂直方向以标记点为中心，并应用当前淡出 alpha。
    draw_list->AddText(ImVec2(pin_text_x, pin_y - pin_text_size.y * 0.5f),
                       // 参数续行：标记文本颜色与文本范围。
                       IM_COL32(255, 232, 190, pin_alpha), text_begin, text_end);
    // 恢复原字体。
    ImGui::PopFont();
}

/**
 * @brief 绘制标记模式顶部提示条，以及悬停时的十字准星和场地坐标。
 * @param draw_list 窗口绘制列表。
 * @param view 地图矩形。
 * @param scale DPI 缩放。
 * @param marker_mode_active 是否处于标记模式；false 时整个提示不画。
 * @note 准星只在 ImGui::IsItemHovered() 为真时绘制，因此不会超出当前地图交互项。
 */
void DrawMarkerHints(ImDrawList *draw_list, const MapView &view, float scale, bool marker_mode_active) {
    // 非标记模式不显示提示和准星。
    if (!marker_mode_active) {
        // 提前返回。
        return;
    }
    // 地图左上角。
    const ImVec2 map_min = view.min;
    // 地图右下角。
    const ImVec2 map_max(view.min.x + view.size.x, view.min.y + view.size.y);
    // 提示文本迭代器。
    const char *text_begin, *text_end;

    // 提示条高度为一行文字高加上下余量 6*scale。
    const float hint_height = ImGui::GetTextLineHeight() + 6.0f * scale;
    // 在地图顶部画半透明提示背景。
    draw_list->AddRectFilled(map_min, ImVec2(map_max.x, map_min.y + hint_height), kMarkerHintBackground);
    // 生成操作提示，明确点击和退出方式。
    ImFormatStringToTempBuffer(&text_begin, &text_end, "标记模式：点击地图下发坐标，在面板点\"退出\"结束");
    // 测量提示文本宽度。
    const ImVec2 hint_size = ImGui::CalcTextSize(text_begin, text_end);
    // 文本水平居中，Y 距地图顶部 3*scale。
    draw_list->AddText(ImVec2(map_min.x + (view.size.x - hint_size.x) * 0.5f, map_min.y + 3.0f * scale),
                       // 参数续行：提示文本颜色与文本范围。
                       kMarkerHintTextColor, text_begin, text_end);

    // 鼠标不在地图交互项上时不画准星。
    if (!ImGui::IsItemHovered()) {
        // 保留提示条，仅结束准星部分。
        return;
    }
    // 读取鼠标屏幕位置。
    const ImVec2 hover_pos = ImGui::GetIO().MousePos;
    // 画横贯地图的水平线。
    draw_list->AddLine(ImVec2(map_min.x, hover_pos.y), ImVec2(map_max.x, hover_pos.y), kMarkerCrosshairColor, 1.0f);
    // 画纵贯地图的垂直线。
    draw_list->AddLine(ImVec2(hover_pos.x, map_min.y), ImVec2(hover_pos.x, map_max.y), kMarkerCrosshairColor, 1.0f);
    // 悬停 X 反映射为场地 X。
    const float hover_map_x = (hover_pos.x - map_min.x) / view.size.x * kMapWidth;
    // 悬停 Y 反映射为场地 Y。
    const float hover_map_y = (hover_pos.y - map_min.y) / view.size.y * kMapHeight;
    // 生成整数坐标提示。
    ImFormatStringToTempBuffer(&text_begin, &text_end, "%d,%d",
                               // 参数续行：悬停地图 X 坐标。
                               static_cast<int>(hover_map_x), static_cast<int>(hover_map_y));
    // 在鼠标右下方 8*scale/6*scale 处绘制坐标。
    draw_list->AddText(ImVec2(hover_pos.x + 8.0f * scale, hover_pos.y + 6.0f * scale),
                       // 参数续行：标记图钉文本颜色与文本范围。
                       kMarkerPinTextColor, text_begin, text_end);
}

/**
 * @brief 处理标记模式下的一次点击：屏幕坐标转地图坐标、发送并记录本地反馈。
 * @param mqtt_client 实际发送地图标记的客户端。
 * @param view 地图屏幕矩形。
 * @note 发送函数使用未 clamp 的 map_x/map_y；本地显示坐标会 clamp。正常 hover 点击
 *       位于地图矩形内，反向换算本应在范围内，clamp 只是浮点边界保护。
 *       发送成功与否由网络/指令层记录，本函数不等待回执。
 */
void HandleMarkerClick(RoboGo::io::MqttClient &mqtt_client, const MapView &view) {
    // 读取点击时的鼠标屏幕坐标。
    const ImVec2 mouse_pos = ImGui::GetIO().MousePos;
    // 屏幕 X → 场地 X。
    const float map_x = (mouse_pos.x - view.min.x) / view.size.x * kMapWidth;
    // 屏幕 Y → 场地 Y。
    const float map_y = (mouse_pos.y - view.min.y) / view.size.y * kMapHeight;

    // 经既有发送入口下发地图坐标；限频、校验和连接状态由下层处理。
    send_map_marker(mqtt_client, map_x, map_y);

    // 立即显示本地标记，让操作手看到点击位置。
    g_local_map_marker.valid = true;
    // 本地显示 X 限制在 0~280。
    g_local_map_marker.map_x = std::clamp(map_x, 0.0f, kMapWidth);
    // 本地显示 Y 限制在 0~150。
    g_local_map_marker.map_y = std::clamp(map_y, 0.0f, kMapHeight);
    // 记录点击时刻，用于 8 秒后自动淡出。
    g_local_map_marker.send_time = std::chrono::steady_clock::now();
}

}  // namespace

/**
 * @brief 创建小地图窗口并组织图层、单位、标记和点击交互。
 * @param state 雷达和机器人静态状态。
 * @param mqtt_client 标记点击时用于发送坐标。
 * @param mini_map_texture_ref 底图句柄。
 * @param mini_map_texture_size 底图尺寸。
 * @param mini_map_terrain_texture_ref 地形层句柄。
 * @param mini_map_terrain_texture_size 地形层尺寸。
 */
void ShowMiniMap(const State &state,
                 // 标记模式点击时传给 send_map_marker。
                 RoboGo::io::MqttClient &mqtt_client,
                 // 底图纹理句柄按值传入。
                 const ImTextureRef mini_map_texture_ref,
                 // 底图原始像素尺寸。
                 const ImVec2 &mini_map_texture_size,
                 // 地形叠加层句柄。
                 const ImTextureRef mini_map_terrain_texture_ref,
                 // 地形层原始像素尺寸。
                 const ImVec2 &mini_map_terrain_texture_size) {
    // 无导航、无装饰、不可移动、无背景、不保存窗口设置；背景由地图图层自绘。
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          // 窗口标志续行：禁用移动与背景。
                                          | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground
                                          // 窗口标志续行：不保存设置。
                                          | ImGuiWindowFlags_NoSavedSettings;
    // 取消窗口内边距，让地图内容铺满窗口。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));

    // Begin 返回 false 表示窗口被折叠/裁剪而不需要继续绘制；仍必须 End 并恢复样式。
    if (!ImGui::Begin("MiniMap", nullptr, window_flags)) {
        // 恢复 WindowPadding，避免提前 return 污染后续窗口。
        ImGui::PopStyleVar();
        // 与成功路径一样调用 End，配对本次 Begin。
        ImGui::End();
        // 本帧不再绘制地图内容。
        return;
    }

    // 当前窗口内容绘制列表。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    // 前景绘制列表用于外边框，避免被窗口内图层覆盖。
    ImDrawList *foreground_draw_list = ImGui::GetForegroundDrawList();
    // DPI 缩放用于单位、线宽、间距和文字位置。
    const float scale = ImGui::GetScale();

    // 组装地图视图：窗口位置即内容左上角，窗口尺寸即地图尺寸。
    MapView view;
    // 记录小地图窗口左上角，供坐标换算。
    view.min = ImGui::GetWindowPos();
    // 记录小地图窗口尺寸，供点击判定与缩放。
    view.size = ImGui::GetWindowSize();

    // 地形开关由 M 键在主循环统一处理，HUD 小地图与指挥台战术地图共用状态。
    const bool terrain_overlay_enabled = is_terrain_overlay_enabled();
    // 标记模式由外部面板/快捷键维护；只有开启时才处理点击。
    const bool marker_mode_active = is_marker_mode();

    // 阵营已知要求 robot_static_status 已到且含 robot_id，避免把敌我画反。
    const bool team_known = state.robot_static_status.has_value()
                            // 条件续行：机器人静态状态存在 robot_id。
                            && state.robot_static_status->has_robot_id();
    // 仅在已知阵营时调用 WeAreRed，未知时保持 false，但不会用于绘制单位。
    const bool is_red_team = team_known && RoboGo::app::team_util::WeAreRed(state);

    // 为交互按钮建立独立 ID 作用域。
    ImGui::PushID("MiniMapInteractive");
    // 不可见按钮覆盖整个地图，提供 IsItemHovered 和点击命中。
    ImGui::InvisibleButton("minimap_area", view.size);
    // 结束 ID 作用域。
    ImGui::PopID();

    // 把两张纹理及尺寸打包成 DrawMapLayers 所需结构。
    const MapTextures textures{mini_map_texture_ref, mini_map_texture_size,
                               // 参数续行：地图纹理结构初始化。
                               mini_map_terrain_texture_ref, mini_map_terrain_texture_size};
    // 绘制底图、暗化、地形和边框。
    DrawMapLayers(draw_list, foreground_draw_list, view, textures, scale, terrain_overlay_enabled,
                  // 参数续行：绘制参数续行。
                  team_known, is_red_team, marker_mode_active);

    // 【2027 调整】哨兵轨迹不再画在地图上：形状完全由数据决定，画在 200px 的小图上
    // 既容易和标记点混淆，对实际操作也没帮助。数据仍照常解析进 state，需要时可恢复绘制。
    // 绘制雷达机器人。
    DrawUnits(state, draw_list, view, scale, team_known, is_red_team);
    // 绘制最近本地标记及其淡出动画。
    DrawLocalMarker(draw_list, view, scale);
    // 标记模式下绘制顶部提示和悬停准星；非标记模式在函数内提前返回。
    DrawMarkerHints(draw_list, view, scale, marker_mode_active);

    // 只有标记模式开启、鼠标悬停在地图项上且本帧左键按下时才发送。
    if (marker_mode_active && ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        // 执行坐标逆变换、MQTT 发送和本地标记记录。
        HandleMarkerClick(mqtt_client, view);
    }

    // 结束 MiniMap 窗口。
    ImGui::End();
    // 恢复本函数压入的 WindowPadding。
    ImGui::PopStyleVar();
}
