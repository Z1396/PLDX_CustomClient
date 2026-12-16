// bottom_panel.cpp：底部「控制度带」的实现。
//
// 画一条双色控制度带（己方从左、对方从右）、上方大数字与标签、下方一行
// 总伤害/存活/图传清晰度摘要，以及可选的复活进度、重装装配状态行。
// 数据流：只读 State 的 global_unit_status（控制度/总伤害/基地血量）、
// robot_respawn_status、tech_core_motion_state_sync 与 red_robots/blue_robots。
// 设计要点：
// · 控制度比例用 g_last 静态平滑值（MoveTowards，速度 1.2/秒）逼近目标，
// 因为裁判系统按 1Hz 推送，硬切会让色带明显闪动；双方都为 0 时取 0.5 对半；
// · 图传清晰度 λ 由己方基地血量线性映射：10000 血 → 1.00，0 血 → 0.50（lambda = 1 - 掉血/20000），
// λ<0.75 转橙。代码里还留着一条 λ<0.5 的红色分支，但按这个映射 λ 的下限就是 0.50，那条分支
// 当前不可能触发——是规则口径变了还是公式该改，动之前先核对 2027 规则 5.6.1；
// · panel_height 由内容行数算出（CollectStatusLines）后写入 g_last_panel_height，左下角本车卡
// 通过 GetBottomPanelHeight() 读取、在下一帧让位。这是"按行数算"不是"按像素量"，行数一变高度就变；
// · 状态行只在有内容时产生（CollectStatusLines 返回空即不占位），底部条自然收缩。
// 依赖：ImGui（imgui_internal.h 提供 GetScale）、messages.pb.h、app/robot_registry.hpp、
// app/team_util.hpp、ui/hud_primitives.hpp、ui/theme.hpp。
// 注意：本文件不写 State；g_last_panel_height 是唯一的跨帧 UI 态，仅主线程访问。
// 2027-11-06 按「主界面定稿」：把两组长条 + 构成行合成一条居中的双色带，
// 控制度用大数字，总伤害 / 存活 / 图传清晰度压到一行；复活与装配状态仍在下方居中显示。
// 数据来源与缓动策略不变，只改呈现。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
#include "bottom_panel.hpp"
#include <algorithm>
#include <cstdio>
#include <numeric>
#include <string>

#include "app/robot_registry.hpp"
#include "app/team_util.hpp"
#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"
namespace {

// WithAlpha：把主题颜色转换为指定透明度。
using RoboGo::ui::WithAlpha;
// AddText：绘制左对齐 HUD 文本。
using RoboGo::ui::hud::AddText;
// AddTextCenteredIn：在指定水平区间内居中绘制文本。
using RoboGo::ui::hud::AddTextCenteredIn;
// AddTextRightAligned：绘制右对齐 HUD 文本。
using RoboGo::ui::hud::AddTextRightAligned;
// TextSize：按字号测量文本宽度，用于右侧排版。
using RoboGo::ui::hud::TextSize;

// 与顶部队伍条保持同一组「有血量」单位。
constexpr std::array<int, 4> kHudRobotIds = {1, 3, 4, 7};

// 上一帧底部条占用的高度：左下角本车卡靠它让位。
// 注意这是「按状态行数算出来的」，不是从 ImGui 量回来的——状态行增删时会立刻变化，
// 所以本车卡要读上一帧的值来让位，不能自己再算一遍。
float g_last_panel_height = 0.0f;

// 己方在总量中的占比；双方都为 0 时按对半，避免开局显示成一条纯对方色的空带。
// 思路：双方都为 0 时返回 0.5，避免开局显示成一条纯对方色的空带。
// 返回值：0.0~1.0 的比例。
float CalcAllyRatio(uint32_t ally, uint32_t enemy) {
    // 双方控制度之和先转 float，供比例计算。
    const float total = static_cast<float>(ally) + static_cast<float>(enemy);
    // 总和为 0 时显示对半，否则以己方控制度占总量作为比例。
    return total <= 0.0f ? 0.5f : static_cast<float>(ally) / total;
}

// 固定步长逼近目标比例：数据 1Hz，硬切会闪。
// 参数：max_delta —— 本帧允许的最大变化量（帧率无关，由 DeltaTime 换算）。
// 返回值：不会越过 target 的新比例。
float MoveTowards(float current, float target, float max_delta) {
    // 当前值小于目标时增加，但单帧不越过目标。
    return current < target ? std::min(current + max_delta, target)
                            // 当前值大于等于目标时减少；相等时 min 分支仍返回目标值。
                            : std::max(current - max_delta, target);
}

// 复活 / 装配等状态文本；没有内容就不产生行，让底部条自然收缩。
struct StatusLine {
    // 状态行正文；空字符串不会被加入列表。
    std::string text;
    // 状态行颜色，由具体状态类型决定。
    ImVec4 color;
};

/**
 * @brief 收集复活进度与重装装配状态两类可选状态行。
 * @note 思路：只在对应 optional 存在且状态有效时才 push_back；装配状态把「已放入 / 已平移 / 已旋转」用 std::accumulate 拼成箭头链，并附上 remain_time_step
 *        倒计时。返回空 vector 时底部条自动变矮。
 */
std::vector<StatusLine> CollectStatusLines(const State &state) {
    // 收集本帧需要显示的状态行，空列表表示不占额外高度。
    std::vector<StatusLine> lines;
    // 仅在复活状态存在且正在等待复活时生成进度行。
    if (state.robot_respawn_status.has_value() && state.robot_respawn_status->is_pending_respawn()) {
        // 取复活协议快照，避免重复解引用 optional。
        const auto &respawn = *state.robot_respawn_status;
        // 拼接当前复活进度与总进度。
        lines.push_back({"复活进度: " + std::to_string(respawn.current_respawn_progress())
                                 // 进度行使用黄色。
                                 + "/" + std::to_string(respawn.total_respawn_progress()),
                         // 结束复活状态行的构造。
                         ImVec4(1.0f, 1.0f, 0.3f, 1.0f)});
    // 结束复活 pending 判断。
    }
    // 科技核心同步存在时才可能显示装配状态。
    if (state.tech_core_motion_state_sync.has_value()) {
        // 取核心状态快照。
        const auto &sync = *state.tech_core_motion_state_sync;
        // basic_state 2=运动中、3=已到位，其余状态不生成底部行。
        if (sync.basic_state() >= 2 && sync.basic_state() <= 3) {
            // 先构造装配状态正文，再按具体阶段补充。
            std::string status_text;
            // 状态 2 表示核心正在移动。
            if (sync.basic_state() == 2) {
                // 直接使用“科技核心移动中”文案。
                status_text = "科技核心移动中";
            // 状态 3 进一步读取已完成的装配步骤。
            } else {
                // 收集已完成的“放入/平移/旋转”步骤。
                std::vector<std::string> steps;
                // putin_state==1 表示已放入。
                if (sync.putin_state() == 1) steps.push_back("已放入");
                // move_state==1 表示已平移。
                if (sync.move_state() == 1) steps.push_back("已平移");
                // rotate_state==1 表示已旋转。
                if (sync.rotate_state() == 1) steps.push_back("已旋转");
                // 没有任何已完成步骤时显示等待装配。
                status_text = steps.empty() ? "等待装配"
                                            // 有步骤时用 accumulate 拼接完整状态链。
                                            : "装配中: " + std::accumulate(
                                                      // 从空字符串开始遍历步骤。
                                                      steps.begin(), steps.end(), std::string(),
                                                      // 拼接函数：首项不加箭头，后续项追加“ -> ”。
                                                      [](const std::string &a, const std::string &b) {
                                                          // 返回累积后的字符串。
                                                          return a.empty() ? b : a + " -> " + b;
                                                      // 结束 accumulate。
                                                      });
            }
            // 服务器给出正的阶段剩余时间时追加倒计时。
            if (sync.remain_time_step() > 0) {
                // 把剩余秒数拼到状态正文末尾。
                status_text += " (" + std::to_string(sync.remain_time_step()) + "s)";
            }
            // 装配状态使用青色，并加入底部状态行列表。
            lines.push_back({"重装装配状态: " + status_text, ImVec4(0.3f, 0.8f, 1.0f, 1.0f)});
        }
    }
    // 返回实际需要绘制的状态行。
    return lines;
}

// 图传清晰度提示：2027 规则 5.6.1，己方基地掉血会让图传按 λ² 降采样。
// 思路：2027 规则 5.6.1，λ = 1 - (10000 - base_health)/20000；满血或 λ>0.98 时不提示，
//       λ<0.75 转橙、<0.5 转红。text/color 为出参，未触发时 text 保持空串。
void ComputeQualityHint(const GlobalUnitStatus &unit_status, std::string &text, ImVec4 &color) {
    // 默认图传提示为灰色。
    color = ImVec4(0.70f, 0.70f, 0.70f, 1.0f);
    // 基地血量满 10000 或以上时不提示图传损失。
    if (unit_status.base_health() >= 10000) {
        // 保持 text 为空并提前返回，调用方据此不绘制提示。
        return;
    }
    // 按基地掉血量计算 λ：每掉 20000 血降低 1，因此 10000 血对应 1、0 血对应 0.5。
    const float lambda = 1.0f - static_cast<float>(10000 - unit_status.base_health()) / 20000.0f;
    // λ 大于 0.98 时损失很小，不显示提示。
    if (lambda > 0.98f) {
        // 同样保持空文本并返回。
        return;
    }
    // 图传数值使用短文本缓冲区。
    char buffer[32];
    // 格式化为两位小数的 λ。
    std::snprintf(buffer, sizeof(buffer), "图传 %.2f", lambda);
    // 写入出参 text，调用方仅在非空时绘制。
    text = buffer;
    // λ 小于 0.5 时使用红色；当前公式下限为 0.5，因此该分支实际不可达。
    if (lambda < 0.5f) {
        // 设置严重警告红色。
        color = ImVec4(0.95f, 0.30f, 0.30f, 1.0f);
    // λ 小于 0.75 但不低于 0.5 时使用橙色。
    } else if (lambda < 0.75f) {
        // 设置警告橙色。
        color = ImVec4(0.95f, 0.60f, 0.15f, 1.0f);
    }
}

/**
 * @brief 数出己方四台有血量单位中仍存活的数量。
 * @note 思路：按 we_are_red 选 red_robots/blue_robots，遍历 kHudRobotIds 用 health>0 判定；未同步的单位 health 为 0
 *        会被计为阵亡，与顶部队伍条口径一致。
 */
int CountAlive(const State &state, bool we_are_red) {
    // 根据阵营选择红方或蓝方机器人数组，索引即 robot_id-1。
    const RobotStatus *robots = we_are_red ? state.red_robots : state.blue_robots;
    // 存活计数从 0 开始。
    int alive = 0;
    // 只统计顶部队伍条使用的四台有血量单位。
    for (int id : kHudRobotIds) {
        // health>0 视为存活；未同步单位的 0 血量会被计为阵亡。
        if (robots[id - 1].health > 0) {
            // 存活数加一。
            ++alive;
        }
    }
    // 返回四台单位中的存活数量。
    return alive;
}

// 双色带：己方从左、对方从右，中间一根 50% 刻度。
// 思路：先铺满底槽，再按 clamp 后的 ally_ratio 分两段填充，两段各自只圆角外侧，
//       避免交界处出现缺口；任一段宽度 <=1px 时直接不画，防止极端比例下的绘制噪点。
void DrawControlBand(ImDrawList *draw_list, const ImVec2 &top_left, float width, float height,
                     float ally_ratio, ImU32 ally_color, ImU32 enemy_color, const RoboGo::ui::hud::Colors &colors) {  // ally/enemy_color 为双方阵营色，colors 提供槽位、边框等主题色。
    // 圆角取带高的一半，形成胶囊形色带。
    const float rounding = height * 0.5f;
    // 按 clamp 后的己方比例计算双色分界 x，避免越界。
    const float split_x = top_left.x + width * std::clamp(ally_ratio, 0.0f, 1.0f);
    // 色带右边界等于左边界加总宽度。
    const float right_x = top_left.x + width;
    // 色带下边界由顶部 y 加高度得到。
    const float bottom_y = top_left.y + height;
    // 先绘制整条深色底槽，防止分界处露出背景。
    draw_list->AddRectFilled(top_left, ImVec2(right_x, bottom_y), colors.slot, rounding);
    // 己方段宽度大于 1px 才绘制，避免极端比例出现噪点。
    if (split_x - top_left.x > 1.0f) {
        // 绘制从左边界到分界点的己方颜色。
        draw_list->AddRectFilled(top_left, ImVec2(split_x, bottom_y), ally_color, rounding,
                                 // 只圆角左侧两个角，右侧由对方段衔接。
                                 ImDrawFlags_RoundCornersLeft);
    }
    // 对方段宽度大于 1px 才绘制。
    if (right_x - split_x > 1.0f) {
        // 绘制从分界点到右边界的对方颜色。
        draw_list->AddRectFilled(ImVec2(split_x, top_left.y), ImVec2(right_x, bottom_y), enemy_color,
                                 // 只圆角右侧两个角，保持中间接缝平直。
                                 rounding, ImDrawFlags_RoundCornersRight);
    }
    // 计算 50% 刻度的 x 坐标。
    const float mid_x = top_left.x + width * 0.5f;
    // 在色带中线绘制一条半透明黑色竖线。
    draw_list->AddLine(ImVec2(mid_x, top_left.y + 1.0f), ImVec2(mid_x, bottom_y - 1.0f),
                       // 竖线上下各内缩 1px，避免盖住圆角。
                       IM_COL32(0, 0, 0, 150), 1.0f);
    // 最后绘制整圈细描边。
    draw_list->AddRect(top_left, ImVec2(right_x, bottom_y), colors.border, rounding, 0.5f);
}

}  // namespace

/**
 * @brief 在屏幕底部居中绘制控制度带与状态行。
 * @param state 只读全局状态。
 * @note 思路：先由状态行数算出 panel_height 与 panel_top，开一个全宽、透明、无输入的窗口；依次画状态行、控制度大数字、平滑后的双色带、摘要行；最后把算出的高度写回 g_last_panel_height（Begin
 *        失败的提前返回分支也写，避免让位信息陈旧）。
 */
void ShowBottomPanel(const State &state) {
    // 主视口尺寸决定全宽窗口和底部位置。
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;
    // DPI 缩放系数；所有布局常数以 1280×800 为基准。
    const float s = ImGui::GetScale();
    // 取得当前主题的 HUD 颜色集合。
    const RoboGo::ui::hud::Colors colors = RoboGo::ui::hud::MakeColors();
    // 先收集可选状态行，其数量参与面板高度计算。
    const std::vector<StatusLine> status_lines = CollectStatusLines(state);

    // 底部安全边距 28 基准像素，避开屏幕边缘。
    const float bottom_margin = 28.0f * s;
    // 控制度大数字所在行高。
    const float row1_h = 20.0f * s;
    // 数字行与双色带之间的间距。
    const float gap1 = 9.0f * s;
    // 双色带高度。
    const float band_h = 6.0f * s;
    // 色带与摘要行之间的间距。
    const float gap2 = 9.0f * s;
    // 总伤害/存活/图传摘要行高。
    const float row2_h = 12.0f * s;
    // 每条复活或装配状态行的高度。
    const float status_line_h = 14.0f * s;
    // 总高度=顶部余量+状态行总高+数字行/色带/摘要及各自间距。
    const float panel_height = 4.0f * s + static_cast<float>(status_lines.size()) * status_line_h
                               // 最后加入底部安全边距。
                               + row1_h + gap1 + band_h + gap2 + row2_h + bottom_margin;
    // 面板顶部 y=视口高度-内容总高度，使底部贴住安全边距。
    const float panel_top = viewport_size.y - panel_height;

    // 窗口不参与导航、装饰、移动和设置保存。
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          // 无背景，避免覆盖游戏画面。
                                          | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
                                          // NoInputs 让底部条不拦截鼠标。
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs;
    // 强制把窗口放到计算出的面板顶部。
    ImGui::SetNextWindowPos(ImVec2(0, panel_top), ImGuiCond_Always);
    // 窗口宽度覆盖整个视口，高度使用按行数计算的 panel_height。
    ImGui::SetNextWindowSize(ImVec2(viewport_size.x, panel_height), ImGuiCond_Always);
    // Begin 失败（例如被裁剪）时仍需配对 End。
    if (!ImGui::Begin("BottomPanel", nullptr, window_flags)) {
        // 结束窗口。
        ImGui::End();
        // 即使本帧不可见也更新高度，避免左下本车卡使用陈旧让位值。
        g_last_panel_height = panel_height;
        // 提前返回，不执行后续绘制。
        return;
    }

    // 取得底部窗口的绘制列表。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    // 双色带固定宽 400 基准像素。
    const float band_w = 400.0f * s;
    // 水平居中计算左边界。
    const float band_left = (viewport_size.x - band_w) * 0.5f;
    // 记录右边界，供数字和摘要右对齐。
    const float band_right = band_left + band_w;
    // 首条状态行从面板顶部下 4 基准像素开始。
    float y = panel_top + 4.0f * s;

    // 按收集顺序绘制复活和装配状态行。
    for (const auto &line : status_lines) {
        // 在整个视口宽度内居中，而不是只在 400px 色带内居中。
        AddTextCenteredIn(draw_list, 0.0f, viewport_size.x, y,
                          // 将 ImVec4 转为 ImU32，并以 10px 字号绘制。
                          ImGui::ColorConvertFloat4ToU32(line.color), line.text.c_str(), 10);
        // 每画一条状态行，y 增加一个固定行高。
        y += status_line_h;
    }

    // WeAreRed 决定当前登录方属于红还是蓝。
    const bool we_are_red = RoboGo::app::team_util::WeAreRed(state);
    // 己方颜色随阵营切换。
    const ImU32 ally_color = we_are_red ? colors.red : colors.blue;
    // 对方使用相反阵营色。
    const ImU32 enemy_color = we_are_red ? colors.blue : colors.red;
    // 己方大数字颜色由阵营色提亮得到。
    const ImU32 ally_number_color = RoboGo::ui::Tint(ally_color, 0.0f, 0.30f);
    // 对方大数字使用对应提亮色。
    const ImU32 enemy_number_color = RoboGo::ui::Tint(enemy_color, 0.0f, 0.30f);

    // 双方控制度和总伤害先初始化为 0，缺状态时不保留上一帧旧值。
    uint32_t cp_ally = 0, cp_enemy = 0, dmg_ally = 0, dmg_enemy = 0;
    // 图传提示文本为空表示不绘制。
    std::string quality_text;
    // 图传提示默认灰色。
    ImVec4 quality_color(0.70f, 0.70f, 0.70f, 1.0f);
    // 仅在全局单位状态已同步时读取控制度、伤害和基地血量。
    if (state.global_unit_status.has_value()) {
        // 取全局后勤/单位状态快照，类型为 GlobalUnitStatus。
        const GlobalUnitStatus &unit = *state.global_unit_status;
        // 己方总控制度。
        cp_ally = unit.total_cp_ally();
        // 对方总控制度。
        cp_enemy = unit.total_cp_enemy();
        // 己方总伤害。
        dmg_ally = unit.total_damage_ally();
        // 对方总伤害。
        dmg_enemy = unit.total_damage_enemy();
        // 根据己方基地血量计算图传 λ 与提示颜色。
        ComputeQualityHint(unit, quality_text, quality_color);
    }

    // 跨帧保存实际显示的控制度比例，首帧从对半开始。
    static float cp_ratio_shown = 0.5f;
    // 每帧向最新目标比例靠近。
    cp_ratio_shown = MoveTowards(cp_ratio_shown, CalcAllyRatio(cp_ally, cp_enemy),
                                 // 最大变化量=帧秒数×1.2，即约 0.83 秒走完整个 0~1 范围，与帧率无关。
                                 ImGui::GetIO().DeltaTime * 1.2f);

    // 第一行：标签 + 己方/对方大数字
    // 在色带左上方绘制“控制度”标签。
    AddText(draw_list, ImVec2(band_left, y + 3.0f * s), colors.dim, "控制度", 10);
    // 把己方控制度转为十进制文本。
    const std::string cp_ally_text = std::to_string(cp_ally);
    // 把对方控制度转为十进制文本。
    const std::string cp_enemy_text = std::to_string(cp_enemy);
    // 按 17px 字号测量对方数字宽度，以向左布置冒号和己方数字。
    const float cp_enemy_w = TextSize(cp_enemy_text.c_str(), 17).x;
    // 对方大数字右对齐到 band_right。
    AddTextRightAligned(draw_list, band_right, y, enemy_number_color, cp_enemy_text.c_str(), 17);
    // 冒号放在对方数字左侧 12px，并与标签纵向对齐。
    AddTextRightAligned(draw_list, band_right - cp_enemy_w - 12.0f * s, y + 3.0f * s,
                        // 使用弱化颜色绘制冒号。
                        colors.dim, ":", 10);
    // 己方大数字再放在冒号左侧 24px。
    AddTextRightAligned(draw_list, band_right - cp_enemy_w - 24.0f * s, y,
                        // 己方数字使用阵营提亮色和 17px 字号。
                        ally_number_color, cp_ally_text.c_str(), 17);
    // 数字行结束，y 移动到色带顶部。
    y += row1_h + gap1;

    // 双色带
    // 绘制平滑后的控制度双色带。
    DrawControlBand(draw_list, ImVec2(band_left, y), band_w, band_h, cp_ratio_shown,
                    // 传入居中的矩形、当前比例、双方颜色和主题色。
                    ally_color, enemy_color, colors);
    // 色带结束后移动到摘要行 y。
    y += band_h + gap2;

    // 第二行：总伤害 / 存活 / 图传清晰度
    char second_text[96];
    // 格式化“总伤害 己方 : 对方”。
    std::snprintf(second_text, sizeof(second_text), "总伤害 %u : %u", dmg_ally, dmg_enemy);
    // 在色带左侧绘制总伤害摘要。
    AddText(draw_list, ImVec2(band_left, y), colors.dim, second_text, 9.5f);
    // 根据总伤害文本宽度计算后续图传提示的 x。
    float second_x = band_left + TextSize(second_text, 9.5f).x + 12.0f * s;
    // 仅在 ComputeQualityHint 生成了文本时绘制图传信息。
    if (!quality_text.empty()) {
        // 在总伤害右侧绘制图传 λ。
        AddText(draw_list, ImVec2(second_x, y), ImGui::ColorConvertFloat4ToU32(quality_color),
                // 使用按损失程度计算的提示颜色。
                quality_text.c_str(), 9.5f);
    }
    // 存活人数使用独立短缓冲区。
    char alive_text[32];
    // 格式化“存活 N / 4”，N 来自四台单位血量统计。
    std::snprintf(alive_text, sizeof(alive_text), "存活 %d / 4", CountAlive(state, we_are_red));
    // 存活摘要右对齐到色带右端。
    AddTextRightAligned(draw_list, band_right, y, colors.text2, alive_text, 9.5f);

    // 结束底部窗口。
    ImGui::End();
    // 记录本帧实际使用的高度，供下一帧本车卡让位。
    g_last_panel_height = panel_height;
}

/**
 * @brief 返回底部条上一帧占用的高度（供其它贴底面板让位）。
 * @return 像素高度；首帧（本函数尚未被调用过）为 0，调用方需能容忍。
 */
float GetBottomPanelHeight() {
    // 读取最近一次 ShowBottomPanel 写入的高度；首帧可能为 0。
    return g_last_panel_height;
}
