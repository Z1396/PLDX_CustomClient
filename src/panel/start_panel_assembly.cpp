// start_panel_assembly.cpp：重装赛前装配面板与比赛中 F1 装配浮层。
//
// 从 start_panel.cpp 拆出：装配状态、难度选择、开始/确认/取消指令与浮层绘制。
//
// 数据流：读取 TechCoreMotionStateSync 的核心状态、难度上限和倒计时，将键盘操作
// 转换为 Assembly(难度, operation)：0=开始兑换、1=确认装配、2=取消装配。
// 不变量：仅比赛模式中的重装（1/101）可打开；难度与开局输入框双向保持一致；
// 相同 operation+difficulty 一秒内只发送一次，不同内容不被时间窗误拦截。
// 布局：372px 宽、距主视口底部 200px，所有距离按 DPI 缩放，高度由内容自适应。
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

// 返回开局面板与比赛浮层共用的难度输入状态；静态对象只在首次调用时构造。
AssemblyPanelState &GetAssemblyPanelState() {
    // 进程内唯一状态，UI 线程串行访问，无需加锁。
    static AssemblyPanelState assembly_panel_state;
    // 以引用返回，允许输入框和数字键原地更新难度文本。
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
    // basic_state==1：初始位，可开始兑换。
    bool core_idle = false;
    // basic_state==3：已到位，可确认装配。
    bool core_ready = false;
    // basic_state==2/3：流程未结束，可取消。
    bool core_in_progress = false;
    // 本地难度是否在 1~4 与服务器上限内。
    bool difficulty_in_range = false;
    // 浮层当前选中的难度；0 表示尚未从开局输入框初始化。
    int selected_difficulty = 0;
};

// F1 开关浮层；展开时数字键 1~4 选难度（输入框里打字时不抢键）。
void HandleAssemblyHotkeys(const ImGuiIO &io, bool &overlay_open, int &selected_difficulty) {
    // 不吃长按重复
    if (ImGui::IsKeyPressed(ImGuiKey_F1, false) && !io.WantTextInput) {
        // 切换浮层显隐；长按重复已排除。
        overlay_open = !overlay_open;
        // 首次打开时从开局面板带入难度
        if (overlay_open && selected_difficulty <= 0) {
            // 读取开局输入框中的共享难度字符串。
            AssemblyPanelState &panel_state = GetAssemblyPanelState();
            // 非法或空输入回退为 1，并钳制到协议允许的 1~4 档。
            selected_difficulty = std::clamp(
                    RoboGo::app::ParseInteger<int>(panel_state.difficulty_str).value_or(1), 1, 4);  // 解析失败回退 1，最终钳制在 1~4。
        }
    }
    // 浮层关闭或正在文本输入时，不处理数字键，避免抢走输入字符。
    if (!overlay_open || io.WantTextInput) {
        // 本轮没有可处理的难度快捷键。
        return;
    }
    // 依次检查主键盘数字 1~4。
    for (int digit = 1; digit <= 4; ++digit) {
        // 同样排除长按重复，只响应按下沿。
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_1 + (digit - 1)), false)) {
            // 更新浮层选择。
            selected_difficulty = digit;
            // 同步到开局输入框共用的状态。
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
    // 最近一次发送的 operation；无效初值保证首条任意内容都可发送。
    static uint32_t last_sent_operation = 0xFFFFFFFFu;
    // 最近一次发送携带的难度，与 operation 共同构成去重内容。
    static uint32_t last_sent_difficulty = 0;
    // 最近一次发送的单调时钟时间；默认 epoch 表示从未发送。
    static std::chrono::steady_clock::time_point last_assembly_send_time{};
    // 本帧共用一个时间点，避免不同分支计算出不同的时间窗口。
    const auto now_send = std::chrono::steady_clock::now();

    // 判断本次 (operation, difficulty) 是否允许发送。
    const auto send_allowed = [now_send](uint32_t operation, uint32_t difficulty) {
        // 内容不同：立即放行
        if (operation != last_sent_operation || difficulty != last_sent_difficulty) {
            // 不同操作或不同难度是合法的新指令，不受上一条时间窗限制。
            return true;
        }
        // 时间点仍为 epoch，说明进程启动后尚未发送过。
        if (last_assembly_send_time.time_since_epoch().count() == 0) {
            // 从未发过
            return true;
        }
        // 完全相同的内容至少间隔一秒，抑制按键抖动和重复投递。
        return now_send - last_assembly_send_time >= std::chrono::seconds(1);
    };
    // 发送成功后记录内容和时间；只在实际调用 CommandActions 后执行。
    const auto mark_sent = [&](uint32_t operation, uint32_t difficulty) {
        // 保存本次操作号。
        last_sent_operation = operation;
        // 保存本次难度；取消操作固定为 0。
        last_sent_difficulty = difficulty;
        // 保存本帧发送时间，供下一次去重判断。
        last_assembly_send_time = now_send;
    };

    // Enter = 执行当前可做的操作。只设一个键：核心状态本身就把「能做什么」限定死了，
    // 操作手在紧张的窗口里只需要记一个键。
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::GetIO().WantTextInput) {
        // 协议字段使用无符号难度，仅在范围校验通过后发送。
        const auto difficulty_value = static_cast<uint32_t>(view.selected_difficulty);
        // 初始位且难度合法时，Enter 的语义是开始兑换；同内容仍需通过去重。
        if (view.core_idle && view.difficulty_in_range && send_allowed(0, difficulty_value)) {
            // operation 0 = 开始兑换
            RoboGo::io::CommandActions::Default().Assembly(difficulty_value, 0);
            // 记录 operation=0、当前难度和发送时间。
            mark_sent(0, difficulty_value);
        // 否则若核心已到位，Enter 改为确认装配，不会误发开始兑换。
        } else if (view.core_ready && view.difficulty_in_range && send_allowed(1, difficulty_value)) {
            // operation 1 = 确认装配
            RoboGo::io::CommandActions::Default().Assembly(difficulty_value, 1);
            // 确认指令与开始指令 operation 不同，因此可立即发送并分别去重。
            mark_sent(1, difficulty_value);
        }
        // 其余情况不发送：界面上已有「当前不可操作」的提示。
    }

    // Backspace = 取消装配（流程进行中才有效，难度参数无意义填 0）。
    // Backspace 仅在非文本输入、流程进行中且取消指令未被去重时处理。
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false) && !ImGui::GetIO().WantTextInput
        && view.core_in_progress && send_allowed(2, 0)) {  // 三个条件共同决定取消指令是否执行。
        // 取消不需要难度，协议固定填 0。
        RoboGo::io::CommandActions::Default().Assembly(0, 2);
        // 记录取消内容，防止一秒内重复取消。
        mark_sent(2, 0);
    }
}

// 浮层本体：状态行 + 难度选择 + 主操作提示。
void DrawAssemblyOverlay(const AssemblyView &view) {
    // 主视口提供尺寸，用于底部居中定位。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    // DPI 缩放作用于所有基准像素。
    const float scale = ImGui::GetScale();
    // 浮层固定宽度 372 基准像素，高度由内容自动计算。
    const float panel_width = 372.0f * scale;

    // 高度交给 ImGui 按内容算：原来写死 146，实测内容只有 100 出头，下面空一大块；
    // 以后加减一行又要重新调数字。用「宽度固定、高度自适应」就没有这个问题。
    ImGui::SetNextWindowSizeConstraints(ImVec2(panel_width, 0.0f), ImVec2(panel_width, 10000.0f));
    // 放在底部居中、底栏上方：既不挡准星，也不挡左下血量与右下小地图。
    // 水平居中，垂直位于视口底部上方 200 基准像素，避开底栏与左右 HUD。
    ImGui::SetNextWindowPos(ImVec2((viewport->Size.x - panel_width) * 0.5f,
                                   viewport->Size.y - 200.0f * scale), ImGuiCond_Always);  // 第二行参数：纵坐标固定为视口底部上方 200 基准像素。
    // 近乎不透明，保证数字读得清
    ImGui::SetNextWindowBgAlpha(0.94f);
    // 浮层无装饰、不抢焦点/输入/导航，也不保存布局；始终按内容调整高度。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing  // 不保存窗口设置，出现时不抢焦点。
                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs  // 不启用导航，且窗口本身不接收鼠标/键盘输入。
                                   | ImGuiWindowFlags_NoBringToFrontOnFocus  // 不因获得焦点而置顶，始终作为轻量浮层。
                                   | ImGuiWindowFlags_AlwaysAutoResize;  // 高度随内容自动调整。
    // 即使窗口被裁剪，也要配对 End；不可见时无需绘制内容。
    if (!ImGui::Begin("##assembly_overlay", nullptr, flags)) {
        // 结束本次 Begin 对应的窗口作用域。
        ImGui::End();
        // 提前返回，键盘命令已在绘制前处理。
        return;
    }

    // 标题兼关闭提示
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "装配  F1 关闭");
    // 标题下的分隔线。
    ImGui::Separator();

    // 未收到状态时使用灰色“未同步”。
    const char *state_text = "未同步";
    // 默认状态颜色为灰色。
    ImVec4 state_color(0.6f, 0.6f, 0.6f, 1.0f);
    // 将协议核心状态码映射为中文与颜色。
    switch (view.core_basic_state) {
        // 可开始
        case 1: state_text = "初始位"; state_color = ImVec4(0.45f, 0.85f, 0.54f, 1.0f); break;
        // 进行中
        case 2: state_text = "运动中"; state_color = ImVec4(0.95f, 0.78f, 0.35f, 1.0f); break;
        // 可确认
        case 3: state_text = "已到位"; state_color = ImVec4(0.45f, 0.85f, 0.54f, 1.0f); break;
        // 0 或未知值保留“未同步”和灰色。
        default: break;
    }
    // 第一列显示“核心”标签。
    ImGui::TextDisabled("核心");
    // 状态值统一从基准 x=64 开始，保证各行对齐。
    ImGui::SameLine(64.0f * scale);
    // 按状态颜色绘制核心状态。
    ImGui::TextColored(state_color, "%s", state_text);
    // 服务器给出正的剩余时间时，在同一行追加倒计时。
    if (view.remain_seconds > 0) {
        // 与状态文本紧邻排列。
        ImGui::SameLine();
        // 黄色显示剩余秒数。
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "剩余 %us", view.remain_seconds);
    }
    // 最高难度始终显示，0 表示尚未收到服务器限制。
    ImGui::SameLine();
    ImGui::TextDisabled("上限 %u", view.max_difficulty);  // 0 表示服务器尚未给出最高难度。

    // 第二行是 1~4 档难度指示。
    ImGui::TextDisabled("难度");
    ImGui::SameLine(64.0f * scale);  // 难度值与“核心”状态使用同一 x 偏移。
    // 逐个绘制难度数字；这里只展示，键盘处理在 HandleAssemblyHotkeys。
    for (int digit = 1; digit <= 4; ++digit) {
        // 上限为 0 时不限制，否则只能选择不超过上限的档位。
        const bool selectable = (view.max_difficulty == 0 || digit <= static_cast<int>(view.max_difficulty));
        // 当前档位用方括号和绿色突出。
        const bool selected = (digit == view.selected_difficulty);
        // 第一个数字已在行首，后续数字横向排列。
        if (digit > 1) {
            ImGui::SameLine();  // 后续档位接在前一档右侧。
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
    // 难度数字后追加键盘操作说明。
    ImGui::SameLine();
    ImGui::TextDisabled("数字键切换");  // 补充数字键切换提示。

    // 分隔状态区与操作提示区。
    ImGui::Separator();
    // 主操作提示：只说「现在按回车会发生什么」，避免操作手在窗口里思考。
    if (view.core_idle) {
        ImGui::TextColored(view.difficulty_in_range ? ImVec4(0.45f, 0.85f, 0.54f, 1.0f)  // 根据难度是否合法选择绿色或红色提示。
                                                    : ImVec4(0.95f, 0.42f, 0.42f, 1.0f),  // 第二行是不合法时的红色。
                           "[Enter] 开始兑换 难度 %d", view.selected_difficulty);  // 提示 Enter 将执行开始兑换并显示当前难度。
        // 难度超上限时额外说明 Enter 为何不会发送。
        if (!view.difficulty_in_range) {
            // 错误原因接在主提示之后。
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "（超过上限 %u）", view.max_difficulty);  // 明确指出当前选择超过服务器上限。
        }
    // 核心已到位时，Enter 的提示切换为确认装配。
    } else if (view.core_ready) {
        // 绿色表示当前可以确认。
        ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.54f, 1.0f), "[Enter] 确认装配 难度 %d", view.selected_difficulty);
    // 其余核心状态下 Enter 没有合法操作。
    } else {
        // 说明原因，而不是让按钮「静默失效」
        ImGui::TextDisabled("当前不可操作（等待核心到位）");
    }

    // 运动中或已到位时才显示取消入口，与实际快捷键条件一致。
    if (view.core_in_progress) {
        // 黄色提示 Backspace 可取消。
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "[Backspace] 取消装配");
    }

    // 结束浮层窗口；本窗口无输入，因此不需要处理控件返回值。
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

    // 服务端身份优先，登录编号兜底；只有重装编号 1/101 有装配流程。
    const uint32_t robot_id = GetCurrentRobotId(state);
    // 不在比赛模式或不是重装
    if (!is_in_game_mode() || !IsOneOf(robot_id, 1, 101)) {
        // 收起，避免退出比赛后残留
        overlay_open = false;
        // 本帧不显示浮层，也不处理任何装配按键。
        return false;
    }

    // 读取本帧 IO，供 F1 和文本输入焦点判断。
    const ImGuiIO &io = ImGui::GetIO();
    // 先处理开关与数字键，再决定本帧是否绘制和处理指令。
    HandleAssemblyHotkeys(io, overlay_open, selected_difficulty);
    // 浮层关闭时仍允许 F1 打开，但不处理 Enter/Backspace 和绘制。
    if (!overlay_open) {
        return false;  // 浮层关闭时不绘制、不处理指令。
    }

    // ---------- 核心状态（与开局面板同一套判定） ----------
    // optional 缺失表示尚未收到同步，所有数值按未知/0 处理。
    const bool has_core_state = state.tech_core_motion_state_sync.has_value();
    // 组装仅供本帧使用的视图，避免绘制和命令处理重复解引用 optional。
    AssemblyView view;
    // 带入当前键盘选择。
    view.selected_difficulty = selected_difficulty;
    // 核心基础状态：0 未知，1 初始位，2 运动中，3 已到位。
    view.core_basic_state = has_core_state ? state.tech_core_motion_state_sync->basic_state() : 0;
    // 服务器允许的最高难度；0 表示暂无上限数据。
    view.max_difficulty = has_core_state ? state.tech_core_motion_state_sync->maximum_difficulty_level() : 0;
    // 全流程剩余秒数，仅用于显示。
    view.remain_seconds = has_core_state ? state.tech_core_motion_state_sync->remain_time_all() : 0;
    // 初始位：可以开始兑换
    view.core_idle = view.core_basic_state == 1;
    // 已到位：可以确认装配
    view.core_ready = view.core_basic_state == 3;
    // 进行中：可以取消
    view.core_in_progress = view.core_basic_state == 2 || view.core_basic_state == 3;
    // 本地选择必须在 1~4 内；服务器上限为 0 时不额外限制。
    view.difficulty_in_range = selected_difficulty >= 1 && selected_difficulty <= 4
                               // 上限存在时，选择不得超过它。
                               && (view.max_difficulty == 0
                                   || selected_difficulty <= static_cast<int>(view.max_difficulty));  // 服务器上限非零时，选择值不得超过上限。

    // 根据当前状态和按键发送开始/确认/取消指令。
    HandleAssemblyCommands(view);
    // 绘制状态、难度和当前可执行操作。
    DrawAssemblyOverlay(view);
    // 告知调用方浮层本帧处于打开状态。
    return true;
}
}  // namespace RoboGo::panel::detail

// 对外薄封装：保持面板公共接口稳定，具体实现位于 detail 命名空间。
bool ShowAssemblyOverlay(const State &state, RoboGo::io::MqttClient &mqtt_client) {
    // 转发给内部实现；MQTT 客户端本身不直接使用，指令由 CommandActions 发送。
    return RoboGo::panel::detail::ShowAssemblyOverlayImpl(state, mqtt_client);
}
