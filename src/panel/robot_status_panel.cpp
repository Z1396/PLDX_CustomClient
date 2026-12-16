// robot_status_panel.cpp：己方机器人「本车卡」的实现。
//
// 在一张圆角卡片里显示本车身份/等级、32px 大血量数字与血条、热量/弹量/缓冲能量
// 三栏，以及底部两行 42mm 装配权限与设备连接状态。
// 数据流：只读 State。血量/等级/上限取 robot_static_status 与 robot_dynamic_status，
// 设备状态取 robot_module_status；任一 optional 缺失时按 0 处理并显示「未知」，
// 绝不臆测数值，也不因缺数据崩溃。
// 设计要点：
// · 全部 ImDrawList 自绘，窗口带 NoInputs/NoBackground，不参与布局流也不抢交互；
// · 所有坐标以卡片左上角为原点乘 ImGui::GetScale()，保证高 DPI 下对齐；
// · 兵种名统一查 robot_registry::kRobotTypes，避免面板各写一份中文名；
// · 设备离线列表按 UTF-8 码点边界裁短（FitLine），防止长中文把卡片撑破；
// · 自瞄 / 小陀螺状态由顶部胶囊常驻显示，本卡刻意不重复。
// 依赖：ImGui（imgui_internal.h 提供 GetScale）、app/robot_registry.hpp、app/team_util.hpp、
// ui/format_utils.hpp、ui/hud_primitives.hpp、ui/theme.hpp。
// 注意：本文件不写 State、不发上行指令；卡片尺寸由主窗口的布局函数决定。
// 2027-11-06 按「主界面定稿」：由堆叠的彩色文字+进度条，改为一张卡片
// （身份 + 32px 大血量数字 + 血条 + 热量/弹量/缓冲能量三栏）。
// 设备连接状态、42mm 装配权限保留在卡片底部两行；自瞄/小陀螺只在顶部胶囊显示，本卡不再重复。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
// [/pch-split]
#include "robot_status_panel.hpp"
#include <cstdio>
#include <string>

#include "app/robot_registry.hpp"
// WeAreRed：本车卡按当前阵营取红/蓝
#include "app/team_util.hpp"
#include "ui/format_utils.hpp"
#include "ui/hud_primitives.hpp"
#include "ui/theme.hpp"
namespace {

// 主题透明度辅助函数。
using RoboGo::ui::WithAlpha;
// HUD 左对齐文字辅助函数。
using RoboGo::ui::hud::AddText;
// HUD 右对齐文字辅助函数。
using RoboGo::ui::hud::AddTextRightAligned;
// 按指定字号测量文本宽度。
using RoboGo::ui::hud::TextSize;

// 把过长的一行按 UTF-8 字符边界裁短，尾部加省略号，避免压出卡片。
// 思路：PushFont 后循环调用 CalcTextSize，每次从末尾删掉「一个完整码点」——
//       通过 &0xC0==0x80 跳过续字节回到起始字节，保证中文不会被截成非法 UTF-8。
// 参数：text —— 原文；max_width —— 像素上限；font_size —— 度量用的基准字号。
// 返回值：裁短后的副本；若真的裁过，末尾再让出一个码点并补「…」。
std::string FitLine(const std::string &text, float max_width, float font_size) {
    // 用目标字号压入字体，保证宽度裁剪与实际绘制一致。
    ImGui::PushFont(ImGui::GetFont(), font_size);
    // 先复制原文，裁剪只作用于局部副本。
    std::string result = text;
    // 记录是否发生过裁剪，决定是否补省略号。
    bool trimmed = false;
    // 只要当前文本超宽且非空，就继续删除末尾码点。
    while (!result.empty() && ImGui::CalcTextSize(result.c_str()).x > max_width) {
        // 从最后一个字节开始寻找 UTF-8 码点首字节。
        std::size_t i = result.size() - 1;
        // 0x80 前缀的字节都是续字节，继续向前回退。
        while (i > 0 && (static_cast<unsigned char>(result[i]) & 0xC0u) == 0x80u) {
            // 跳到前一个字节，直到落在完整字符边界。
            --i;
        }
        // 删除从该码点首字节到末尾的内容。
        result.erase(i);
        // 标记原文已被裁短。
        trimmed = true;
    }
    // 恢复进入函数前的字体栈。
    ImGui::PopFont();
    // 只有真正裁过且仍有内容时才追加省略号。
    if (trimmed && !result.empty()) {
        // 再次定位最后一个完整码点。
        std::size_t i = result.size() - 1;
        // 跳过末尾字符的 UTF-8 续字节。
        while (i > 0 && (static_cast<unsigned char>(result[i]) & 0xC0u) == 0x80u) {
            // 回退到该字符的首字节。
            --i;
        }
        // 再删掉一个完整字符，为省略号腾出位置。
        result.erase(i);
        // 追加 UTF-8 省略号，不产生半个中文字符。
        result += "…";
    }
    // 返回可安全绘制的一行文本。
    return result;
}

// 10 个模块的连接状态（顺序与协议字段一致）。
// CollectOfflineModules 里用 static_assert 校验它与状态数组等长，防止改协议时漏项。
const char *const kModuleNames[] = {
        // 前五个模块：主控、电源、图传、RFID、UWB。
        "主控", "电源管理", "图传", "RFID", "UWB",
        // 后五个模块：装甲板、大小弹丸、电容和灯条。
        "装甲板", "小弹丸", "大弹丸", "超级电容", "灯条"};

/**
 * @brief 汇总离线/安装不规范的模块名，供卡片底部一行显示。
 * @param state 只读状态；has_any —— 出参，是否存在异常模块。
 * @note 思路：把 10 个协议字段按 kModuleNames 顺序装进局部数组，status==1 视为在线跳过，==2 追加「(安装不规范)」；has_any 作为出参告诉调用方是否要标红。
 * @note 返回值：无数据时「未知」，全在线「全部在线」，否则逗号分隔的模块列表。
 */
std::string CollectOfflineModules(const State &state, bool &has_any) {
    // 先清空异常输出标志。
    has_any = false;
    // 异常模块名按需追加到这个字符串。
    std::string result;
    // 模块状态 optional 缺失时不能推断在线或离线。
    if (!state.robot_module_status.has_value()) {
        // 直接显示“未知”，同时保持 has_any=false。
        return "未知";
    }
    // 按 kModuleNames 的协议顺序收集十个状态字段。
    const uint32_t status[] = {
            // 主控状态。
            state.robot_module_status->main_controller(),
            // 电源管理状态。
            state.robot_module_status->power_manager(),
            // 图传状态。
            state.robot_module_status->video_transmission(),
            // RFID 状态。
            state.robot_module_status->rfid(),
            // UWB 状态。
            state.robot_module_status->uwb(),
            // 装甲板状态。
            state.robot_module_status->armor(),
            // 小弹丸模块状态。
            state.robot_module_status->small_shooter(),
            // 大弹丸模块状态。
            state.robot_module_status->big_shooter(),
            // 超级电容状态。
            state.robot_module_status->capacitor(),
            // 灯条状态。
            state.robot_module_status->light_strip()};
    // 编译期确保名称表和状态字段数组一一对应。
    static_assert(std::size(kModuleNames) == std::size(status));
    // 逐个检查十个模块状态。
    for (size_t i = 0; i < std::size(status); ++i) {
        // 协议 1 表示在线，无需加入异常列表。
        if (status[i] == 1) {
            // 跳过在线模块，继续检查下一项。
            continue;
        }
        // 已有前一项时先添加分隔符。
        if (!result.empty()) {
            // 使用逗号和空格连接异常模块。
            result += ", ";
        }
        // 追加异常模块名称。
        result += kModuleNames[i];
        // 协议 2 表示安装不规范，而非普通离线。
        if (status[i] == 2) {
            // 在模块名后标注安装不规范。
            result += "(安装不规范)";
        }
    }
    // 只要列表非空就存在异常，供调用方标红。
    has_any = !result.empty();
    // 有异常返回列表，否则在有数据时返回“全部在线”。
    return has_any ? result : "全部在线";
}

}  // namespace

/**
 * @brief 绘制本车卡（血量、热量、弹量、缓冲能量、等级、模式与设备状态）。
 * @param state 只读全局状态。
 * @note 思路：先开透明无输入窗口并取窗口矩形，按 s=GetScale() 依次画卡面、身份行、32px 大血量 + 上限、血条、三栏指标、底部两行。所有协议字段先判 has_value()
 *        ，缺失按 0 处理；RatioOf 内部已处理 max=0，不会除零。
 */
void ShowRobotStatusPanel(const State &state) {
    // 本卡只显示、不导航、不拖动、不保存设置，也不接收鼠标输入。
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          // 无移动和背景，作为纯 HUD 覆盖层。
                                          | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground
                                          // NoInputs 保证不会拦截小地图或其他面板操作。
                                          | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs;
    // 窗口被裁剪或折叠时不绘制。
    if (!ImGui::Begin("VehicleStatusPanel", nullptr, window_flags)) {
        // 提前返回前仍需配对 End。
        ImGui::End();
        // 本帧跳过卡片内容。
        return;
    }

    // 窗口左上角屏幕坐标，是全部自绘坐标的基准。
    const ImVec2 origin = ImGui::GetWindowPos();
    // 主窗口布局分配给本卡的宽高。
    const ImVec2 size = ImGui::GetWindowSize();
    // 使用当前窗口绘制列表直接绘制几何图形和文字。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    // DPI 缩放系数，1280×800 下的基准尺寸据此换算。
    const float s = ImGui::GetScale();
    // 为主题与 HUD 辅助函数建立短别名。
    namespace ui = RoboGo::ui;

    // 主要文字颜色，例如血量和机器人名。
    const ImU32 text = ui::kTextPrimary;
    // 次级数值文字颜色。
    const ImU32 text2 = ui::kTextSecondary;
    // 标签、上限和设备信息等弱化文字颜色。
    const ImU32 dim = ui::kTextTertiary;
    // 本车卡的身份块与血条跟随当前登录阵营：蓝方登录时用蓝色，而不是固定红色。
    // 当前阵营色：红方红色、蓝方蓝色，用于身份块和血条。
    const ImU32 team_color = RoboGo::app::team_util::WeAreRed(state) ? ui::kTeamRed : ui::kTeamBlue;
    // 卡片描边颜色。
    const ImU32 border = ui::kBorder;
    // 血条和能量轨道的槽位颜色，低透明度白。
    const ImU32 slot = WithAlpha(0xFFFFFFFFu, 18);

    // 卡面
    draw_list->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                             // 卡片底色使用一级表面色并保留约 84% 不透明度。
                             WithAlpha(ui::kSurface1, 215), 14.0f * s);
    // 绘制 0.5 基准像素描边。
    draw_list->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), border, 14.0f * s, 0.5f);

    // 数据（缺状态时全部按 0 处理，不臆测）
    // 静态状态决定上限、等级、热量/缓冲上限和身份。
    const bool has_static = state.robot_static_status.has_value();
    // 动态状态决定当前血量、热量、弹量、缓冲和经验。
    const bool has_dynamic = state.robot_dynamic_status.has_value();
    // 当前血量；动态数据缺失时按 0。
    const uint32_t current_health = has_dynamic ? state.robot_dynamic_status->current_health() : 0;
    // 血量上限；静态数据缺失时按 0，比例函数会处理除零。
    const uint32_t max_health = has_static ? state.robot_static_status->max_health() : 0;
    // 机器人等级。
    const uint32_t level = has_static ? state.robot_static_status->level() : 0;
    // 热量上限，用作热量数值分母和比例轨道。
    const uint32_t max_heat = has_static ? state.robot_static_status->max_heat() : 0;
    // 缓冲能量上限。
    const uint32_t max_buffer = has_static ? state.robot_static_status->max_buffer_energy() : 0;
    // 当前热量是协议浮点数，显示时取整。
    const float current_heat = has_dynamic ? state.robot_dynamic_status->current_heat() : 0.0f;
    // 当前缓冲能量。
    const uint32_t current_buffer = has_dynamic ? state.robot_dynamic_status->current_buffer_energy() : 0;
    // 剩余弹量；协议没有提供本卡可用的弹量上限。
    const uint32_t ammo = has_dynamic ? state.robot_dynamic_status->remaining_ammo() : 0;
    // 当前经验值。
    const uint32_t exp = has_dynamic ? state.robot_dynamic_status->current_experience() : 0;
    // 升级所需经验值。
    const uint32_t exp_next = has_dynamic ? state.robot_dynamic_status->experience_for_upgrade() : 0;
    // 编号对 100 取模得到阵营无关的兵种槽位。
    const int self_id = has_static ? static_cast<int>(state.robot_static_status->robot_id() % 100) : 0;

    // 卡片左右内边距，16 基准像素。
    const float pad = 16.0f * s;
    // 内容宽度等于卡宽减去两侧内边距。
    const float inner_w = size.x - pad * 2.0f;
    // 内容右边界的屏幕 x 坐标。
    const float right = origin.x + size.x - pad;

    // 身份行
    const float head_y = origin.y + 14.0f * s;
    // 绘制身份行左侧的阵营色圆角方块。
    draw_list->AddRectFilled(ImVec2(origin.x + pad, head_y + 1.0f * s),
                             // 方块为 17×18 基准像素。
                             ImVec2(origin.x + pad + 17.0f * s, head_y + 18.0f * s), team_color, 4.0f * s);
    // 在阵营方块中央绘制白色小标记。
    draw_list->AddRectFilled(ImVec2(origin.x + pad + 5.5f * s, head_y + 7.5f * s),
                             // 标记使用近不透明白色。
                             ImVec2(origin.x + pad + 11.5f * s, head_y + 13.5f * s),
                             IM_COL32(255, 255, 255, 235), 1.0f * s);  // 白色标记的透明度为 235。
    // 默认名称覆盖未知或同步前状态。
    std::string self_name = "未知机器人";
    // 1~9 对应机器人注册表中的兵种索引 0~8。
    if (self_id >= 1 && self_id <= 9) {
        // 从统一注册表查中文名，避免各面板维护不同名称。
        self_name = RoboGo::app::robot_registry::kRobotTypes[self_id - 1].standalone;
    // 编号 0 作为“本车”的特殊显示兜底。
    } else if (self_id == 0) {
        // 设置本车兜底名称。
        self_name = "本车";
    }
    // 在阵营图标右侧绘制机器人名称。
    AddText(draw_list, ImVec2(origin.x + pad + 25.0f * s, head_y + 3.0f * s), text, self_name.c_str(), 11.5f);

    // 等级与经验使用短缓冲区格式化。
    char level_text[48];
    // 生成“Lv.等级 · 当前经验/升级经验”。
    std::snprintf(level_text, sizeof(level_text), "Lv.%u · %u/%u", level, exp, exp_next);
    // 把等级经验行对齐到卡片右侧。
    AddTextRightAligned(draw_list, right, head_y + 4.0f * s, dim, level_text, 9.5f);

    // 大血量数字
    // 当前血量的文本缓冲区。
    char hp_text[32];
    // 把当前血量转为无符号十进制文本。
    std::snprintf(hp_text, sizeof(hp_text), "%u", current_health);
    // 血量上限文本缓冲区。
    char hp_max_text[32];
    // 生成“/ 最大血量”后缀。
    std::snprintf(hp_max_text, sizeof(hp_max_text), "/ %u", max_health);
    // 大血量行距离卡片顶部 38 基准像素。
    const float hp_y = origin.y + 38.0f * s;
    // 按 32px 字号测量当前血量宽度，用于放置上限。
    const ImVec2 hp_size = TextSize(hp_text, 32);
    // 以 32px 大字号绘制当前血量。
    AddText(draw_list, ImVec2(origin.x + pad, hp_y), text, hp_text, 32);
    // 在大数字右侧、略靠下位置绘制血量上限。
    AddText(draw_list, ImVec2(origin.x + pad + hp_size.x + 7.0f * s, hp_y + 19.0f * s),
            // 参数续行：血量最大值文本与字号。
            dim, hp_max_text, 12);

    // 血条
    // 血条位于卡片顶部下 78 基准像素。
    const float bar_y = origin.y + 78.0f * s;
    // 先画 5 基准像素高的圆角空槽。
    draw_list->AddRectFilled(ImVec2(origin.x + pad, bar_y), ImVec2(right, bar_y + 5.0f * s), slot, 3.0f * s);
    // 当前血量/最大血量，RatioOf 将结果限制在合法范围。
    const float hp_ratio = RoboGo::ui::RatioOf(current_health, max_health);
    // 比例为 0 时不画填充，避免出现宽度为 0 的图元。
    if (hp_ratio > 0.0f) {
        // 按比例绘制阵营色血量填充。
        draw_list->AddRectFilled(ImVec2(origin.x + pad, bar_y),
                                 // 填充宽度只占用内容区，不越过右侧内边距。
                                 ImVec2(origin.x + pad + inner_w * hp_ratio, bar_y + 5.0f * s),
                                 // 参数续行：阵营颜色与线宽。
                                 team_color, 3.0f * s);
    }

    // 三栏指标：热量 / 弹量 / 缓冲能量
    // 三栏指标之间的水平间距。
    const float metric_gap = 10.0f * s;
    // 内容宽度扣除两个间距后三等分。
    const float metric_w = (inner_w - metric_gap * 2.0f) / 3.0f;
    // 指标区距卡片顶部 92 基准像素。
    const float metric_top = origin.y + 92.0f * s;
    // 热量显示缓冲区。
    char heat_text[32];
    // 生成“当前热量 / 热量上限”，当前值取整。
    std::snprintf(heat_text, sizeof(heat_text), "%.0f / %u", current_heat, max_heat);
    // 弹量显示缓冲区。
    char ammo_text[32];
    // 弹量只显示当前剩余值，不伪造上限。
    std::snprintf(ammo_text, sizeof(ammo_text), "%u", ammo);
    // 缓冲能量显示缓冲区。
    char buffer_text[32];
    // 生成“当前缓冲 / 缓冲上限”。
    std::snprintf(buffer_text, sizeof(buffer_text), "%u / %u", current_buffer, max_buffer);

    // 三栏指标的显示数据：标签、格式化后的数值、血条比例、是否画轨道。
    // 弹量没有协议上限，故 ratio=0 / show_track=false；热量与缓冲能量才显示细轨道。
    struct Metric {
        // 指标标签，例如热量、弹量、缓冲能量。
        const char *label;
        // 已格式化的指标值文本。
        const char *value;
        // 细轨道填充比例；无上限的弹量固定为 0。
        float ratio;
        // 是否绘制轨道，弹量因缺少上限而为 false。
        bool show_track;
    };
    // 按热量、弹量、缓冲能量的固定顺序组织三栏。
    const Metric metrics[] = {
            // 热量比例由当前热量转整数后与最大热量计算。
            {"热量", heat_text, RoboGo::ui::RatioOf(static_cast<uint32_t>(current_heat), max_heat), true},
            // 弹量不显示轨道，因为协议未提供上限。
            {"弹量", ammo_text, 0.0f, false},
            // 缓冲能量使用当前值与最大缓冲计算比例。
            {"缓冲能量", buffer_text, RoboGo::ui::RatioOf(current_buffer, max_buffer), true},
    };
    // 依次绘制三栏指标。
    for (size_t i = 0; i < std::size(metrics); ++i) {
        // 列起点按栏宽和间距递增。
        const float x = origin.x + pad + static_cast<float>(i) * (metric_w + metric_gap);
        // 绘制 9.5px 弱化标签。
        AddText(draw_list, ImVec2(x, metric_top), dim, metrics[i].label, 9.5f);
        // 在标签下 15 基准像素绘制 12.5px 数值。
        AddText(draw_list, ImVec2(x, metric_top + 15.0f * s), text2, metrics[i].value, 12.5f);
        // 仅热量和缓冲能量绘制底部细轨道。
        if (metrics[i].show_track) {
            // 轨道位于指标顶部下 34 基准像素。
            const float track_y = metric_top + 34.0f * s;
            // 绘制 2 基准像素高的空轨道。
            draw_list->AddRectFilled(ImVec2(x, track_y), ImVec2(x + metric_w, track_y + 2.0f * s),
                                     // 轨道宽度与当前栏宽一致。
                                     slot, 1.0f * s);
            // 有正比例时才绘制填充。
            if (metrics[i].ratio > 0.0f) {
                // 按比例绘制半透明白色填充。
                draw_list->AddRectFilled(ImVec2(x, track_y),
                                         // 填充高度与轨道一致。
                                         ImVec2(x + metric_w * metrics[i].ratio, track_y + 2.0f * s),
                                         WithAlpha(0xFFFFFFFFu, 130), 1.0f * s);  // 填充使用低透明度白色，避免压过指标文本。
            }
        }
    }

    // 底部第一行：42mm 装配权限（自瞄 / 小陀螺状态已由顶部胶囊常驻显示，这里不再重复）
    const float line1_y = origin.y + 136.0f * s;
    // 未收到模块状态时，42mm 权限显示“未知”。
    const char *perm_text = "42mm 未知";
    // 模块状态存在时才能判断装配权限。
    if (state.robot_module_status.has_value()) {
        // modular_42mm==1 表示已获得，否则显示未获得。
        perm_text = state.robot_module_status->modular_42mm() == 1 ? "42mm 已获得" : "42mm 未获得";
    }
    // 权限信息右对齐到卡片底部第一行。
    AddTextRightAligned(draw_list, right, line1_y, dim, perm_text, 9.5f);

    // 底部第二行：设备连接状态（有离线项时标红）
    const float line2_y = origin.y + 150.0f * s;
    // 由设备汇总函数写入是否存在异常。
    bool has_offline = false;
    // 获取未知、全部在线或异常模块列表。
    const std::string offline = CollectOfflineModules(state, has_offline);
    // 添加“设备: ”前缀，并按可用宽度裁短长中文。
    const std::string device_line = "设备: " + FitLine(offline, inner_w - 40.0f * s, 9.5f);
    // 有异常时使用阵营红并降低透明度，否则使用弱化色。
    AddText(draw_list, ImVec2(origin.x + pad, line2_y),
            // 根据异常标志在红色与三级文字色之间选择。
            has_offline ? WithAlpha(ui::kTeamRed, 220) : dim, device_line.c_str(), 9.5f);

    // 结束本车卡窗口。
    ImGui::End();
}
