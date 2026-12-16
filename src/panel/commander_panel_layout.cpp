// commander_panel_layout.cpp：指挥台布局计算、共享绘制原语与建筑数据投影。
//
// 布局数据流：ComputeLayout 以 1280×800 设计常量和 DPI 因子生成矩形；At 只做
// 视口原点平移。Card/UnitBlock/BuildingRow/KvRow 不依赖 ImGui 窗口栈，只向
// 调用方给定的 ImDrawList 画图元。
// 建筑数据流：GlobalUnitStatus 缺失时使用未知占位；Our/EnemyBuildings 分别处理
// 己方相对血量字段和绝对红蓝前哨字段，避免阵营交换错误。
// 不变量：所有尺寸由调用方按同一 s 缩放；未知血量不被当成 0 血阵亡，
// 血条比例统一经 RatioOf 处理，镜像建筑行只改变文字和填充方向。
#include "commander_panel_layout.hpp"

// RatioOf：当前值/最大值的安全比例计算。
#include "ui/format_utils.hpp"
// kTextSecondary：建筑未知状态的中性文字色。
#include "ui/theme.hpp"

// std::clamp/std::max：栏宽、中栏宽度和列高的上下限计算。
#include <algorithm>
// std::snprintf：血量数值格式化。
#include <cstdio>

namespace RoboGo::panel::detail {

// HUD 左侧文本绘制。
using RoboGo::ui::hud::AddText;
// HUD 右侧对齐文本绘制。
using RoboGo::ui::hud::AddTextRightAligned;
// 安全计算血量比例。
using RoboGo::ui::RatioOf;
// 按 alpha 调整颜色。
using RoboGo::ui::WithAlpha;

/**
 * @brief 计算顶栏与三栏的屏幕相对布局。
 * @param viewport_pos 主视口屏幕原点。
 * @param viewport_size 主视口尺寸。
 * @param s DPI 缩放。
 * @return 完整 Layout，字段均使用像素单位。
 */
Layout ComputeLayout(const ImVec2 &viewport_pos, const ImVec2 &viewport_size, const float s) {
    // 四周安全边距从设计值换算为实际像素。
    const float pad = kPad * s;
    // 侧栏目标宽度为视口宽 20%，并限制在 260*s 到 400*s 之间。
    const float side_w = std::clamp(viewport_size.x * kSideRatio, kSideMinW * s, kSideMaxW * s);
    // 左栏使用同一侧栏宽度。
    const float left_w = side_w;
    // 右栏也使用同一侧栏宽度。
    const float right_w = side_w;
    // 栏间距按 DPI 缩放。
    const float gap = kColGap * s;
    // 中栏宽度为扣除左右边距、两个间距和双侧栏后的剩余值；极小窗口保底 240*s。
    const float mid_w = std::max(viewport_size.x - 2.0f * pad - 2.0f * gap - left_w - right_w,
                                 // 参数续行：布局尺寸计算续行。
                                 240.0f * s);
    // 列区顶部从顶栏下方的固定设计偏移开始。
    const float col_y = kColTop * s;
    // 按结构顺序填充 Layout；调用方通过具名字段读取，不依赖聚合初始化顺序之外的含义。
    return Layout{
            // 视口原点和尺寸原样保存。
            viewport_pos, viewport_size, pad,
            // 顶栏 Y 与高度分别缩放。
            kTopY * s, kTopH * s,
            // 列区 Y；高度扣除顶部偏移和底部边距，并保底 320*s。
            col_y, std::max(viewport_size.y - col_y - kColBottom * s, 320.0f * s),
            // 左栏 X 为 pad，宽度为 left_w。
            pad, left_w,
            // 中栏 X 在左栏右缘再加一个 gap。
            pad + left_w + gap, mid_w,
            // 右栏 X 在中栏右缘再加一个 gap。
            pad + left_w + gap + mid_w + gap, right_w,
    };
}

/**
 * @brief 视口相对坐标转屏幕绝对坐标。
 * @param layout 提供 origin。
 * @param x 已缩放的视口相对 X。
 * @param y 已缩放的视口相对 Y。
 * @return 屏幕绝对坐标。
 */
ImVec2 At(const Layout &layout, const float x, const float y) {
    // 只需加视口原点；多显示器下不能把视口当作总是从 (0,0) 开始。
    return ImVec2(layout.origin.x + x, layout.origin.y + y);
}

/**
 * @brief 绘制统一圆角卡片。
 * @param dl 绘制列表。
 * @param p 左上角。
 * @param q 右下角。
 * @param c 提供边框色。
 * @param radius 圆角半径。
 * @param fill 填充色。
 */
void Card(ImDrawList *dl, const ImVec2 p, const ImVec2 q, const Colors &c,
          // 参数续行：圆角半径与填充色。
          const float radius, const ImU32 fill) {
    // 先画实心圆角矩形作为底板。
    dl->AddRectFilled(p, q, fill, radius);
    // 再叠加 0.5px 边框；圆角半径与底板一致。
    dl->AddRect(p, q, c.border, radius, 0.5f);
}

/**
 * @brief 绘制分区标题及可选右侧补充文本。
 * @param dl 绘制列表。
 * @param p 标题起点。
 * @param width 分区宽度。
 * @param c HUD 色板。
 * @param title 左侧标题。
 * @param right 右侧补充文本，可为空。
 */
void SectionLabel(ImDrawList *dl, const ImVec2 p, const float width, const Colors &c,
                  // 参数续行：标题与右侧文本。
                  const char *title, const char *right) {
    // 左侧使用次级文字色和 11.5px 字号。
    AddText(dl, p, c.text2, title, 11.5f);
    // 仅当 right 非空且首字符不是字符串结束符时绘制。
    if (right != nullptr && right[0] != '\0') {
        // 右边界为 p.x+width，Y 向下微调 1px 与标题视觉对齐。
        AddTextRightAligned(dl, p.x + width, p.y + 1.0f, c.dim, right, 10.5f);
    }
}

/**
 * @brief 按单位存活和低血状态计算强调色。
 * @param unit 单位血量与 known 标志。
 * @param c HUD 色板。
 * @param team_color 正常阵营色。
 * @return 阵亡灰、低血琥珀或阵营色。
 */
ImU32 UnitAccent(const UnitVisual &unit, const Colors &c, const ImU32 team_color) {
    // 只有数据已知且 hp==0 才是阵亡，使用弱化灰。
    if (unit.known && unit.hp == 0) return WithAlpha(c.dim, 170);
    // 非阵亡且血量低于上限 40% 时使用琥珀警示；max_hp 的比例处理由 RatioOf 负责。
    if (unit.known && RatioOf(unit.hp, unit.max_hp) < 0.4f) return c.amber;
    // 其他情况包括未知数据，保持阵营色，避免把未知误报为低血。
    return team_color;
}

/**
 * @brief 绘制阵容中的单个单位块。
 * @param dl 绘制列表。
 * @param p 块左上角。
 * @param width 块宽。
 * @param unit 单位显示数据。
 * @param c HUD 色板。
 * @param team_color 阵营色。
 * @param s DPI 缩放。
 */
void UnitBlock(ImDrawList *dl, const ImVec2 p, const float width, const UnitVisual &unit,
               // 参数续行：配色、阵营色与缩放。
               const Colors &c, const ImU32 team_color, const float s) {
    // 右下角由宽度和固定的 kUnitH*s 高度确定。
    const ImVec2 q(p.x + width, p.y + kUnitH * s);
    // 数据已知且血量为 0 才标记阵亡。
    const bool dead = unit.known && unit.hp == 0;
    // 数据已知、未阵亡且低于 40% 时标记低血。
    const bool low = unit.known && !dead && RatioOf(unit.hp, unit.max_hp) < 0.4f;
    // 取得血条和本车高亮使用的强调色。
    const ImU32 accent = UnitAccent(unit, c, team_color);

    // 本车使用 kMineBg，其他单位使用白色 7/255 的弱底。
    Card(dl, p, q, c, 9.0f * s, unit.mine ? kMineBg : WithAlpha(0xFFFFFFFFu, 7));
    // 仅本车绘制顶部阵营色高亮条。
    if (unit.mine) {
        // 高亮条左右各缩进 10*s，Y 跨在卡片顶边附近。
        dl->AddRectFilled(ImVec2(p.x + 10.0f * s, p.y - 1.0f),
                          // 参数续行：血条位置与颜色。
                          ImVec2(q.x - 10.0f * s, p.y + 1.0f), team_color, 2.0f * s);
    }
    // 绘制兵种标签；阵亡时文字也弱化。
    AddText(dl, ImVec2(p.x + 10.0f * s, p.y + 7.0f * s),
            // 参数续行：单位标签文本颜色与字号。
            dead ? c.dim : c.text2, unit.label, 10.5f);

    // 准备右侧血量/状态文本缓冲区。
    char hp_text[24];
    // 血量上限未知时显示破折号，不把默认 0 当成真实生命值。
    if (!unit.known) {
        // 未知血量显示破折号占位。
        std::snprintf(hp_text, sizeof(hp_text), "—");
    // 已知且 hp==0 时显示“阵亡”。
    } else if (dead) {
        // 阵亡单位显示“阵亡”。
        std::snprintf(hp_text, sizeof(hp_text), "阵亡");
    // 其他已知状态显示当前血量数值。
    } else {
        // 有效血量显示数值。
        std::snprintf(hp_text, sizeof(hp_text), "%u", unit.hp);
    }
    // 血量文本右对齐到块右侧；低血用琥珀，阵亡用灰，其余用主文字色。
    AddTextRightAligned(dl, q.x - 10.0f * s, p.y + 6.0f * s,
                        // 参数续行：血量文本颜色与字号。
                        dead ? c.dim : (low ? c.amber : c.text), hp_text, 17);

    // 血条槽左端：左右缩进 10*s，位于卡片底部上方。
    const ImVec2 bar_min(p.x + 10.0f * s, q.y - 9.0f * s);
    // 血条槽右端与下端，厚度约 3*s。
    const ImVec2 bar_max(q.x - 10.0f * s, q.y - 6.0f * s);
    // 先画完整暗色底槽。
    dl->AddRectFilled(bar_min, bar_max, kSlot, 2.0f * s);
    // 只有已知且仍有血量时才画填充；未知和阵亡均为空槽。
    if (unit.known && unit.hp > 0) {
        // 填充宽度为槽宽乘当前/最大血量比例。
        const float fill = (bar_max.x - bar_min.x) * RatioOf(unit.hp, unit.max_hp);
        // 从左端绘制到计算出的 fill 位置，颜色使用 accent。
        dl->AddRectFilled(bar_min, ImVec2(bar_min.x + fill, bar_max.y), accent, 2.0f * s);
    }
}

/**
 * @brief 绘制建筑血量行。
 * @param dl 绘制列表。
 * @param p 行左上角。
 * @param width 行宽。
 * @param line 建筑名称与血量。
 * @param c HUD 色板。
 * @param team_color 血条颜色。
 * @param mirror 是否使用敌方镜像布局。
 * @param s DPI 缩放。
 */
void BuildingRow(ImDrawList *dl, const ImVec2 p, const float width, const BuildingLine &line,
                 // 参数续行：配色、阵营色、镜像与缩放。
                 const Colors &c, const ImU32 team_color, const bool mirror, const float s) {
    // 行中心线位于 kBuildH*s 的一半处，供文字和细血条垂直对齐。
    const float cy = p.y + kBuildH * s * 0.5f;
    // 固定标签列宽，避免不同长度名称挤压血条。
    const float lb_w = 30.0f * s;
    // 固定数值列宽。
    const float val_w = 48.0f * s;
    // 镜像时血条左侧给数值列留位，否则给标签列留位；额外 9*s 是图文间距。
    const float bar_x0 = p.x + (mirror ? val_w + 9.0f * s : lb_w + 9.0f * s);
    // 血条右边界按镜像关系在另一端给标签或数值列留位。
    const float bar_x1 = p.x + width - (mirror ? lb_w + 9.0f * s : val_w + 9.0f * s);

    // 将当前血量格式化为十进制文本。
    char value[24];
    // 建筑行血量数值文本。
    std::snprintf(value, sizeof(value), "%u", line.hp);
    // 敌方镜像：数值在左，名称右对齐。
    if (mirror) {
        // 左侧数值向下微调 7*s 以匹配 12px 字号基线。
        AddText(dl, ImVec2(p.x, cy - 7.0f * s), c.text2, value, 12);
        // 名称贴行右缘，使用较小的弱化文字。
        AddTextRightAligned(dl, p.x + width, cy - 6.0f * s, c.dim, line.label, 10.5f);
    // 我方非镜像：名称在左，数值右对齐。
    } else {
        // 左侧建筑名称。
        AddText(dl, ImVec2(p.x, cy - 6.0f * s), c.dim, line.label, 10.5f);
        // 右侧当前血量。
        AddTextRightAligned(dl, p.x + width, cy - 7.0f * s, c.text2, value, 12);
    }

    // 画 3*s 厚的血量底槽，Y 以 cy 为中心上下各 1.5*s。
    dl->AddRectFilled(ImVec2(bar_x0, cy - 1.5f * s), ImVec2(bar_x1, cy + 1.5f * s), kSlot, 2.0f * s);
    // hp==0 时不画填充；注意这里不判断 known，调用方缺失消息时 hp 为 0，同样只显示空条。
    if (line.hp > 0) {
        // 计算当前血量对应的像素宽度。
        const float fill = (bar_x1 - bar_x0) * RatioOf(line.hp, line.max_hp);
        // 镜像行从右向左减少血量。
        if (mirror) {
            // 填充段为 [bar_x1-fill, bar_x1]，保持右端固定。
            dl->AddRectFilled(ImVec2(bar_x1 - fill, cy - 1.5f * s), ImVec2(bar_x1, cy + 1.5f * s),
                              // 参数续行：建筑生命线颜色与线宽。
                              team_color, 2.0f * s);
        // 非镜像行从左向右填充。
        } else {
            // 填充段为 [bar_x0, bar_x0+fill]，保持左端固定。
            dl->AddRectFilled(ImVec2(bar_x0, cy - 1.5f * s), ImVec2(bar_x0 + fill, cy + 1.5f * s),
                              // 参数续行：建筑生命线颜色与线宽。
                              team_color, 2.0f * s);
        }
    }
}

/**
 * @brief 绘制键值行。
 * @param dl 绘制列表。
 * @param p 行左上角。
 * @param width 行宽。
 * @param c HUD 色板。
 * @param label 左侧键名。
 * @param value 右侧值文本。
 * @param s DPI 缩放。
 * @param value_color 自定义值颜色，0 表示使用 c.text2。
 */
void KvRow(ImDrawList *dl, const ImVec2 p, const float width, const Colors &c,
           // 参数续行：标签、值、缩放与值颜色。
           const char *label, const char *value, const float s, const ImU32 value_color) {
    // 标签使用弱化色，Y 偏移 4*s。
    AddText(dl, ImVec2(p.x, p.y + 4.0f * s), c.dim, label, 11);
    // 数值右对齐；value_color==0 时回退到次级文字色。
    AddTextRightAligned(dl, p.x + width, p.y + 3.0f * s,
                        // 参数续行：数值文本颜色与字号。
                        value_color == 0 ? c.text2 : value_color, value, 11.5f);
}

/**
 * @brief 生成前哨建筑的显示信息。
 * @param label 名称。
 * @param hp 当前血量。
 * @param status 前哨状态码。
 * @param ours 我方控制色。
 * @param theirs 敌方控制色。
 * @return 建筑行和控制徽标数据。
 */
BuildingInfo MakeOutpostInfo(const char *label, const uint32_t hp, const uint32_t status,
                             // 参数续行：双方颜色。
                             const ImU32 ours, const ImU32 theirs) {
    // 先给未知状态和 1000 最大血量，后续仅覆盖可识别的 status。
    BuildingInfo info{label, hp, 1000, "未知", RoboGo::ui::kTextSecondary, ""};
    // 按协议状态码映射控制方和完全/临时语义。
    switch (status) {
        // 1：我方完全控制。
        case 1: info.control = "我方完全"; info.control_color = ours; break;
        // 2：我方临时控制。
        case 2: info.control = "我方临时"; info.control_color = ours; break;
        // 3：敌方临时控制。
        case 3: info.control = "敌方临时"; info.control_color = theirs; break;
        // 4：敌方完全控制。
        case 4: info.control = "敌方完全"; info.control_color = theirs; break;
        // 0 或其他未识别值：保留“未知”和中性色，不猜测控制方。
        default: break;
    }
    // 返回完整投影。
    return info;
}

/**
 * @brief 生成基地建筑的显示信息。
 * @param label 名称。
 * @param hp 当前血量。
 * @param shield 基地护罩/控制状态。
 * @param own_base 是否为我方基地。
 * @param base_status 基地护甲/防御状态码。
 * @param ours 我方控制色。
 * @param theirs 敌方控制色。
 * @return 建筑行、控制文案和额外护甲说明。
 */
BuildingInfo MakeBaseInfo(const char *label, const uint32_t hp, const uint32_t shield,
                          // 参数续行：是否己方基地与基地状态。
                          const bool own_base, const uint32_t base_status,
                          // 参数续行：双方颜色。
                          const ImU32 ours, const ImU32 theirs) {
    // 基地最大血量固定按 10000 展示，默认控制未知且无额外说明。
    BuildingInfo info{label, hp, 10000, "未知", RoboGo::ui::kTextSecondary, ""};
    // 我方基地：shield=1 是我方完全控制，2 是敌方临时控制。
    if (own_base) {
        // 我方完全控制。
        if (shield == 1) { info.control = "我方完全"; info.control_color = ours; }
        // 敌方临时控制。
        else if (shield == 2) { info.control = "敌方临时"; info.control_color = theirs; }
    // 敌方基地：相同 shield 数值的相对归属反过来。
    } else {
        // 敌方完全控制。
        if (shield == 1) { info.control = "敌方完全"; info.control_color = theirs; }
        // 我方临时控制。
        else if (shield == 2) { info.control = "我方临时"; info.control_color = ours; }
    }
    // 基地状态码映射为额外说明。
    switch (base_status) {
        // 0：基地仍有 100% 防御增益。
        case 0: info.extra = "100% 防御增益"; break;
        // 1：护甲尚未展开。
        case 1: info.extra = "护甲未展开"; break;
        // 2：护甲已经展开。
        case 2: info.extra = "护甲展开"; break;
        // 未识别状态不显示额外文案，避免编造。
        default: info.extra = ""; break;
    }
    // 返回基地投影。
    return info;
}

/**
 * @brief 生成我方基地和前哨的两行数据。
 * @param state 全局单位状态。
 * @param we_red 我方是否红方。
 * @param ours 我方颜色。
 * @param theirs 敌方颜色。
 * @return [基地, 前哨]；消息缺失时两者均为未知占位。
 */
std::array<BuildingInfo, 2> OurBuildings(const State &state, const bool we_red,
                                         // 参数续行：双方颜色。
                                         const ImU32 ours, const ImU32 theirs) {
    // optional 有值时取对象地址，否则为 nullptr，避免未检查就解引用。
    const GlobalUnitStatus *unit = state.global_unit_status.has_value() ? &*state.global_unit_status : nullptr;
    // 未收到全局单位状态：返回固定占位，调用方无需再判空。
    if (unit == nullptr) {
        // 基地与前哨均 hp=0、控制未知；0 血在此处只代表无数据占位。
        return {BuildingInfo{"基地", 0, 10000, "未知", RoboGo::ui::kTextSecondary, ""},
                // 参数续行：默认建筑信息结构初始化。
                BuildingInfo{"前哨", 0, 1000, "未知", RoboGo::ui::kTextSecondary, ""}};
    }
    // base_health/base_shield/base_status 已按“我方基地”语义提供。
    BuildingInfo base = MakeBaseInfo("基地", unit->base_health(), unit->base_shield(), true,
                                     // 参数续行：基地状态与前哨信息。
                                     unit->base_status(), ours, theirs);
    // 前哨字段按绝对红蓝命名：我方红读 r，我方蓝读 b。
    BuildingInfo outpost = we_red
            // 三元续行：红方前哨信息。
            ? MakeOutpostInfo("前哨", unit->outpost_r_health(), unit->outpost_r_status(), ours, theirs)
            // 三元续行：蓝方前哨信息。
            : MakeOutpostInfo("前哨", unit->outpost_b_health(), unit->outpost_b_status(), ours, theirs);
    // 固定先基地后前哨。
    return {base, outpost};
}

/**
 * @brief 生成敌方基地和前哨的两行数据。
 * @param state 全局单位状态。
 * @param we_red 我方是否红方。
 * @param ours 我方颜色。
 * @param theirs 敌方颜色。
 * @return [基地, 前哨]；消息缺失时返回未知占位。
 */
std::array<BuildingInfo, 2> EnemyBuildings(const State &state, const bool we_red,
                                           // 参数续行：双方颜色。
                                           const ImU32 ours, const ImU32 theirs) {
    // 同 OurBuildings：仅在 optional 有值时取得指针。
    const GlobalUnitStatus *unit = state.global_unit_status.has_value() ? &*state.global_unit_status : nullptr;
    // 数据缺失时返回与我方相同结构的未知占位，由镜像参数控制显示方向。
    if (unit == nullptr) {
        // 基地和前哨的最大血量仍按各自协议口径填写。
        return {BuildingInfo{"基地", 0, 10000, "未知", RoboGo::ui::kTextSecondary, ""},
                // 参数续行：默认建筑信息结构初始化。
                BuildingInfo{"前哨", 0, 1000, "未知", RoboGo::ui::kTextSecondary, ""}};
    }
    // enemy_base_* 已是相对敌方基地的字段，因此 own_base=false，不再交换数值。
    BuildingInfo base = MakeBaseInfo("基地", unit->enemy_base_health(), unit->enemy_base_shield(), false,
                                     // 参数续行：敌方基地状态与前哨信息。
                                     unit->enemy_base_status(), ours, theirs);
    // 敌方前哨与我方阵营相反：我红读 b，我蓝读 r。
    BuildingInfo outpost = we_red
            // 三元续行：蓝方前哨信息。
            ? MakeOutpostInfo("前哨", unit->outpost_b_health(), unit->outpost_b_status(), ours, theirs)
            // 三元续行：红方前哨信息。
            : MakeOutpostInfo("前哨", unit->outpost_r_health(), unit->outpost_r_status(), ours, theirs);
    // 固定返回基地、前哨两行。
    return {base, outpost};
}

}  // namespace RoboGo::panel::detail
