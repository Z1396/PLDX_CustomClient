// header_panel_banners.cpp：判罚横幅、事件浮层与控制链路告警条。

#include <pch.hpp>

#include "imgui.h"
#include "imgui_internal.h"
#include <messages.pb.h>

#include "panel/header_panel.hpp"

#include <cstring>

#include "keyboard_mouse_state_manager.hpp"
#include "ui/format_utils.hpp"

namespace {

/**
 * @brief 把判罚类型码翻译成中文（2027 协议 2.2.15 PenaltyInfo.penalty_type）。
 * @note 思路：1~6 为已知类型，其余返回 nullptr 让调用方拼「未知判罚(N)」，不在这里吞掉新类型，便于赛场发现协议扩展。
 * @return 静态字符串或 nullptr。
 */
const char *GetPenaltyTypeName(uint32_t penalty_type) {
    switch (penalty_type) {  // 按协议中的判罚类型码分支；返回值仅用于展示，不改变比赛状态。
        case 1: return "黄牌";  // 类型 1：黄牌。
        case 2: return "双方黄牌";  // 类型 2：双方黄牌。
        case 3: return "红牌";  // 类型 3：红牌。
        case 4: return "超功率";  // 类型 4：超功率。
        case 5: return "超热量";  // 类型 5：超热量。
        case 6: return "超射速";  // 类型 6：超射速。
        default: return nullptr;  // 未知类型返回空指针，由调用方保留原始数字。
    }
}

}  // namespace

/**
 * @brief 绘制判罚横幅——顶部居中的一条无交互提示，显示判罚类型与本地倒计时。
 * @note 思路：剩余秒数 = effect_sec - (now - penalty_received_time)，用 steady_clock 计算，不依赖服务器持续推送；<=0 或
 *        effect_sec==0 时直接不画。类型 3(红牌) 用红底白字，1/2(黄牌) 用黄底黑字，其余橙底白字。文案由 ImFormatStringToTempBuffer 生成，
 *        避免每帧分配 std::string。
 */
void ShowPenaltyBanner(const State &state) {
    if (!state.penalty_info.has_value()) {  // 尚未收到 PenaltyInfo：没有可展示的判罚。
        return;  // 提前返回，不创建窗口，也不读取空 optional。
    }
    const uint32_t penalty_type = state.penalty_info->penalty_type();  // 读取判罚类型码，用于名称和配色。
    const uint32_t effect_sec = state.penalty_info->penalty_effect_sec();  // 读取协议给出的判罚生效总秒数。
    if (effect_sec == 0) {  // effect_sec==0 表示无需显示倒计时或已无生效时长。
        return;  // 直接返回，避免绘制 0 秒横幅。
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(  // 用单调时钟计算从收到该判罚至今的整秒数。
            std::chrono::steady_clock::now() - state.penalty_received_time);  // penalty_received_time 由消息处理层记录，不受系统时间调整影响。
    const long long remain_sec = static_cast<long long>(effect_sec) - static_cast<long long>(elapsed.count());  // 剩余秒数 = 生效总时长 - 已 elapsed 整秒；先转有符号类型避免负数被无符号回绕。
    if (remain_sec <= 0) {  // 剩余时间耗尽或计时异常为负时不再显示。
        return;  // 提前结束，不创建过期横幅。
    }

    const char *penalty_name = GetPenaltyTypeName(penalty_type);  // 查询已知判罚名称；未知类型得到 nullptr。
    const bool is_known = penalty_name != nullptr;  // 单独记录是否已知，供后续选择两种格式化文案。
    ImU32 background_color;  // 背景色先声明，由判罚类型分支赋值。
    ImU32 text_color;  // 文字色与背景色配套，保证对比度。
    if (penalty_type == 3) {  // 红牌使用红底白字，是最高优先级的严重判罚配色。
        background_color = IM_COL32(200, 30, 30, 235);  // 红牌背景：高不透明红色。
        text_color = IM_COL32(255, 255, 255, 255);  // 红牌文字：不透明白色。
    } else if (penalty_type == 1 || penalty_type == 2) {  // 黄牌与双方黄牌使用黄底深色文字。
        background_color = IM_COL32(235, 190, 40, 235);  // 黄牌背景：高不透明黄色。
        text_color = IM_COL32(30, 30, 30, 255);  // 黄牌文字：近黑色，提高黄底上的可读性。
    } else {  // 超功率、超热量、超射速及未知类型统一使用橙色警示。
        background_color = IM_COL32(230, 120, 30, 235);  // 其他判罚背景：高不透明橙色。
        text_color = IM_COL32(255, 255, 255, 255);  // 其他判罚文字：不透明白色。
    }

    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration  // 禁止导航、装饰、输入、移动、背景和窗口布局保存。
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove  // 无 Inputs 使横幅只显示、不拦截鼠标键盘。
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;  // 所有窗口标志组合为一个位掩码。
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;  // 主视口尺寸用于居中并限制横幅宽度。
    const float max_banner_width = 420.0f * ImGui::GetScale();  // 横幅最大宽度 420px，随 DPI 缩放。
    const float banner_width = viewport_size.x * 0.28f < max_banner_width  // 期望宽度为视口的 28%。
                                       ? viewport_size.x * 0.28f  // 视口较窄时采用 28% 宽度。
                                       : max_banner_width;  // 宽屏时不超过 420px，避免横幅过长。
    const float banner_height = 34.0f * ImGui::GetScale();  // 横幅固定高度 34px。
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - banner_width) * 0.5f,  // 水平居中；纵向位于视口高度 15% 再向下 6px。
                                   viewport_size.y * 0.15f + 6.0f * ImGui::GetScale()),  // 额外 6px 也乘 DPI，保证高分屏间距一致。
                            ImGuiCond_Always);  // 每帧强制更新位置，适应窗口和视口尺寸变化。
    ImGui::SetNextWindowSize(ImVec2(banner_width, banner_height), ImGuiCond_Always);  // 每帧强制设置横幅尺寸。
    if (!ImGui::Begin("PenaltyBannerWindow", nullptr, window_flags)) {  // Begin 失败时不继续使用窗口绘制资源。
        ImGui::End();  // 即使 Begin 返回 false 也必须调用 End 配对。
        return;  // 提前结束本帧判罚横幅。
    }

    const ImVec2 window_pos = ImGui::GetWindowPos();  // 取实际窗口左上角，避免依赖 SetNextWindowPos 后的内部状态。
    const ImVec2 window_size = ImGui::GetWindowSize();  // 取实际窗口尺寸，用于计算右下角和文字居中区域。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();  // 获取本窗口的立即模式绘制列表。
    const ImVec2 window_max(window_pos.x + window_size.x, window_pos.y + window_size.y);  // 左上角加尺寸得到右下角。
    const float rounding = 8.0f * ImGui::GetScale();  // 圆角 8px，随 UI 缩放。
    draw_list->AddRectFilled(window_pos, window_max, background_color, rounding);  // 用判罚类型对应背景色填充整个矩形。
    draw_list->AddRect(window_pos, window_max, IM_COL32(255, 255, 255, 90), rounding, 1.0f);  // 叠加低透明白色描边，边缘在复杂背景上更清楚。

    const char *text_begin, *text_end;  // ImGui 临时文本缓冲区的首尾指针，由格式化函数写入。
    if (is_known) {  // 已知类型使用中文名称。
        ImFormatStringToTempBuffer(&text_begin, &text_end, "%s   剩余 %lld 秒", penalty_name, remain_sec);  // 格式化「判罚名 + 剩余秒数」，临时缓冲区避免每帧构造 std::string。
    } else {  // 未知类型保留原始数字，便于发现新协议类型。
        ImFormatStringToTempBuffer(&text_begin, &text_end, "未知判罚(%u)   剩余 %lld 秒",  // 格式化「未知判罚(N) + 剩余秒数」。
                                   penalty_type, remain_sec);  // 两个可变参数依次为判罚类型码和本地剩余秒数。
    }
    RoboGo::ui::AddTextCentered(draw_list, text_begin, text_end, window_pos.x, window_pos.y,  // 在整个窗口矩形内水平、垂直居中绘制文本。
                                window_max.x, window_max.y, text_color);  // 使用首尾指针版本，避免再次复制或计算字符串长度。
    ImGui::End();  // 结束判罚窗口，与 Begin 配对。
}

/**
 * @brief 绘制顶部事件提示层——把最近的重要 Event 以短暂浮层的形式堆叠显示。
 * @note 思路：倒序遍历 event_toasts，跳过超过 6 秒的旧项；3.5 秒后按剩余时间线性淡出；最多显示 6 条，按 level 取背景色并把 alpha 同时应用到背景与文字。
 *        窗口高度按可见条数预分配，但内层仍按实际 slot 绘制，避免过期项留下空洞。
 */
void ShowEventToasts(const State &state) {
    if (state.event_toasts.empty()) {  // 没有任何事件 toast 时不绘制浮层。
        return;  // 提前返回，避免创建空窗口。
    }
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration  // 与判罚层相同：无导航、装饰、输入、移动、背景和 ini 保存。
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove  // NoInputs 保证提示层不阻挡比赛操作。
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;  // 无窗口背景且不保存窗口设置，提示层只保留自绘 toast。
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;  // 主视口用于计算提示层宽度和纵向位置。
    const float toast_height = 26.0f * ImGui::GetScale();  // 每条 toast 高 26px。
    const float toast_gap = 4.0f * ImGui::GetScale();  // 相邻 toast 间距 4px。
    const float max_toast_width = viewport_size.x * 0.32f;  // 提示区域最大宽度为主视口的 32%，不另设固定像素上限。
    const float area_top = viewport_size.y * 0.15f + 46.0f * ImGui::GetScale();  // 顶部位于视口 15% 处再向下 46px，排在判罚横幅下方。
    const int max_visible = 6;  // 最多同时显示 6 条，限制堆叠高度。
    const int visible_count = static_cast<int>(state.event_toasts.size()) > max_visible  // 事件数超过上限时取 6。
                                      ? max_visible  // 这是三元表达式的真值分支。
                                      : static_cast<int>(state.event_toasts.size());  // 事件数不足 6 时按实际数量预分配窗口高度。
    const float area_height = static_cast<float>(visible_count) * (toast_height + toast_gap);  // 区域高度按「条数×(行高+间距)」计算；最后一条后的间距也计入预留。
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - max_toast_width) * 0.5f, area_top), ImGuiCond_Always);  // 提示区域水平居中，顶部位置固定在判罚层之下。
    ImGui::SetNextWindowSize(ImVec2(max_toast_width, area_height), ImGuiCond_Always);  // 宽度取视口 32%，高度按候选条数预留。
    if (!ImGui::Begin("EventToastWindow", nullptr, window_flags)) {  // Begin 失败说明窗口被裁剪或无需绘制。
        ImGui::End();  // 失败路径同样调用 End，保持 ImGui 窗口栈平衡。
        return;  // 提前结束 toast 绘制。
    }
    ImDrawList *draw_list = ImGui::GetWindowDrawList();  // 获取窗口绘制列表，用于自绘每条背景和文字。
    const ImVec2 window_pos = ImGui::GetWindowPos();  // 取实际窗口位置作为各 toast 的排版基准。
    const auto now = std::chrono::steady_clock::now();  // 本帧只取一次当前时间，所有 toast 的年龄使用同一基准。
    const float rounding = 6.0f * ImGui::GetScale();  // toast 背景圆角 6px，随 DPI 缩放。

    ImGui::PushFont(ImGui::GetFont(), 15);  // 压入 15px 字体；第二个参数显式指定字号，绘制结束后必须 Pop。
    int slot = 0;  // slot 是实际可见且未过期的槽位，过期项不占位置。
    for (auto it = state.event_toasts.rbegin(); it != state.event_toasts.rend() && slot < max_visible; ++it) {  // 从最新事件向旧事件反向遍历，且最多绘制到第 6 个有效槽位。
        const long long age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->time).count();  // 计算该事件从产生到现在的毫秒数。
        if (age_ms > 6000) {  // 超过 6000ms 的事件不再显示。
            continue;  // 跳过过期事件；不增加 slot，后续有效项会上移补位。
        }
        float alpha = 1.0f;  // 3.5 秒前保持完全不透明。
        if (age_ms > 3500) {  // 3.5 秒后进入淡出阶段。
            alpha = 1.0f - static_cast<float>(age_ms - 3500) / 2500.0f;  // 在 3500~6000ms 的 2500ms 区间内，透明度从 1 线性降到 0。
            if (alpha < 0.0f) {  // 防御性把负透明度钳到 0；正常 >6000ms 已在上面跳过。
                alpha = 0.0f;  // 小于 0 时改为 0，避免非法 alpha。
            }
        }
        const ImVec2 text_size = ImGui::CalcTextSize(it->text.c_str());  // 测量事件文本尺寸，用于背景宽度和垂直居中。
        const float padding = 10.0f * ImGui::GetScale();  // 文本左右内边距各 10px，随 DPI 缩放。
        const float box_width = text_size.x + padding * 2 < max_toast_width  // 期望背景宽度为文字宽加两侧内边距。
                                        ? text_size.x + padding * 2  // 未超最大区域宽度时采用文本自适应宽度。
                                        : max_toast_width;  // 超出时限制为区域最大宽度（文本本身不裁剪，仍按原字符串绘制）。
        const float box_left = window_pos.x + (max_toast_width - box_width) * 0.5f;  // 自适应宽度的 toast 在提示区域内水平居中。
        const float box_top = window_pos.y + static_cast<float>(slot) * (toast_height + toast_gap);  // 按实际 slot 计算纵向位置，过期项不会留下空洞。
        ImU32 background_color = IM_COL32(30, 30, 30, 200);  // 默认普通事件：深灰背景、alpha 200。
        ImU32 text_color = IM_COL32(255, 255, 255, 255);  // 默认文字为不透明白色。
        if (it->level == 1) {  // level==1 视为警告级。
            background_color = IM_COL32(200, 110, 20, 215);  // 警告级使用橙色背景。
        } else if (it->level >= 2) {  // level>=2 视为严重级。
            background_color = IM_COL32(190, 40, 40, 225);  // 严重级使用红色背景。
        }
        const ImU32 faded_alpha = (static_cast<ImU32>(255.0f * alpha) & 0xFFu) << 24;  // 将 0~1 的淡出系数转成 8 位 alpha，并移到 IM_COL32 的高 8 位。
        background_color = (background_color & 0x00FFFFFFu) | faded_alpha;  // 清除原背景 alpha 位，仅替换为淡出后的 alpha，保留 RGB。
        text_color = (text_color & 0x00FFFFFFu) | faded_alpha;  // 文字也应用同一淡出 alpha，避免背景淡出后文字仍然刺眼。
        draw_list->AddRectFilled(ImVec2(box_left, box_top),  // 绘制该条 toast 的圆角背景。
                                 ImVec2(box_left + box_width, box_top + toast_height),  // 右边界为 box_left+box_width，下边界为 box_top+toast_height。
                                 background_color, rounding);  // 使用按级别选色并已淡出的背景。
        draw_list->AddText(ImVec2(box_left + padding, box_top + (toast_height - text_size.y) / 2),  // 文本从左侧 padding 起笔，纵向按文本实际高度居中。
                           text_color, it->text.c_str());  // 使用 ImDrawList::AddText 直接绘制原始事件字符串。
        ++slot;  // 本项已绘制，可见槽位加一。
    }
    ImGui::PopFont();  // 与循环前的 PushFont 配对，恢复上一字体状态。
    ImGui::End();  // 结束 toast 窗口。
}

/**
 * @brief 控制链路告警条：比赛模式下 300ms 没有成功上报键鼠控制时显示红色横幅。
 * @note 位置放在状态胶囊下方（约 96px），不与判罚横幅（15% 高度）和事件浮层（15%+46px）抢位置。
 *       只读看门狗标志，不接管输入；恢复成功后由上报线程清除标志，本横幅下一帧自动消失。
 */
void ShowControlHealthBanner() {
    if (!is_in_game_mode() || !is_control_watchdog_expired()) {  // 非比赛模式或看门狗未过期时无需显示链路告警。
        return;  // 任一条件满足即提前返回：不在比赛中，或最近上报仍健康。
    }
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration  // 控制告警同样禁止导航、装饰、输入、移动、背景和 ini 保存。
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove  // NoInputs 防止告警条影响游戏输入。
                                          | ImGuiWindowFlags_NoBackground  // NoBackground 允许自绘告警背景。
                                          | ImGuiWindowFlags_NoSavedSettings;  // 组合全部窗口标志。
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;  // 主视口尺寸用于计算宽度和水平居中。
    const float scale = ImGui::GetScale();  // 读取 DPI 缩放，后续尺寸均以其为系数。
    const float max_banner_width = 560.0f * scale;  // 告警条最大宽度 560px。
    const float banner_width = viewport_size.x * 0.38f < max_banner_width  // 期望宽度为主视口的 38%。
                                       ? viewport_size.x * 0.38f  // 窄视口采用 38% 宽度。
                                       : max_banner_width;  // 宽视口限制为 560px。
    const float banner_height = 32.0f * scale;  // 告警条高度 32px。
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - banner_width) * 0.5f, 96.0f * scale),  // 水平居中，纵向固定在 96*scale，即顶部状态胶囊下方。
                            ImGuiCond_Always);  // 每帧强制更新位置。
    ImGui::SetNextWindowSize(ImVec2(banner_width, banner_height), ImGuiCond_Always);  // 每帧强制更新尺寸。
    if (!ImGui::Begin("ControlHealthBannerWindow", nullptr, window_flags)) {  // Begin 失败时停止本帧绘制。
        ImGui::End();  // 失败路径仍配对调用 End。
        return;  // 提前结束控制健康横幅。
    }

    const ImVec2 window_pos = ImGui::GetWindowPos();  // 读取实际窗口左上角。
    const ImVec2 window_size = ImGui::GetWindowSize();  // 读取实际窗口宽高。
    ImDrawList *draw_list = ImGui::GetWindowDrawList();  // 获取窗口绘制列表。
    const ImVec2 window_max(window_pos.x + window_size.x, window_pos.y + window_size.y);  // 计算窗口右下角，作为矩形和文字居中边界。
    const float rounding = 8.0f * scale;  // 圆角 8px，随 DPI 缩放。
    draw_list->AddRectFilled(window_pos, window_max, IM_COL32(190, 35, 35, 235), rounding);  // 绘制红色不透明告警背景。
    draw_list->AddRect(window_pos, window_max, IM_COL32(255, 255, 255, 110), rounding, 1.0f);  // 叠加白色半透明描边。
    const char *text = "控制链路异常：300 ms 内无成功上报，按键已释放";  // 固定告警文案说明 300ms 无成功上报且按键已释放。
    RoboGo::ui::AddTextCentered(draw_list, text, text + std::strlen(text), window_pos.x,  // 以字符串首尾指针调用居中绘制；strlen 仅用于确定末尾，不修改文案。
                                window_pos.y, window_max.x, window_max.y,  // 在窗口矩形内居中，文字使用不透明白色。
                                IM_COL32(255, 255, 255, 255));  // 结束控制健康窗口，与 Begin 配对。
    ImGui::End();  // 结束控制健康窗口，与 Begin 配对。
}
