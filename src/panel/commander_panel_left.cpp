// commander_panel_left.cpp：指挥台左栏（我方阵容 / 建筑 / 资源摘要 / 现场画面）。
//
// 布局：内容从 Layout.left_x、col_y 开始，按“阵容 → 建筑与资源 → 现场画面”
// 纵向累加。阵容为 2×2 单位块；建筑为基地/前哨两行；预览占满剩余高度并设下限。
// 数据流：State 提供机器人血量、GlobalUnitStatus、GlobalLogisticsStatus、
// GlobalSpecialMechanism 和 RuneStatusSync；视频纹理、尺寸、就绪与翻转标志由总装传入。
// 交互不变量：本文件只读比赛状态、不发送指令；unknown 血量不计入阵亡；
// 图传无有效帧时保留占位，UV 裁切保持源比例，180° 翻转只影响采样坐标。
#include "commander_panel_internal.hpp"
// kLine/kMineBg 等共享视觉常量及 SoftBadge。
#include "commander_panel_controls.hpp"
// kSectH/kUnitH 等布局常量和建筑数据投影。
#include "commander_panel_layout.hpp"

// ImGui 绘制与纹理接口。
#include "imgui.h"
// WeAreRed：决定我方在红方编号还是蓝方编号。
#include "app/team_util.hpp"
// HUD 文本和绘制辅助。
#include "ui/hud_primitives.hpp"
// FlipUv180：图传 180° 方向修正（UV 翻转）。
#include "ui/video_uv.hpp"

// std::max：预览高度保底。
#include <algorithm>
// std::snprintf：资源和堡垒摘要格式化。
#include <cstdio>

namespace RoboGo::panel::detail {

// 己方阵营判断。
using RoboGo::app::team_util::WeAreRed;
// HUD 左对齐文本。
using RoboGo::ui::hud::AddText;
// HUD 区域居中文本。
using RoboGo::ui::hud::AddTextCenteredIn;
// HUD 文本尺寸测量。
using RoboGo::ui::hud::TextSize;
// 按 alpha 调整颜色。
using RoboGo::ui::WithAlpha;

// 文件内部辅助常量与函数。
namespace {

/**
 * @brief 绘制经济/科技/加密，以及堡垒和能量机关摘要。
 * @param state 物流、特殊机制和能量机关同步状态。
 * @param dl 当前窗口绘制列表。
 * @param p 摘要区左上角。
 * @param width 栏宽；当前文本按自身宽度排列，未使用该参数。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 堡垒遍历 mechanism_id，只保留最后遇到的 id 1/2 对应文案；时间不在此展开。
 *       能量机关仅根据 rune_status_sync 是否存在显示“已同步/未激活”，详细状态在中栏。
 */
void DrawResources(const State &state, ImDrawList *dl, ImVec2 p, float width,
                   // 参数续行：配色与缩放比例。
                   const Colors &c, float s) {
    // width 仅用于与建筑区块接口对齐，当前绘制不需要。
    (void) width;
    // 剩余经济；GlobalLogisticsStatus 缺失时显示 0 占位。
    const uint32_t gold = state.global_logistics_status.has_value()
                                  // 三元续行：无物流状态时剩余经济为 0。
                                  ? state.global_logistics_status->remaining_economy() : 0;
    // 科技等级；消息缺失时为 0。
    const uint32_t tech = state.global_logistics_status.has_value()
                                  // 三元续行：无物流状态时科技等级为 0。
                                  ? state.global_logistics_status->tech_level() : 0;
    // 加密等级；消息缺失时为 0。
    const uint32_t encryption = state.global_logistics_status.has_value()
                                        // 三元续行：无物流状态时加密等级为 0。
                                        ? state.global_logistics_status->encryption_level() : 0;
    // 第一行摘要缓冲区。
    char line1[96];
    // 将三项资源写入同一行，保持紧凑。
    std::snprintf(line1, sizeof(line1), "%u 经济   %u 科技   %u 加密", gold, tech, encryption);
    // 在 p.y+3*s 处绘制资源行。
    AddText(dl, ImVec2(p.x, p.y + 3.0f * s), c.text2, line1, 11.5f);

    // 堡垒默认文案：消息已到但没有 id 1/2 时显示“无占领计时”。
    const char *fort = "无占领计时";
    // 仅在 GlobalSpecialMechanism 存在时遍历机制列表。
    if (state.global_special_mechanism.has_value()) {
        // 取得机制消息只读引用。
        const auto &mechanism = *state.global_special_mechanism;
        // mechanism_id 与 mechanism_time_sec 是并行 repeated 字段。
        for (int i = 0; i < mechanism.mechanism_id_size(); ++i) {
            // 当前机制 ID。
            const uint32_t id = mechanism.mechanism_id(i);
            // 时间字段不足时用 0；本摘要不展示时间，因此只读取以保持索引语义。
            const int32_t seconds = i < mechanism.mechanism_time_sec_size() ? mechanism.mechanism_time_sec(i) : 0;
            // id 1/2 分别表示己方/对方堡垒被占。
            if (id == 1 || id == 2) {
                // 覆盖默认文案；若有多个匹配项，最终显示最后遍历到的一项。
                fort = id == 1 ? "己方堡垒被占" : "对方堡垒被占";
                // 当前摘要不显示 seconds，显式忽略未使用变量。
                (void) seconds;
            }
        }
    // 消息完全未到达时不能说“无占领计时”，应明确等待数据。
    } else {
        // 尚未收到前哨状态时显示等待占位。
        fort = "等待数据";
    }
    // 第二行摘要缓冲区。
    char line2[96];
    // 拼接堡垒和能量机关同步状态；rune_status_sync 有值即显示“已同步”。
    std::snprintf(line2, sizeof(line2), "堡垒 %s   能量机关 %s", fort,
                  // 参数续行：符文同步状态文本。
                  state.rune_status_sync.has_value() ? "已同步" : "未激活");
    // 第二行位于一个 kKvH 行高之后，使用弱化色。
    AddText(dl, ImVec2(p.x, p.y + (kKvH + 3.0f) * s), c.dim, line2, 11);
}

/**
 * @brief 绘制现场画面预览；无有效帧时显示取景框和无信号文案。
 * @param texture 图传纹理句柄。
 * @param texture_size 源视频纹理尺寸。
 * @param ready 调用方判定的近期帧就绪标志。
 * @param inverted 是否旋转 180°。
 * @param dl 当前窗口绘制列表。
 * @param p 预览区左上角。
 * @param width 预览区宽度。
 * @param height 预览区高度。
 * @param c HUD 色板。
 * @param s DPI 缩放。
 * @note 有帧时按源宽高比与目标宽高比裁切 UV（cover），而不是拉伸；
 *       无帧时仍绘制同样大小的卡片，避免左栏布局跳动。
 */
void DrawVideoPreview(ImTextureRef texture, const ImVec2 &texture_size, bool ready,
                      // 参数续行：是否翻转、绘制列表与位置。
                      bool inverted, ImDrawList *dl, ImVec2 p, float width, float height,
                      // 参数续行：配色与缩放。
                      const Colors &c, float s) {
    // 预览卡片右下角。
    const ImVec2 q(p.x + width, p.y + height);
    // 深色底，防止无帧或 UV 外区域透明。
    dl->AddRectFilled(p, q, IM_COL32(13, 18, 26, 255), kCardRadius * s);
    // 细边框。
    dl->AddRect(p, q, kLine, kCardRadius * s, 0.5f);

    // 同时要求 ready、有效纹理 ID 和正的源尺寸，任一不满足都走无信号分支。
    const bool has_frame = ready && texture.GetTexID() != ImTextureID_Invalid &&
                           // 条件续行：纹理尺寸均有效。
                           texture_size.x > 0.0f && texture_size.y > 0.0f;
    // 有效帧分支。
    if (has_frame) {
        // 默认 UV 覆盖整幅纹理。
        ImVec2 uv0(0.0f, 0.0f);
        // 默认纹理 UV 右下角为 (1,1)。
        ImVec2 uv1(1.0f, 1.0f);
        // 目标宽高比。
        const float target_ratio = width / height;
        // 源视频宽高比。
        const float source_ratio = texture_size.x / texture_size.y;
        // 源相对更宽时，左右裁切，使画面覆盖目标区域。
        if (source_ratio > target_ratio) {
            // 目标比例/源比例等于水平方向保留的 UV 比例。
            const float visible = target_ratio / source_ratio;
            // 左右各裁掉一半不可见区域。
            uv0.x = (1.0f - visible) * 0.5f;
            // 右端与左端对称。
            uv1.x = 1.0f - uv0.x;
        // 源相对更高或比例相等时，上下裁切。
        } else {
            // 源比例/目标比例等于垂直方向保留的 UV 比例。
            const float visible = source_ratio / target_ratio;
            // 上下各裁掉一半不可见区域。
            uv0.y = (1.0f - visible) * 0.5f;
            // 下端与上端对称。
            uv1.y = 1.0f - uv0.y;
        }
        // 先完成居中裁切，再按 inverted 整体翻转 UV，方向与主画面一致。
        RoboGo::ui::FlipUv180(inverted, uv0, uv1);
        // 将处理后的 UV 图像贴满预览矩形 p-q。
        dl->AddImage(texture, p, q, uv0, uv1);
    // 无有效帧分支：绘制取景器装饰。
    } else {
        // 四角括号的臂长。
        const float arm = 18.0f * s;
        // 四角括号使用低对比白色。
        const ImU32 corner = WithAlpha(0xFFFFFFFFu, 24);
        // 左上角竖线，从内端点向上延伸。
        dl->AddLine(ImVec2(p.x + 14.0f * s, p.y + 14.0f * s + arm), ImVec2(p.x + 14.0f * s, p.y + 14.0f * s), corner, 1.0f);
        // 左上角横线。
        dl->AddLine(ImVec2(p.x + 14.0f * s, p.y + 14.0f * s), ImVec2(p.x + 14.0f * s + arm, p.y + 14.0f * s), corner, 1.0f);
        // 右上角横线，从右缘向左延伸。
        dl->AddLine(ImVec2(q.x - 14.0f * s - arm, p.y + 14.0f * s), ImVec2(q.x - 14.0f * s, p.y + 14.0f * s), corner, 1.0f);
        // 右上角竖线。
        dl->AddLine(ImVec2(q.x - 14.0f * s, p.y + 14.0f * s), ImVec2(q.x - 14.0f * s, p.y + 14.0f * s + arm), corner, 1.0f);
        // 左下角竖线。
        dl->AddLine(ImVec2(p.x + 14.0f * s, q.y - 14.0f * s - arm), ImVec2(p.x + 14.0f * s, q.y - 14.0f * s), corner, 1.0f);
        // 左下角横线。
        dl->AddLine(ImVec2(p.x + 14.0f * s, q.y - 14.0f * s), ImVec2(p.x + 14.0f * s + arm, q.y - 14.0f * s), corner, 1.0f);
        // 右下角横线。
        dl->AddLine(ImVec2(q.x - 14.0f * s - arm, q.y - 14.0f * s), ImVec2(q.x - 14.0f * s, q.y - 14.0f * s), corner, 1.0f);
        // 右下角竖线。
        dl->AddLine(ImVec2(q.x - 14.0f * s, q.y - 14.0f * s - arm), ImVec2(q.x - 14.0f * s, q.y - 14.0f * s), corner, 1.0f);

        // 取景环中心水平居中，垂直位于预览区 44% 处，给下方提示文字留位。
        const ImVec2 center(p.x + width * 0.5f, p.y + height * 0.44f);
        // 取景环半径 26*s。
        const float r = 26.0f * s;
        // 画低对比圆环。
        dl->AddCircle(center, r, WithAlpha(0xFFFFFFFFu, 28), 0, 2.0f * s);
        // 圆环上方刻度线。
        dl->AddLine(ImVec2(center.x, center.y - r - 8.0f * s), ImVec2(center.x, center.y - r - 1.0f * s),
                    // 参数续行：卡边框颜色与线宽。
                    WithAlpha(0xFFFFFFFFu, 70), 1.0f);
        // 圆环下方刻度线。
        dl->AddLine(ImVec2(center.x, center.y + r + 1.0f * s), ImVec2(center.x, center.y + r + 8.0f * s),
                    // 参数续行：卡边框颜色与线宽。
                    WithAlpha(0xFFFFFFFFu, 70), 1.0f);
        // 在圆环下方显示无信号文案。
        AddTextCenteredIn(dl, p.x, q.x, center.y + r + 16.0f * s, c.dim, "暂无图传画面", 11);
    }
    // 预览左下角始终显示链路语义；它只反映本帧 has_frame，不等同于完整 MQTT 状态。
    AddText(dl, ImVec2(p.x + 16.0f * s, q.y - 22.0f * s), c.dim,
            // 参数续行：图传连接状态文本与字号。
            has_frame ? "UDP 图传 · 已连接" : "UDP 图传 · 无信号", 10.5f);
}

}  // namespace

/**
 * @brief 绘制 2×2 阵容和存活计数。
 * @param state 机器人状态与本车静态编号。
 * @param dl 绘制列表。
 * @param p 区块左上角。
 * @param width 区块宽度。
 * @param ally true=我方，false=敌方。
 * @param c HUD 色板。
 * @param team_color 该阵容颜色。
 * @param s DPI 缩放。
 * @note 红方基础 ID 为 slot.id，蓝方为 slot.id+100；ally 与 we_red 的比较
 *       决定当前阵容使用哪一组。血量未知按存活计数。
 */
void DrawRoster(const State &state, ImDrawList *dl, const ImVec2 p, const float width,
                // 参数续行：是否己方、配色、阵营色与缩放。
                const bool ally, const Colors &c, const ImU32 team_color, const float s) {
    // 己方是否红方。
    const bool we_red = WeAreRed(state);
    // 存活计数，未知血量也计入。
    int alive = 0;
    // 先遍历四个固定槽位计算右上角存活数。
    for (const RobotSlotDef &slot : kRobotSlots) {
        // ally==we_red 时，当前阵容是红方，使用基础编号；否则使用蓝方 +100 编号。
        const uint32_t robot_id = (ally == we_red) ? static_cast<uint32_t>(slot.id)
                                                   // 三元续行：蓝方编号映射为 +100。
                                                   : static_cast<uint32_t>(slot.id + 100);
        // 读取该编号的血量快照。
        const UnitHp hp = GetUnitHp(state, robot_id);
        // 未知或 hp>0 都算存活，只有已知且 hp==0 不计入。
        if (!hp.known || hp.hp > 0) ++alive;
    }
    // 右侧计数文本缓冲区。
    char right[32];
    // 格式化“N / 4 存活”。
    std::snprintf(right, sizeof(right), "%d / 4 存活", alive);
    // 画分区标题和右侧计数。
    SectionLabel(dl, p, width, c, ally ? "我方阵容" : "敌方阵容", right);

    // 两列等宽，扣除一个水平间距。
    const float block_w = (width - kUnitGap * s) * 0.5f;
    // 单位网格顶部在分区标题下方。
    const float top = p.y + kSectH * s;
    // 本车完整编号；静态状态缺失时为 0，不会匹配任何有效单位。
    const uint32_t self_robot_id = state.robot_static_status.has_value() ? state.robot_static_status->robot_id() : 0;
    // 再遍历四个槽位绘制单位块。
    for (int i = 0; i < 4; ++i) {
        // 当前槽位定义。
        const RobotSlotDef &slot = kRobotSlots[i];
        // 与计数阶段相同的红蓝编号选择。
        const uint32_t robot_id = (ally == we_red) ? static_cast<uint32_t>(slot.id)
                                                   // 三元续行：蓝方编号映射为 +100。
                                                   : static_cast<uint32_t>(slot.id + 100);
        // 读取当前单位血量。
        const UnitHp hp = GetUnitHp(state, robot_id);
        // i%2 决定列，i/2 决定行；行间距包含单位间隙并乘 s。
        const ImVec2 bp(p.x + static_cast<float>(i % 2) * (block_w + kUnitGap * s),
                        // 参数续行：单位图标纵向位置。
                        top + static_cast<float>(i / 2) * (kUnitH + kUnitGap) * s);
        // 组装 UnitVisual；只有我方阵容且编号等于本车时标记 mine。
        UnitVisual unit{slot.label, hp.hp, hp.max_hp, hp.known,
                        // 参数续行：单位信息结构初始化。
                        ally && robot_id == self_robot_id};
        // 绘制单位块。
        UnitBlock(dl, bp, block_w, unit, c, team_color, s);
    }
}

/**
 * @brief 绘制基地/前哨建筑行和基地控制/护甲徽标。
 * @param dl 绘制列表。
 * @param p 区块左上角。
 * @param width 区块宽度。
 * @param buildings 由 OurBuildings/EnemyBuildings 生成的两行数据。
 * @param c HUD 色板。
 * @param team_color 血条颜色。
 * @param mirror true=敌方右栏镜像布局。
 * @param s DPI 缩放。
 * @return 区块结束处的绝对 Y，包含徽标下方留白。
 * @note 循环在第一行后 break，因此只展示基地（第一项）的状态，不展示前哨徽标。
 */
float DrawBuildings(ImDrawList *dl, const ImVec2 p, const float width,
                    // 参数续行：建筑信息数组。
                    const std::array<BuildingInfo, 2> &buildings,
                    // 参数续行：配色、阵营色、镜像与缩放。
                    const Colors &c, const ImU32 team_color, const bool mirror, const float s) {
    // 标题随镜像显示“敌方建筑/我方建筑”，右侧统一为“阵地状态”。
    SectionLabel(dl, p, width, c, mirror ? "敌方建筑" : "我方建筑", "阵地状态");
    // 第一行位于标题下方。
    float y = p.y + kSectH * s;
    // 依次绘制基地和前哨两行。
    for (const BuildingInfo &info : buildings) {
        // 将 BuildingInfo 中的血量部分传给 BuildingRow。
        BuildingRow(dl, ImVec2(p.x, y), width, BuildingLine{info.label, info.hp, info.max_hp},
                    // 参数续行：绘制建筑组参数。
                    c, team_color, mirror, s);
        // 每行固定增加 kBuildH*s。
        y += kBuildH * s;
    }
    // 徽标起始 X：镜像时从右边界向左排，否则从 p.x 向右排。
    float bx = mirror ? p.x + width : p.x;
    // 遍历建筑数据，但下方会在第一项后结束。
    for (const BuildingInfo &info : buildings) {
        // 控制文案为空则跳过；当前投影通常为“未知”而非空。
        if (info.control[0] == '\0') continue;
        // 画控制徽标；镜像时 X 减去文本估算宽和内边距，使右缘对齐 bx。
        const float w = SoftBadge(dl, ImVec2(mirror ? bx - TextSize(info.control, 9).x - 12.0f * s : bx,
                                             // 参数续行：建筑控制点标记位置。
                                             y + 5.0f * s),
                                  // 参数续行：控制文本与颜色。
                                  info.control, info.control_color, s);
        // 仅当存在额外说明（基地护甲状态）时绘制第二枚徽标。
        if (info.extra[0] != '\0') {
            // 镜像时额外徽标放在控制徽标左侧；非镜像时放在右侧并间隔 6*s。
            float extra_x = mirror ? bx - TextSize(info.control, 9).x - 12.0f * s
                                            // 三元续行：控制文本右对齐位置。
                                            - TextSize(info.extra, 9).x - 18.0f * s
                                   // 三元续行：控制文本左侧位置。
                                   : bx + w + 6.0f * s;
            // 额外说明统一用绿色，不按控制方着色。
            SoftBadge(dl, ImVec2(extra_x, y + 5.0f * s), info.extra, c.green, s);
        }
        // 只展示第一项（基地）的阵地状态，避免两行徽标拥挤。
        break;
    }
    // 返回建筑行下方再加 25*s 的绝对 Y，供资源摘要或下一栏区块使用。
    return y + 25.0f * s;
}

/**
 * @brief 总装左栏并计算预览区域高度。
 * @param state 比赛状态。
 * @param video_texture 图传纹理。
 * @param video_size 视频源尺寸。
 * @param video_ready 视频是否近期有效。
 * @param video_inverted 是否翻转 180°。
 * @param layout 三栏布局。
 * @param dl 绘制列表。
 * @param c HUD 色板。
 * @param ours 我方队色。
 * @param theirs 敌方队色；左栏建筑使用我方投影，因此该参数当前未直接使用。
 * @param s DPI 缩放。
 */
void DrawLeftColumn(const State &state, const ImTextureRef video_texture, const ImVec2 &video_size,
                    // 参数续行：图传就绪与翻转标记。
                    const bool video_ready, const bool video_inverted, const Layout &layout,
                    // 参数续行：布局与绘制列表。
                    ImDrawList *dl, const Colors &c, const ImU32 ours, const ImU32 theirs,
                    // 参数续行：配色、双方颜色与缩放。
                    const float s) {
    // 左栏起点为 left_x、col_y 对应的屏幕坐标。
    const ImVec2 base = At(layout, layout.left_x, layout.col_y);
    // 左栏宽度。
    const float w = layout.left_w;
    // y 先表示相对 base.y 的偏移。
    float y = 0.0f;

    // 顶部我方阵容。
    DrawRoster(state, dl, ImVec2(base.x, base.y + y), w, true, c, ours, s);
    // 阵容实际占用：标题 + 两行单位 + 一个行间距 + 与下一区块的间距。
    y += (kSectH + kUnitH * 2.0f + kUnitGap + kBlockGap) * s;

    // 绘制我方建筑；OurBuildings 内部根据 we_red 选择绝对前哨字段。
    const float next = DrawBuildings(dl, ImVec2(base.x, base.y + y), w,
                                     // 参数续行：己方建筑信息。
                                     OurBuildings(state, WeAreRed(state), ours, theirs),
                                     // 参数续行：绘制建筑组参数。
                                     c, ours, false, s);
    // DrawBuildings 返回绝对 y，减去栏起点换算回栏内相对偏移。
    y = next - base.y;
    // 资源摘要紧跟建筑徽标，只留 6*s 间距，不另起分区标题。
    y += 6.0f * s;
    // 绘制经济、堡垒和能量机关摘要。
    DrawResources(state, dl, ImVec2(base.x, base.y + y), w, c, s);
    // 摘要占两行 kKvH，再恢复一个块间距，然后排“现场画面”。
    y += (kKvH * 2.0f + kBlockGap) * s;

    // 预览区分区标题和右侧链路说明。
    SectionLabel(dl, ImVec2(base.x, base.y + y), w, c, "现场画面", "UDP 图传");
    // 标题高度之后才是预览矩形。
    y += kSectH * s;
    // 预览高度取到列底的剩余值并留 4*s；矮窗口下保底 170*s，允许内容超出列区。
    const float preview_h = std::max(base.y + layout.col_h - (base.y + y) - 4.0f * s, 170.0f * s);
    // 绘制视频或无信号占位。
    DrawVideoPreview(video_texture, video_size, video_ready, video_inverted, dl,
                     // 参数续行：预览绘制位置与参数。
                     ImVec2(base.x, base.y + y), w, preview_h, c, s);
}

}  // namespace RoboGo::panel::detail
