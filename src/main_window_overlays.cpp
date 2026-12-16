// main_window_overlays.cpp：盲操覆盖层与图传断流遮罩。
//
// 线程模型：两个入口都只在主线程构建 ImGui 界面时调用。
// 关键不变量：覆盖层只负责显示，不修改比赛状态、不接管键鼠控制；
//             所有 PushStyleVar/PushStyleColor/PushFont 都必须在返回前成对恢复。

// 本文件对应的内部声明。
#include "main_window_internal.hpp"

// ImGui 基础接口：窗口、文字、绘制列表与样式。
#include "imgui.h"
// ImGui 内部接口：GetScale 等缩放辅助。
#include "imgui_internal.h"

// State 完整定义、主窗口公共声明与视频 UV 工具。
#include "main_window.hpp"
// 盲操开关、比赛模式与控制看门狗状态。
#include "keyboard_mouse_state_manager.hpp"
// F3 协议调试页可见性：盲操层需要给它让位。
#include "panel/protocol_panel.hpp"
// 视频 180° 翻转的 UV 实现。
#include "ui/video_uv.hpp"

namespace RoboGo::app::detail {

/**
 * @brief 盲操覆盖层：官方界面被飞镖致盲/遮挡时，用最小 HUD 保留图传与自身关键数据。
 * @param state 全局比赛状态。
 * @param video_texture_ref UDP 视频纹理句柄。
 * @param video_ready 当前视频是否可显示。
 * @param video_inverted 是否按 180° 翻转。
 * @note F5 切换；只影响呈现，不改变控制链路。正常 HUD 仍在其下方继续更新。
 * @note 关键点：绝不能带 ImGuiWindowFlags_NoBringToFrontOnFocus —— ImGui 会把这类窗口
 *       push_front 到窗口列表最底层（imgui.cpp AddWindow），实测导致登录页/ HUD 压在覆盖层之上。
 *       覆盖层必须作为普通窗口最后创建，才能盖住先画的所有面板；F3 协议页则通过
 *       IsProtocolPanelVisible() 让位，保证调试页仍能看到。
 */
void ShowBlindOverlay(const State &state, const ImTextureRef video_texture_ref,
                      // 参数续行：图传就绪与翻转标记。
                      const bool video_ready, const bool video_inverted) {
    // F5 未开启盲操时不创建窗口，也不产生任何绘制开销。
    if (!is_blind_mode()) return;
    // F3 优先：调试页打开时暂时收起覆盖层，避免遮挡协议数据。
    if (RoboGo::panel::IsProtocolPanelVisible()) return;
    // 主视口提供覆盖层的屏幕坐标和完整尺寸。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    // UI 缩放系数：把设计稿中的像素偏移换算到当前 DPI。
    const float scale = ImGui::GetScale();
    // 覆盖层左上角，取主视口原点（多显示器时不一定是 (0,0)）。
    const ImVec2 origin = viewport->Pos;
    // 覆盖层右下角 = 原点 + 视口尺寸。
    const ImVec2 far(origin.x + viewport->Size.x, origin.y + viewport->Size.y);
    // 下一帧窗口位置和尺寸始终覆盖整个主视口，不允许用户移动或调整。
    ImGui::SetNextWindowPos(origin, ImGuiCond_Always);
    // 忽略覆盖层窗口尺寸，铺满主视口。
    ImGui::SetNextWindowSize(viewport->Size, ImGuiCond_Always);
    // 无装饰、不可移动、不保存布局、出现时不抢焦点、不参与导航；
    // 注意刻意不包含 NoBringToFrontOnFocus，原因见函数注释。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                                   // 窗口标志续行：不移动、不保存设置。
                                   ImGuiWindowFlags_NoMove |
                                   // 窗口标志续行：不保存设置。
                                   ImGuiWindowFlags_NoSavedSettings |
                                   // 窗口标志续行：出现时不聚焦。
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   // 窗口标志续行：禁用导航。
                                   ImGuiWindowFlags_NoNav;
    // 窗口内容区不留内边距，使视频和压暗条能精确铺满。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    // 去掉窗口边框。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // 不透明深色底：视频未就绪时也能彻底遮住下层 UI；视频就绪时再整屏贴图。
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.031f, 0.039f, 0.055f, 1.0f));
    // Begin 返回 false 时窗口被折叠/裁剪，但本函数仍必须调用 End 和 Pop*。
    if (ImGui::Begin("##blind_mode_overlay", nullptr, flags)) {
        // 窗口绘制列表：用于直接画整屏图像、矩形和后续文字。
        ImDrawList *draw = ImGui::GetWindowDrawList();
        // 视频可显示且纹理句柄有效时，绘制全屏背景图。
        if (video_ready && video_texture_ref.GetTexID() != ImTextureID_Invalid) {
            // 默认 UV 覆盖整张纹理。
            ImVec2 uv0(0.0f, 0.0f);
            // 纹理 UV 右下角默认 (1,1)。
            ImVec2 uv1(1.0f, 1.0f);
            // 图传方向修正交给 UV，不改动像素缓冲。
            RoboGo::ui::FlipUv180(video_inverted, uv0, uv1);
            // 把纹理拉伸到整个视口；背景层会覆盖下方正常 HUD。
            draw->AddImage(video_texture_ref, origin, far, uv0, uv1);
        // 视频不可用时用深色底遮盖旧界面。
        } else {
            // 无视频时铺一层近乎黑色的深色底，彻底遮住旧界面。
            draw->AddRectFilled(origin, far, IM_COL32(8, 10, 14, 255));
        }
        // 顶部压暗条：高度 118 设计像素，alpha 150，保证阶段/HP 文字在任意画面上可读。
        draw->AddRectFilled(origin, ImVec2(far.x, origin.y + 118.0f * scale),
                            // 参数续行：遮罩颜色。
                            IM_COL32(0, 0, 0, 150));
        // 底部压暗条：高度 54 设计像素，用于操作提示。
        draw->AddRectFilled(ImVec2(origin.x, far.y - 54.0f * scale), far,
                            // 参数续行：遮罩颜色。
                            IM_COL32(0, 0, 0, 150));

        // 取当前基础字号，下面按 1.9/1.55/1.2 倍设置各级文字。
        const float base_size = ImGui::GetStyle().FontSizeBase;
        // 第一行从左边距 28、顶部 18 开始。
        ImGui::SetCursorPos(ImVec2(28.0f * scale, 18.0f * scale));
        // 阶段与倒计时使用最大字号。
        ImGui::PushFont(nullptr, base_size * 1.9f);
        // 收到 GameStatus 时显示协议中的阶段码和剩余秒数。
        if (state.game_status.has_value()) {
            // 显示阶段码与剩余倒计时。
            ImGui::Text("阶段 %u    剩余 %u s", state.game_status->current_stage(),
                        // 参数续行：阶段倒计时秒数。
                        state.game_status->stage_countdown_sec());
        // 未收到 GameStatus：显示等待文案。
        } else {
            // 尚未收到比赛状态时显示等待文案。
            ImGui::Text("等待比赛数据");
        }
        // 恢复上一级字号。
        ImGui::PopFont();

        // 第二行位于顶部 76，显示本车实时数据。
        ImGui::SetCursorPos(ImVec2(28.0f * scale, 76.0f * scale));
        // 只有收到 RobotDynamicStatus 才能读取 HP/弹量/热量。
        if (state.robot_dynamic_status.has_value()) {
            // 引用 protobuf 状态，减少重复解引用。
            const auto &dynamic = *state.robot_dynamic_status;
            // 数据行字号略小于阶段行。
            ImGui::PushFont(nullptr, base_size * 1.55f);
            // 热量按浮点原值显示到整数，HP 与弹量为无符号整数。
            ImGui::Text("HP %u    弹量 %u    热量 %.0f", dynamic.current_health(),
                        // 参数续行：剩余弹药与当前热量。
                        dynamic.remaining_ammo(), dynamic.current_heat());
            // 恢复字号。
            ImGui::PopFont();
        // 未收到动态状态：显示弱化占位文本。
        } else {
            // 实时数据未到达时使用弱化文字，不显示伪造的 0。
            ImGui::TextDisabled("本机实时数据未到达");
        }

        // 控制链路看门狗超时说明按键已被释放，需要在盲操界面明确告警。
        if (is_control_watchdog_expired()) {
            // 第三行放在顶部 122，位于数据行下方。
            ImGui::SetCursorPos(ImVec2(28.0f * scale, 122.0f * scale));
            // 告警字号小于数据行。
            ImGui::PushFont(nullptr, base_size * 1.2f);
            // 浅红色文字提示控制链路异常。
            ImGui::TextColored(ImVec4(1.0f, 0.42f, 0.42f, 1.0f),
                               // 参数续行：控制链路异常提示文本。
                               "控制链路异常：已释放按键，等待恢复");
            // 恢复字号。
            ImGui::PopFont();
        }

        // 底部提示行：y 距视口底部 40 设计像素。
        ImGui::SetCursorPos(ImVec2(28.0f * scale, far.y - 40.0f * scale));
        // 弱化文字列出退出键和当前图传状态。
        ImGui::TextDisabled("F5 退出盲操    F3 协议页    图传%s",
                            // 参数续行：图传状态文本。
                            video_ready ? "正常" : "异常/等待中");
    }
    // 结束窗口；Begin 与 End 必须成对，即使 Begin 返回 false。
    ImGui::End();
    // 恢复窗口背景色。
    ImGui::PopStyleColor();
    // 一次恢复前面压入的 WindowPadding 和 WindowBorderSize 两个样式变量。
    ImGui::PopStyleVar(2);
}

/**
 * @brief 图传断流遮罩：比赛模式下画面超过阈值未更新时，在屏幕中部给出明确提示。
 * @param video_ready 当前视频是否在超时阈值内刷新。
 * @param texture_valid 是否已有有效纹理。
 * @note 底图仍保留最后一帧（由调用方绘制），遮罩只负责说明“这是冻结画面”；
 *       从未收到过帧时提示“等待视频流”。不接管输入，不影响 F3/F5/F12。
 */
void ShowVideoHealthMask(const bool video_ready, const bool texture_valid) {
    // 非比赛模式不提示；视频正常时也不创建遮罩。
    if (!is_in_game_mode() || video_ready) return;
    // 主视口用于计算居中位置。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    // DPI 缩放系数。
    const float scale = ImGui::GetScale();
    // 无装饰、不可移动/保存布局、不接收输入、不参与导航、出现时不抢焦点。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   // 窗口标志续行：不保存设置、无输入。
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                                   // 窗口标志续行：无导航、出现时不聚焦。
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
    // 提示框设计尺寸 460×58，按 DPI 缩放。
    const float width = 460.0f * scale;
    // 参数续行：覆盖层高度。
    const float height = 58.0f * scale;
    // 水平居中，垂直位于视口 42% 处，避免挡住底部本车状态。
    ImGui::SetNextWindowPos(ImVec2((viewport->Size.x - width) * 0.5f,
                                   // 参数续行：覆盖层位置与条件。
                                   viewport->Size.y * 0.42f), ImGuiCond_Always);
    // 固定提示框尺寸。
    ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);
    // 去除内边距，后面使用绝对坐标自绘背景。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    // 去除窗口边框，边框由绘制列表画出。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // Begin/End 仍需成对；NoInputs 保证遮罩不会抢走游戏操作。
    if (ImGui::Begin("##video_health_mask", nullptr, flags)) {
        // 窗口绘制列表。
        ImDrawList *draw = ImGui::GetWindowDrawList();
        // 窗口实际左上角，作为自绘矩形起点。
        const ImVec2 pos = ImGui::GetWindowPos();
        // 右下角 = 起点 + 提示框尺寸。
        const ImVec2 far(pos.x + width, pos.y + height);
        // 暗红半透明背景，圆角 8 设计像素。
        draw->AddRectFilled(pos, far, IM_COL32(24, 12, 12, 225), 8.0f * scale);
        // 红色细边框，线宽 1.5 设计像素。
        draw->AddRect(pos, far, IM_COL32(235, 80, 80, 230), 8.0f * scale, 1.5f);
        // 第一行文字从顶部 8 设计像素开始。
        ImGui::SetCursorPos(ImVec2(0, 8.0f * scale));
        // 标题字号为基础字号的 1.15 倍。
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f);
        // 有过纹理但超时：明确说明是冻帧；从未就绪：提示等待视频流。
        const char *line1 = texture_valid ? "图传中断：画面为最后一帧" : "图传未就绪：等待视频流";
        // 测量第一行宽度以水平居中。
        const float text_width = ImGui::CalcTextSize(line1).x;
        // 设置居中的光标 X；Y 保持前面设置的值。
        ImGui::SetCursorPosX((width - text_width) * 0.5f);
        // 浅红色标题，使用 "%s" 避免文案中的 % 被当作格式符。
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.55f, 1.0f), "%s", line1);
        // 恢复字号。
        ImGui::PopFont();
        // 第二行从头开始布局，再单独计算居中 X。
        ImGui::SetCursorPosX(0);
        // 补充说明数据与控制不受影响。
        const char *line2 = "数据与操作不受影响；恢复后自动切回实时画面";
        // 测量第二行宽度。
        const float line2_width = ImGui::CalcTextSize(line2).x;
        // 第二行水平居中。
        ImGui::SetCursorPosX((width - line2_width) * 0.5f);
        // 弱化颜色显示说明文字。
        ImGui::TextDisabled("%s", line2);
    }
    // 结束窗口。
    ImGui::End();
    // 恢复 WindowPadding 与 WindowBorderSize 两个样式变量。
    ImGui::PopStyleVar(2);
}

}  // namespace RoboGo::app::detail
