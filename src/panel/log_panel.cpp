// log_panel.cpp：运行日志面板的实现。
//
// 把 State::vehicle_logs 与 system_logs 合并、按 sequence 排序后滚动展示，
// 每行带一条按级别取色的细竖标，重复日志折叠为 (×N)。
// 数据流：只读 State 里的两条 LogEntry 数组；合并阶段只收集指针（CombinedLogLine），
// 不拷贝日志内容，避免每帧复制整份日志。
// 设计要点：
// · 用透明 Child 窗口承载自动滚动（SetScrollHereY），它只是滚动容器，
// 不承担视觉边框或背景，符合「事件直接浮在背景上」的定稿；
// · 仅当最新 sequence 与上一帧不同时才 SetScrollHereY，避免用户手动往上翻时被反复拽回底部；
// · 级别 0/1/2 分别映射普通/警告/错误，未知级别回落到普通色，不抛异常；
// · 日志写入、去重、repeat_count 累计与限长在 main_window.cpp 完成：两个缓冲区
//   超过 50 条丢弃最旧记录，系统日志仅折叠 2 秒窗口内的相邻同文本；本文件只读呈现；
// · 合并后按 sequence 排序，重复条目只追加 xN，不复制或展开重复正文。
// 依赖：ImGui、ui/theme.hpp、main_window.hpp（LogEntry / State 定义）。
// 注意：窗口带 NoScrollbar，滚动完全由程序控制；不要在别处再对同一 Child 调 SetScrollHereY。
// 2027-11-06 按「主界面定稿」：去掉「本车日志 + 系统日志」标题，事件直接浮在背景上；
// 每行加一条按级别取色的细竖标，替代原来的灰面板与标题，其余日志合并/去重/自动滚动逻辑不变。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
// [/pch-split]
#include "log_panel.hpp"
#include "ui/theme.hpp"

#include <optional>
#include <string_view>
namespace {

/**
 * @brief 根据日志类型返回展示颜色（0=普通，1=警告，2=错误）。
 * @note 思路：default 回落到普通色，保证将来新增级别不会显示成黑色或崩溃。
 * @return ImGui 需要的 ImVec4（由 theme.hpp 的 V() 从 ImU32 转换）。
 */
ImVec4 GetLogTextColor(const LogEntry &log) {
    // 按日志级别选择文字色。
    switch (log.type) {
        // type 0 或未知普通级别使用主要文字色。
        case 0:  return RoboGo::ui::V(RoboGo::ui::kTextPrimary);
        // type 1 警告使用主题警告色。
        case 1:  return RoboGo::ui::V(RoboGo::ui::kWarning);
        // type 2 错误使用阵营红。
        case 2:  return RoboGo::ui::V(RoboGo::ui::kTeamRed);
        // 未知级别回落到普通文字色，避免新增枚举导致不可读。
        default: return RoboGo::ui::V(RoboGo::ui::kTextPrimary);
    }
}

/**
 * @brief 行首细竖标的颜色，与文字同级别但更克制。
 * @note 思路：只警告/错误两级上色，普通日志用低透明度的三级文字色，让竖标起到「扫一眼定位异常」的作用而不喧宾夺主。
 */
ImU32 GetLogMarkColor(const LogEntry &log) {
    // 按级别选择行首竖标颜色。
    switch (log.type) {
        // 警告竖标使用带透明度的警告色。
        case 1:  return RoboGo::ui::WithAlpha(RoboGo::ui::kWarning, 210);
        // 错误竖标使用带透明度的红色。
        case 2:  return RoboGo::ui::WithAlpha(RoboGo::ui::kTeamRed, 220);
        // 普通及未知级别使用低透明度三级文字色。
        default: return RoboGo::ui::WithAlpha(RoboGo::ui::kTextTertiary, 170);
    }
}

// 合并后的日志行视图：不拷贝日志内容，仅持有一条日志的指针 + 来源标签与来源色。
// 生命周期仅限 ShowLogPanel 一帧；State 里的日志数组在函数执行期间不会被改写。
struct CombinedLogLine {
    // 指向 State 中日志的非拥有指针，仅本帧有效。
    const LogEntry *entry = nullptr;
    // 来源标签为“本车”或“系统”，使用静态字符串。
    const char *source = nullptr;
    // 来源标签颜色，与正文级别色区分。
    ImU32 source_color = 0;
};

// 击杀行由 event_formatter 固定生成成「红3 × 蓝1」；拆成两段后可分别按阵营着色。
struct KillLine {
    // 击杀者名称的 string_view，指向原日志文本内部。
    std::string_view killer;
    // 被击杀者名称的 string_view，同样不复制文本。
    std::string_view victim;
};

/**
 * @brief 识别「红/蓝 + 名称 × 红/蓝 + 名称」格式的击杀行。
 * @note 只接受两段都以「红」或「蓝」开头的文本，避免把普通日志误判成击杀。
 */
std::optional<KillLine> ParseKillLine(const std::string &text) {
    // 击杀事件固定使用的分隔符。
    constexpr std::string_view separator = " × ";
    // 查找分隔符位置，以拆分击杀者和被击杀者。
    const size_t pos = text.find(separator);
    // 没有分隔符或分隔符位于开头时不是合法击杀行。
    if (pos == std::string::npos || pos == 0) {
        // 返回空 optional，调用方按普通日志着色。
        return std::nullopt;
    }
    // 从开头到分隔符构造击杀者视图。
    const std::string_view killer(text.data(), pos);
    // 从分隔符之后构造被击杀者视图。
    const std::string_view victim(text.data() + pos + separator.size(),
                                  // 长度扣除前半段和分隔符，保证视图不越界。
                                  text.size() - pos - separator.size());
    // 判断名称是否以“红”或“蓝”开头。
    const auto is_team_name = [](std::string_view name) {
        // 只接受这两个阵营前缀，降低普通文本误判概率。
        return name.rfind("红", 0) == 0 || name.rfind("蓝", 0) == 0;
    };
    // 任一段不是阵营名称都不按击杀行处理。
    if (!is_team_name(killer) || !is_team_name(victim)) {
        // 返回空 optional。
        return std::nullopt;
    }
    // 返回成功拆分的击杀行视图。
    return KillLine{killer, victim};
}

// 击杀行专用：红队名字用红、蓝队名字用蓝。
ImU32 TeamColorOf(std::string_view name) {
    // 以“红”开头返回红色，否则返回蓝色；调用前已校验前缀。
    return name.rfind("红", 0) == 0 ? RoboGo::ui::kTeamRed : RoboGo::ui::kTeamBlue;
}

}  // namespace

/**
 * @brief 合并本车日志与系统日志并按序号排序后滚动展示。
 * @param state 只读全局状态。
 * @note 思路：把两条 vector 的指针收集到 combined_logs，按 sequence 升序排序后逐行画竖标 + [时间][来源] 正文（repeat_count>1 追加
 *        xN）；透明 Child 只负责滚动，仅当最新 sequence 变化时才 SetScrollHereY(1.0)，避免打断用户手动上翻。
 */
void ShowLogPanel(const State &state) {
    // 日志窗口不参与导航、装饰、移动和设置保存。
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                    // 无背景且隐藏外层滚动条，滚动由内部子窗口负责。
                                    | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground
                                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;  // 外层日志窗口无背景、不保存设置并隐藏滚动条。
    // Begin 失败时仍需配对 End。
    if (!ImGui::Begin("LogPanel", nullptr, window_flags)) {
        // 结束未显示的外层窗口。
        ImGui::End();
        // 本帧不合并或绘制日志。
        return;
    }

    // 合并后的指针数组，避免复制日志正文。
    std::vector<CombinedLogLine> combined_logs;
    // 预留两个来源的总条数，减少 vector 扩容。
    combined_logs.reserve(state.vehicle_logs.size() + state.system_logs.size());
    // 遍历本车日志。
    for (const auto &log: state.vehicle_logs) {
        // 保存日志指针、来源“本车”和本车来源色。
        combined_logs.push_back({&log, "本车", RoboGo::ui::kAccent});
    }
    // 遍历系统日志。
    for (const auto &log: state.system_logs) {
        // 保存日志指针、来源“系统”和系统来源色。
        combined_logs.push_back({&log, "系统", RoboGo::ui::kTeamBlue});
    }
    // 按 sequence 升序排序，合并两个来源的时间顺序。
    std::ranges::sort(combined_logs, [](const CombinedLogLine &lhs, const CombinedLogLine &rhs) {
        // 序号较小的日志排在前面；相同序号不保证稳定顺序。
        return lhs.entry->sequence < rhs.entry->sequence;
    });  // 结束当前日志行的击杀识别。

    // 子窗口只用来让新日志自动滚到底部，不承担视觉容器作用。
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    // 创建占满剩余区域的内部滚动子窗口，不绘制背景和滚动条。
    ImGui::BeginChild("CombinedLogs", ImVec2(0, 0), ImGuiChildFlags_None,
                      // 子窗口只承载滚动与裁剪，不承担视觉边框。
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    // 记录「加新内容前是否停在底部」：用户往上翻看历史时，新日志不再把视图拽回底部。
    const float s = ImGui::GetScale();
    // 记录新内容到达前是否接近底部；2 基准像素容差处理浮点误差。
    const bool was_at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f * s;
    // 合并结果为空时显示占位文本。
    if (combined_logs.empty()) {
        // 用次级文字色显示“暂无日志”。
        ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextSecondary), "暂无日志");
    } else {  // 有日志但最新序号未变化时不触发自动滚动。
        // 上一帧已处理的最新日志序号，仅在有日志时使用。
        static uint64_t last_rendered_sequence = 0;
        // 排序后 back 是当前最新 sequence。
        const uint64_t newest_sequence = combined_logs.back().entry->sequence;
        // 开启自动换行，避免长日志撑宽窗口。
        ImGui::PushTextWrapPos(0.0f);
        // 取得窗口绘制列表，用于每行左侧级别竖标。
        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        // 按时间顺序逐条绘制合并日志。
        for (const CombinedLogLine &line: combined_logs) {
            // 尝试识别击杀行；普通日志返回 nullopt。
            const auto kill = ParseKillLine(line.entry->text);
            // 按日志级别取得正文颜色。
            const ImVec4 color = GetLogTextColor(*line.entry);
            // 记录当前行左上角屏幕坐标，竖标与文字共用该 y。
            const ImVec2 cursor = ImGui::GetCursorScreenPos();
            // 击杀行的竖标跟随击杀者阵营；普通日志仍按级别取色。
            const ImU32 mark_color = kill.has_value()
                                             // 击杀行竖标使用击杀者阵营色。
                                             ? RoboGo::ui::WithAlpha(TeamColorOf(kill->killer), 200)
                                             // 普通日志竖标使用级别色。
                                             : GetLogMarkColor(*line.entry);
            // 在行首绘制 3 基准像素宽的圆角竖标。
            draw_list->AddRectFilled(ImVec2(cursor.x, cursor.y + 3.0f * s),
                                     // 竖标上下各留 3 基准像素，高度 12 基准像素。
                                     ImVec2(cursor.x + 3.0f * s, cursor.y + 15.0f * s),
                                     // 颜色由击杀阵营或日志级别决定。
                                     mark_color, 1.5f * s);
            // 文字 x 右移 10 基准像素，给竖标和间距留位。
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 10.0f * s);
            // 时间戳、来源、正文分三级取色：时间最弱，来源按「本车/系统」区分，正文按级别着色。
            ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextTertiary), "[%s]", line.entry->time);
            // 时间戳使用三级弱化色。
            ImGui::SameLine(0.0f, 4.0f);
            // 时间与来源之间保留 4px 间距。
            ImGui::TextColored(RoboGo::ui::V(line.source_color), "[%s]", line.source);
            // 来源标签使用本车/系统各自颜色。
            ImGui::SameLine(0.0f, 5.0f);
            // 来源与正文之间保留 5px 间距。
            if (kill.has_value()) {
                // 击杀行拆成击杀者、分隔符、被击杀者三段着色。
                // 「红3 × 蓝1」：击杀者/被击杀者分别用红蓝字体，中间的 × 保持中性。
                ImGui::TextColored(RoboGo::ui::V(TeamColorOf(kill->killer)), "%.*s",
                                   // 按击杀者阵营色绘制名称，使用精度限制 string_view 长度。
                                   static_cast<int>(kill->killer.size()), kill->killer.data());
                // 击杀者与 × 之间保留 3px。
                ImGui::SameLine(0.0f, 3.0f);
                // 中性色绘制击杀分隔符。
                ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextSecondary), "×");
                // × 与被击杀者之间保留 3px。
                ImGui::SameLine(0.0f, 3.0f);
                // 按被击杀者阵营色绘制名称。
                ImGui::TextColored(RoboGo::ui::V(TeamColorOf(kill->victim)), "%.*s",
                                   static_cast<int>(kill->victim.size()), kill->victim.data());  // 传入被击杀者视图长度与数据指针。
                // 击杀行重复次数大于 1 时追加折叠计数。
                if (line.entry->repeat_count > 1) {
                    // 计数与被击杀者名称保持 5px 间距。
                    ImGui::SameLine(0.0f, 5.0f);
                    // 用弱化色显示“xN”，不重复绘制整行。
                    ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextTertiary), "x%u",
                                       line.entry->repeat_count);  // 重复次数来自 MQTT 合并后的 LogEntry。
                }
            // 非击杀行且 repeat_count>1 时，在正文后追加 xN。
            } else if (line.entry->repeat_count > 1) {
                // 正文与重复次数使用同一级别颜色。
                ImGui::TextColored(color, "%s  x%u", line.entry->text.c_str(), line.entry->repeat_count);
            // 非击杀且未重复时只绘制原始正文。
            } else {
                // 使用级别颜色和 %s 输出，避免把日志中的 % 当作格式符。
                ImGui::TextColored(color, "%s", line.entry->text.c_str());
            }
        }
        // 关闭自动换行，恢复 ImGui 状态。
        ImGui::PopTextWrapPos();
        // 只有最新 sequence 变化才考虑自动滚动，避免每帧强制拉回底部。
        if (newest_sequence != last_rendered_sequence) {
            // 首帧或原本就在底部时才跟随滚动；正在上翻阅读时不打断。
            // 首帧或新日志到达前停在底部时才跟随；用户上翻时不打断。
            if (last_rendered_sequence == 0 || was_at_bottom) {
                // 滚动到底部，1.0 表示对齐子窗口底部。
                ImGui::SetScrollHereY(1.0f);
            }
            // 记录本次已处理的最新序号。
            last_rendered_sequence = newest_sequence;
        }
    }
    // 结束滚动子窗口，与 BeginChild 配对。
    ImGui::EndChild();
    // 恢复子窗口背景色。
    ImGui::PopStyleColor();

    // 结束外层日志窗口。
    ImGui::End();
}
