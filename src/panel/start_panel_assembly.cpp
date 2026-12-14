// start_panel_assembly.cpp：重装赛前装配面板与比赛中 F1 装配浮层。
//
// 从 start_panel.cpp 拆出：装配状态、难度选择、开始/确认/取消指令与浮层绘制。
#include "start_panel.hpp"
#include "start_panel_internal.hpp"

#include "imgui.h"
// ImGui::GetScale（DPI 缩放）
#include "imgui_internal.h"
#include "app/number_parser.hpp"
#include "io/command_actions.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

namespace RoboGo::panel::detail {

AssemblyPanelState &GetAssemblyPanelState() {
    static AssemblyPanelState assembly_panel_state;
    return assembly_panel_state;
}

/**
 * @brief 比赛中的重装装配浮层（F1 开关，纯键盘操作）。为什么做成键盘而非按钮：比赛模式下鼠标被捕获/隐藏，点按钮会顺带把云台带偏；而且装配要在 45 秒窗口内完成，弹窗+点击的路径太长。
 *        难度来源：默认沿用开局面板里已经填好的难度（避免"赛前填了 4、浮层却发 1"），数字键 1~4 可以随时改，改完会同步写回开局面板的输入串，两边始终一致。
 */
namespace {

// 装配浮层的展示参数（全部由 ShowAssemblyOverlay 从 State 里读出来）。
struct AssemblyView {
    // 0 未知 / 1 初始位 / 2 运动中 / 3 已到位
    uint32_t core_basic_state = 0;
    // 服务器给出的最高可选难度
    uint32_t max_difficulty = 0;
    // 四级装配期间才有意义
    uint32_t remain_seconds = 0;
    bool core_idle = false;
    bool core_ready = false;
    bool core_in_progress = false;
    bool difficulty_in_range = false;
    int selected_difficulty = 0;
};

// F1 开关浮层；展开时数字键 1~4 选难度（输入框里打字时不抢键）。
void HandleAssemblyHotkeys(const ImGuiIO &io, bool &overlay_open, int &selected_difficulty) {
    // 不吃长按重复
    if (ImGui::IsKeyPressed(ImGuiKey_F1, false) && !io.WantTextInput) {
        overlay_open = !overlay_open;
        // 首次打开时从开局面板带入难度
        if (overlay_open && selected_difficulty <= 0) {
            AssemblyPanelState &panel_state = GetAssemblyPanelState();
            selected_difficulty = std::clamp(
                    RoboGo::app::ParseInteger<int>(panel_state.difficulty_str).value_or(1), 1, 4);
        }
    }
    if (!overlay_open || io.WantTextInput) {
        return;
    }
    for (int digit = 1; digit <= 4; ++digit) {
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_1 + (digit - 1)), false)) {
            selected_difficulty = digit;
            AssemblyPanelState &panel_state = GetAssemblyPanelState();
            // 两边保持一致
            panel_state.difficulty_str = std::to_string(digit);
        }
    }
}

// Enter / Backspace：按 (operation, difficulty) 内容去重后下发。
//
// 为什么按「内容」去重而不是单纯看时间：装配指令不可撤销，绝不能被按键抖动/重复投递成两条；
// 但实测同一次 Enter 可能被投递两次（间隔 560ms），而「开始兑换」和随后的「确认装配」是两条
// 内容不同的合法指令，不能一起被时间窗挡掉。规则：同一条内容 1 秒内只发一次，内容一变立即放行。
void HandleAssemblyCommands(const AssemblyView &view) {
    static uint32_t last_sent_operation = 0xFFFFFFFFu;
    static uint32_t last_sent_difficulty = 0;
    static std::chrono::steady_clock::time_point last_assembly_send_time{};
    const auto now_send = std::chrono::steady_clock::now();

    const auto send_allowed = [now_send](uint32_t operation, uint32_t difficulty) {
        if (operation != last_sent_operation || difficulty != last_sent_difficulty) {
            // 内容不同：立即放行
            return true;
        }
        if (last_assembly_send_time.time_since_epoch().count() == 0) {
            // 从未发过
            return true;
        }
        return now_send - last_assembly_send_time >= std::chrono::seconds(1);
    };
    const auto mark_sent = [&](uint32_t operation, uint32_t difficulty) {
        last_sent_operation = operation;
        last_sent_difficulty = difficulty;
        last_assembly_send_time = now_send;
    };

    // Enter = 执行当前可做的操作。只设一个键：核心状态本身就把「能做什么」限定死了，
    // 操作手在紧张的窗口里只需要记一个键。
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::GetIO().WantTextInput) {
        const auto difficulty_value = static_cast<uint32_t>(view.selected_difficulty);
        if (view.core_idle && view.difficulty_in_range && send_allowed(0, difficulty_value)) {
            // operation 0 = 开始兑换
            RoboGo::io::CommandActions::Default().Assembly(difficulty_value, 0);
            mark_sent(0, difficulty_value);
        } else if (view.core_ready && view.difficulty_in_range && send_allowed(1, difficulty_value)) {
            // operation 1 = 确认装配
            RoboGo::io::CommandActions::Default().Assembly(difficulty_value, 1);
            mark_sent(1, difficulty_value);
        }
        // 其余情况不发送：界面上已有「当前不可操作」的提示。
    }

    // Backspace = 取消装配（流程进行中才有效，难度参数无意义填 0）。
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false) && !ImGui::GetIO().WantTextInput
        && view.core_in_progress && send_allowed(2, 0)) {
        RoboGo::io::CommandActions::Default().Assembly(0, 2);
        mark_sent(2, 0);
    }
}

// 浮层本体：状态行 + 难度选择 + 主操作提示。
void DrawAssemblyOverlay(const AssemblyView &view) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float scale = ImGui::GetScale();
    const float panel_width = 372.0f * scale;

    // 高度交给 ImGui 按内容算：原来写死 146，实测内容只有 100 出头，下面空一大块；
    // 以后加减一行又要重新调数字。用「宽度固定、高度自适应」就没有这个问题。
    ImGui::SetNextWindowSizeConstraints(ImVec2(panel_width, 0.0f), ImVec2(panel_width, 10000.0f));
    // 放在底部居中、底栏上方：既不挡准星，也不挡左下血量与右下小地图。
    ImGui::SetNextWindowPos(ImVec2((viewport->Size.x - panel_width) * 0.5f,
                                   viewport->Size.y - 200.0f * scale), ImGuiCond_Always);
    // 近乎不透明，保证数字读得清
    ImGui::SetNextWindowBgAlpha(0.94f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs
                                   | ImGuiWindowFlags_NoBringToFrontOnFocus
                                   | ImGuiWindowFlags_AlwaysAutoResize;
    if (!ImGui::Begin("##assembly_overlay", nullptr, flags)) {
        ImGui::End();
        return;
    }

    // 标题兼关闭提示
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "装配  F1 关闭");
    ImGui::Separator();

    const char *state_text = "未同步";
    ImVec4 state_color(0.6f, 0.6f, 0.6f, 1.0f);
    switch (view.core_basic_state) {
        // 可开始
        case 1: state_text = "初始位"; state_color = ImVec4(0.45f, 0.85f, 0.54f, 1.0f); break;
        // 进行中
        case 2: state_text = "运动中"; state_color = ImVec4(0.95f, 0.78f, 0.35f, 1.0f); break;
        // 可确认
        case 3: state_text = "已到位"; state_color = ImVec4(0.45f, 0.85f, 0.54f, 1.0f); break;
        default: break;
    }
    ImGui::TextDisabled("核心");
    ImGui::SameLine(64.0f * scale);
    ImGui::TextColored(state_color, "%s", state_text);
    if (view.remain_seconds > 0) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "剩余 %us", view.remain_seconds);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("上限 %u", view.max_difficulty);

    ImGui::TextDisabled("难度");
    ImGui::SameLine(64.0f * scale);
    for (int digit = 1; digit <= 4; ++digit) {
        const bool selectable = (view.max_difficulty == 0 || digit <= static_cast<int>(view.max_difficulty));
        const bool selected = (digit == view.selected_difficulty);
        if (digit > 1) {
            ImGui::SameLine();
        }
        // 选中：绿
        const ImVec4 color = selected ? ImVec4(0.45f, 0.85f, 0.54f, 1.0f)
                                      // 可选：浅灰
                                      : (selectable ? ImVec4(0.80f, 0.82f, 0.86f, 1.0f)
                                                    // 超上限：暗灰
                                                    : ImVec4(0.42f, 0.44f, 0.48f, 1.0f));
        // 选中的加方括号
        ImGui::TextColored(color, selected ? "[%d]" : " %d ", digit);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("数字键切换");

    ImGui::Separator();
    // 主操作提示：只说「现在按回车会发生什么」，避免操作手在窗口里思考。
    if (view.core_idle) {
        ImGui::TextColored(view.difficulty_in_range ? ImVec4(0.45f, 0.85f, 0.54f, 1.0f)
                                                    : ImVec4(0.95f, 0.42f, 0.42f, 1.0f),
                           "[Enter] 开始兑换 难度 %d", view.selected_difficulty);
        if (!view.difficulty_in_range) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "（超过上限 %u）", view.max_difficulty);
        }
    } else if (view.core_ready) {
        ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.54f, 1.0f), "[Enter] 确认装配 难度 %d", view.selected_difficulty);
    } else {
        // 说明原因，而不是让按钮「静默失效」
        ImGui::TextDisabled("当前不可操作（等待核心到位）");
    }

    if (view.core_in_progress) {
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "[Backspace] 取消装配");
    }

    ImGui::End();
}

}  // namespace

// 装配浮层：2027 只有重装有装配流程，F1 开关，Enter 执行、Backspace 取消、1~4 选难度。
bool ShowAssemblyOverlayImpl(const State &state, RoboGo::io::MqttClient &mqtt_client) {
    // 指令统一走 CommandActions
    (void) mqtt_client;
    // 只由 UI 线程读写
    static bool overlay_open = false;
    // 0 表示还没初始化
    static int selected_difficulty = 0;

    const uint32_t robot_id = GetCurrentRobotId(state);
    // 不在比赛模式或不是重装
    if (!is_in_game_mode() || !IsOneOf(robot_id, 1, 101)) {
        // 收起，避免退出比赛后残留
        overlay_open = false;
        return false;
    }

    const ImGuiIO &io = ImGui::GetIO();
    HandleAssemblyHotkeys(io, overlay_open, selected_difficulty);
    if (!overlay_open) {
        return false;
    }

    // ---------- 核心状态（与开局面板同一套判定） ----------
    const bool has_core_state = state.tech_core_motion_state_sync.has_value();
    AssemblyView view;
    view.selected_difficulty = selected_difficulty;
    view.core_basic_state = has_core_state ? state.tech_core_motion_state_sync->basic_state() : 0;
    view.max_difficulty = has_core_state ? state.tech_core_motion_state_sync->maximum_difficulty_level() : 0;
    view.remain_seconds = has_core_state ? state.tech_core_motion_state_sync->remain_time_all() : 0;
    // 初始位：可以开始兑换
    view.core_idle = view.core_basic_state == 1;
    // 已到位：可以确认装配
    view.core_ready = view.core_basic_state == 3;
    // 进行中：可以取消
    view.core_in_progress = view.core_basic_state == 2 || view.core_basic_state == 3;
    view.difficulty_in_range = selected_difficulty >= 1 && selected_difficulty <= 4
                               && (view.max_difficulty == 0
                                   || selected_difficulty <= static_cast<int>(view.max_difficulty));

    HandleAssemblyCommands(view);
    DrawAssemblyOverlay(view);
    return true;
}
}  // namespace RoboGo::panel::detail

bool ShowAssemblyOverlay(const State &state, RoboGo::io::MqttClient &mqtt_client) {
    return RoboGo::panel::detail::ShowAssemblyOverlayImpl(state, mqtt_client);
}
