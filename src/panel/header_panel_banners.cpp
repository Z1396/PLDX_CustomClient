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
    switch (penalty_type) {
        case 1: return "黄牌";
        case 2: return "双方黄牌";
        case 3: return "红牌";
        case 4: return "超功率";
        case 5: return "超热量";
        case 6: return "超射速";
        default: return nullptr;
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
    if (!state.penalty_info.has_value()) {
        return;
    }
    const uint32_t penalty_type = state.penalty_info->penalty_type();
    const uint32_t effect_sec = state.penalty_info->penalty_effect_sec();
    if (effect_sec == 0) {
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - state.penalty_received_time);
    const long long remain_sec = static_cast<long long>(effect_sec) - static_cast<long long>(elapsed.count());
    if (remain_sec <= 0) {
        return;
    }

    const char *penalty_name = GetPenaltyTypeName(penalty_type);
    const bool is_known = penalty_name != nullptr;
    ImU32 background_color;
    ImU32 text_color;
    if (penalty_type == 3) {
        background_color = IM_COL32(200, 30, 30, 235);
        text_color = IM_COL32(255, 255, 255, 255);
    } else if (penalty_type == 1 || penalty_type == 2) {
        background_color = IM_COL32(235, 190, 40, 235);
        text_color = IM_COL32(30, 30, 30, 255);
    } else {
        background_color = IM_COL32(230, 120, 30, 235);
        text_color = IM_COL32(255, 255, 255, 255);
    }

    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;
    const float max_banner_width = 420.0f * ImGui::GetScale();
    const float banner_width = viewport_size.x * 0.28f < max_banner_width
                                       ? viewport_size.x * 0.28f
                                       : max_banner_width;
    const float banner_height = 34.0f * ImGui::GetScale();
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - banner_width) * 0.5f,
                                   viewport_size.y * 0.15f + 6.0f * ImGui::GetScale()),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(banner_width, banner_height), ImGuiCond_Always);
    if (!ImGui::Begin("PenaltyBannerWindow", nullptr, window_flags)) {
        ImGui::End();
        return;
    }

    const ImVec2 window_pos = ImGui::GetWindowPos();
    const ImVec2 window_size = ImGui::GetWindowSize();
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    const ImVec2 window_max(window_pos.x + window_size.x, window_pos.y + window_size.y);
    const float rounding = 8.0f * ImGui::GetScale();
    draw_list->AddRectFilled(window_pos, window_max, background_color, rounding);
    draw_list->AddRect(window_pos, window_max, IM_COL32(255, 255, 255, 90), rounding, 1.0f);

    const char *text_begin, *text_end;
    if (is_known) {
        ImFormatStringToTempBuffer(&text_begin, &text_end, "%s   剩余 %lld 秒", penalty_name, remain_sec);
    } else {
        ImFormatStringToTempBuffer(&text_begin, &text_end, "未知判罚(%u)   剩余 %lld 秒",
                                   penalty_type, remain_sec);
    }
    RoboGo::ui::AddTextCentered(draw_list, text_begin, text_end, window_pos.x, window_pos.y,
                                window_max.x, window_max.y, text_color);
    ImGui::End();
}

/**
 * @brief 绘制顶部事件提示层——把最近的重要 Event 以短暂浮层的形式堆叠显示。
 * @note 思路：倒序遍历 event_toasts，跳过超过 6 秒的旧项；3.5 秒后按剩余时间线性淡出；最多显示 6 条，按 level 取背景色并把 alpha 同时应用到背景与文字。
 *        窗口高度按可见条数预分配，但内层仍按实际 slot 绘制，避免过期项留下空洞。
 */
void ShowEventToasts(const State &state) {
    if (state.event_toasts.empty()) {
        return;
    }
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove
                                          | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;
    const float toast_height = 26.0f * ImGui::GetScale();
    const float toast_gap = 4.0f * ImGui::GetScale();
    const float max_toast_width = viewport_size.x * 0.32f;
    const float area_top = viewport_size.y * 0.15f + 46.0f * ImGui::GetScale();
    const int max_visible = 6;
    const int visible_count = static_cast<int>(state.event_toasts.size()) > max_visible
                                      ? max_visible
                                      : static_cast<int>(state.event_toasts.size());
    const float area_height = static_cast<float>(visible_count) * (toast_height + toast_gap);
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - max_toast_width) * 0.5f, area_top), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(max_toast_width, area_height), ImGuiCond_Always);
    if (!ImGui::Begin("EventToastWindow", nullptr, window_flags)) {
        ImGui::End();
        return;
    }
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    const ImVec2 window_pos = ImGui::GetWindowPos();
    const auto now = std::chrono::steady_clock::now();
    const float rounding = 6.0f * ImGui::GetScale();

    ImGui::PushFont(ImGui::GetFont(), 15);
    int slot = 0;
    for (auto it = state.event_toasts.rbegin(); it != state.event_toasts.rend() && slot < max_visible; ++it) {
        const long long age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->time).count();
        if (age_ms > 6000) {
            continue;
        }
        float alpha = 1.0f;
        if (age_ms > 3500) {
            alpha = 1.0f - static_cast<float>(age_ms - 3500) / 2500.0f;
            if (alpha < 0.0f) {
                alpha = 0.0f;
            }
        }
        const ImVec2 text_size = ImGui::CalcTextSize(it->text.c_str());
        const float padding = 10.0f * ImGui::GetScale();
        const float box_width = text_size.x + padding * 2 < max_toast_width
                                        ? text_size.x + padding * 2
                                        : max_toast_width;
        const float box_left = window_pos.x + (max_toast_width - box_width) * 0.5f;
        const float box_top = window_pos.y + static_cast<float>(slot) * (toast_height + toast_gap);
        ImU32 background_color = IM_COL32(30, 30, 30, 200);
        ImU32 text_color = IM_COL32(255, 255, 255, 255);
        if (it->level == 1) {
            background_color = IM_COL32(200, 110, 20, 215);
        } else if (it->level >= 2) {
            background_color = IM_COL32(190, 40, 40, 225);
        }
        const ImU32 faded_alpha = (static_cast<ImU32>(255.0f * alpha) & 0xFFu) << 24;
        background_color = (background_color & 0x00FFFFFFu) | faded_alpha;
        text_color = (text_color & 0x00FFFFFFu) | faded_alpha;
        draw_list->AddRectFilled(ImVec2(box_left, box_top),
                                 ImVec2(box_left + box_width, box_top + toast_height),
                                 background_color, rounding);
        draw_list->AddText(ImVec2(box_left + padding, box_top + (toast_height - text_size.y) / 2),
                           text_color, it->text.c_str());
        ++slot;
    }
    ImGui::PopFont();
    ImGui::End();
}

/**
 * @brief 控制链路告警条：比赛模式下 300ms 没有成功上报键鼠控制时显示红色横幅。
 * @note 位置放在状态胶囊下方（约 96px），不与判罚横幅（15% 高度）和事件浮层（15%+46px）抢位置。
 *       只读看门狗标志，不接管输入；恢复成功后由上报线程清除标志，本横幅下一帧自动消失。
 */
void ShowControlHealthBanner() {
    if (!is_in_game_mode() || !is_control_watchdog_expired()) {
        return;
    }
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                          | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove
                                          | ImGuiWindowFlags_NoBackground
                                          | ImGuiWindowFlags_NoSavedSettings;
    const ImVec2 viewport_size = ImGui::GetMainViewport()->Size;
    const float scale = ImGui::GetScale();
    const float max_banner_width = 560.0f * scale;
    const float banner_width = viewport_size.x * 0.38f < max_banner_width
                                       ? viewport_size.x * 0.38f
                                       : max_banner_width;
    const float banner_height = 32.0f * scale;
    ImGui::SetNextWindowPos(ImVec2((viewport_size.x - banner_width) * 0.5f, 96.0f * scale),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(banner_width, banner_height), ImGuiCond_Always);
    if (!ImGui::Begin("ControlHealthBannerWindow", nullptr, window_flags)) {
        ImGui::End();
        return;
    }

    const ImVec2 window_pos = ImGui::GetWindowPos();
    const ImVec2 window_size = ImGui::GetWindowSize();
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    const ImVec2 window_max(window_pos.x + window_size.x, window_pos.y + window_size.y);
    const float rounding = 8.0f * scale;
    draw_list->AddRectFilled(window_pos, window_max, IM_COL32(190, 35, 35, 235), rounding);
    draw_list->AddRect(window_pos, window_max, IM_COL32(255, 255, 255, 110), rounding, 1.0f);
    const char *text = "控制链路异常：300 ms 内无成功上报，按键已释放";
    RoboGo::ui::AddTextCentered(draw_list, text, text + std::strlen(text), window_pos.x,
                                window_pos.y, window_max.x, window_max.y,
                                IM_COL32(255, 255, 255, 255));
    ImGui::End();
}
