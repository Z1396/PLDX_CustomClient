// main_window_overlays.cpp：盲操覆盖层与图传断流遮罩。

#include "main_window_internal.hpp"

#include "imgui.h"
#include "imgui_internal.h"

#include "main_window.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "panel/protocol_panel.hpp"
#include "ui/video_uv.hpp"

namespace RoboGo::app::detail {

/**
 * @brief 盲操覆盖层：官方界面被飞镖致盲/遮挡时，用最小 HUD 保留图传与自身关键数据。
 * @note F5 切换；只影响呈现，不改变控制链路。正常 HUD 仍在其下方继续更新。
 * @note 关键点：绝不能带 ImGuiWindowFlags_NoBringToFrontOnFocus —— ImGui 会把这类窗口
 *       push_front 到窗口列表最底层（imgui.cpp AddWindow），实测导致登录页/ HUD 压在覆盖层之上。
 *       覆盖层必须作为普通窗口最后创建，才能盖住先画的所有面板；F3 协议页则通过
 *       IsProtocolPanelVisible() 让位，保证调试页仍能看到。
 */
void ShowBlindOverlay(const State &state, const ImTextureRef video_texture_ref,
                      const bool video_ready, const bool video_inverted) {
    if (!is_blind_mode()) return;
    // F3 优先：调试页打开时暂时收起覆盖层
    if (RoboGo::panel::IsProtocolPanelVisible()) return;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float scale = ImGui::GetScale();
    const ImVec2 origin = viewport->Pos;
    const ImVec2 far(origin.x + viewport->Size.x, origin.y + viewport->Size.y);
    ImGui::SetNextWindowPos(origin, ImGuiCond_Always);
    ImGui::SetNextWindowSize(viewport->Size, ImGuiCond_Always);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // 不透明深色底：视频未就绪时也能彻底遮住下层 UI；视频就绪时再整屏贴图。
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.031f, 0.039f, 0.055f, 1.0f));
    if (ImGui::Begin("##blind_mode_overlay", nullptr, flags)) {
        ImDrawList *draw = ImGui::GetWindowDrawList();
        if (video_ready && video_texture_ref.GetTexID() != ImTextureID_Invalid) {
            ImVec2 uv0(0.0f, 0.0f);
            ImVec2 uv1(1.0f, 1.0f);
            // 图传方向修正交给 UV
            RoboGo::ui::FlipUv180(video_inverted, uv0, uv1);
            draw->AddImage(video_texture_ref, origin, far, uv0, uv1);
        } else {
            draw->AddRectFilled(origin, far, IM_COL32(8, 10, 14, 255));
        }
        // 上下压暗条，保证文字在任意画面上可读。
        draw->AddRectFilled(origin, ImVec2(far.x, origin.y + 118.0f * scale),
                            IM_COL32(0, 0, 0, 150));
        draw->AddRectFilled(ImVec2(origin.x, far.y - 54.0f * scale), far,
                            IM_COL32(0, 0, 0, 150));

        const float base_size = ImGui::GetStyle().FontSizeBase;
        ImGui::SetCursorPos(ImVec2(28.0f * scale, 18.0f * scale));
        ImGui::PushFont(nullptr, base_size * 1.9f);
        if (state.game_status.has_value()) {
            ImGui::Text("阶段 %u    剩余 %u s", state.game_status->current_stage(),
                        state.game_status->stage_countdown_sec());
        } else {
            ImGui::Text("等待比赛数据");
        }
        ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(28.0f * scale, 76.0f * scale));
        if (state.robot_dynamic_status.has_value()) {
            const auto &dynamic = *state.robot_dynamic_status;
            ImGui::PushFont(nullptr, base_size * 1.55f);
            ImGui::Text("HP %u    弹量 %u    热量 %.0f", dynamic.current_health(),
                        dynamic.remaining_ammo(), dynamic.current_heat());
            ImGui::PopFont();
        } else {
            ImGui::TextDisabled("本机实时数据未到达");
        }

        if (is_control_watchdog_expired()) {
            ImGui::SetCursorPos(ImVec2(28.0f * scale, 122.0f * scale));
            ImGui::PushFont(nullptr, base_size * 1.2f);
            ImGui::TextColored(ImVec4(1.0f, 0.42f, 0.42f, 1.0f),
                               "控制链路异常：已释放按键，等待恢复");
            ImGui::PopFont();
        }

        ImGui::SetCursorPos(ImVec2(28.0f * scale, far.y - 40.0f * scale));
        ImGui::TextDisabled("F5 退出盲操    F3 协议页    图传%s",
                            video_ready ? "正常" : "异常/等待中");
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

/**
 * @brief 图传断流遮罩：比赛模式下画面超过阈值未更新时，在屏幕中部给出明确提示。
 * @note 底图仍保留最后一帧（由调用方绘制），遮罩只负责说明“这是冻结画面”；
 *       从未收到过帧时提示“等待视频流”。不接管输入，不影响 F3/F5/F12。
 */
void ShowVideoHealthMask(const bool video_ready, const bool texture_valid) {
    if (!is_in_game_mode() || video_ready) return;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float scale = ImGui::GetScale();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
    const float width = 460.0f * scale;
    const float height = 58.0f * scale;
    ImGui::SetNextWindowPos(ImVec2((viewport->Size.x - width) * 0.5f,
                                   viewport->Size.y * 0.42f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    if (ImGui::Begin("##video_health_mask", nullptr, flags)) {
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const ImVec2 pos = ImGui::GetWindowPos();
        const ImVec2 far(pos.x + width, pos.y + height);
        draw->AddRectFilled(pos, far, IM_COL32(24, 12, 12, 225), 8.0f * scale);
        draw->AddRect(pos, far, IM_COL32(235, 80, 80, 230), 8.0f * scale, 1.5f);
        ImGui::SetCursorPos(ImVec2(0, 8.0f * scale));
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f);
        const char *line1 = texture_valid ? "图传中断：画面为最后一帧" : "图传未就绪：等待视频流";
        const float text_width = ImGui::CalcTextSize(line1).x;
        ImGui::SetCursorPosX((width - text_width) * 0.5f);
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.55f, 1.0f), "%s", line1);
        ImGui::PopFont();
        ImGui::SetCursorPosX(0);
        const char *line2 = "数据与操作不受影响；恢复后自动切回实时画面";
        const float line2_width = ImGui::CalcTextSize(line2).x;
        ImGui::SetCursorPosX((width - line2_width) * 0.5f);
        ImGui::TextDisabled("%s", line2);
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

}  // namespace RoboGo::app::detail
