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
// · 日志本身的合并、去重、repeat_count 累计都在 MQTT handler 里完成，本文件只负责呈现。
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
    switch (log.type) {
        case 0:  return RoboGo::ui::V(RoboGo::ui::kTextPrimary);
        case 1:  return RoboGo::ui::V(RoboGo::ui::kWarning);
        case 2:  return RoboGo::ui::V(RoboGo::ui::kTeamRed);
        default: return RoboGo::ui::V(RoboGo::ui::kTextPrimary);
    }
}

/**
 * @brief 行首细竖标的颜色，与文字同级别但更克制。
 * @note 思路：只警告/错误两级上色，普通日志用低透明度的三级文字色，让竖标起到「扫一眼定位异常」的作用而不喧宾夺主。
 */
ImU32 GetLogMarkColor(const LogEntry &log) {
    switch (log.type) {
        case 1:  return RoboGo::ui::WithAlpha(RoboGo::ui::kWarning, 210);
        case 2:  return RoboGo::ui::WithAlpha(RoboGo::ui::kTeamRed, 220);
        default: return RoboGo::ui::WithAlpha(RoboGo::ui::kTextTertiary, 170);
    }
}

// 合并后的日志行视图：不拷贝日志内容，仅持有一条日志的指针 + 来源标签与来源色。
// 生命周期仅限 ShowLogPanel 一帧；State 里的日志数组在函数执行期间不会被改写。
struct CombinedLogLine {
    const LogEntry *entry = nullptr;
    const char *source = nullptr;
    ImU32 source_color = 0;
};

// 击杀行由 event_formatter 固定生成成「红3 × 蓝1」；拆成两段后可分别按阵营着色。
struct KillLine {
    std::string_view killer;
    std::string_view victim;
};

/**
 * @brief 识别「红/蓝 + 名称 × 红/蓝 + 名称」格式的击杀行。
 * @note 只接受两段都以「红」或「蓝」开头的文本，避免把普通日志误判成击杀。
 */
std::optional<KillLine> ParseKillLine(const std::string &text) {
    constexpr std::string_view separator = " × ";
    const size_t pos = text.find(separator);
    if (pos == std::string::npos || pos == 0) {
        return std::nullopt;
    }
    const std::string_view killer(text.data(), pos);
    const std::string_view victim(text.data() + pos + separator.size(),
                                  text.size() - pos - separator.size());
    const auto is_team_name = [](std::string_view name) {
        return name.rfind("红", 0) == 0 || name.rfind("蓝", 0) == 0;
    };
    if (!is_team_name(killer) || !is_team_name(victim)) {
        return std::nullopt;
    }
    return KillLine{killer, victim};
}

// 击杀行专用：红队名字用红、蓝队名字用蓝。
ImU32 TeamColorOf(std::string_view name) {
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
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
                                    | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground
                                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;
    if (!ImGui::Begin("LogPanel", nullptr, window_flags)) {
        ImGui::End();
        return;
    }

    std::vector<CombinedLogLine> combined_logs;
    combined_logs.reserve(state.vehicle_logs.size() + state.system_logs.size());
    for (const auto &log: state.vehicle_logs) {
        combined_logs.push_back({&log, "本车", RoboGo::ui::kAccent});
    }
    for (const auto &log: state.system_logs) {
        combined_logs.push_back({&log, "系统", RoboGo::ui::kTeamBlue});
    }
    std::ranges::sort(combined_logs, [](const CombinedLogLine &lhs, const CombinedLogLine &rhs) {
        return lhs.entry->sequence < rhs.entry->sequence;
    });

    // 子窗口只用来让新日志自动滚到底部，不承担视觉容器作用。
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("CombinedLogs", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    // 记录「加新内容前是否停在底部」：用户往上翻看历史时，新日志不再把视图拽回底部。
    const float s = ImGui::GetScale();
    const bool was_at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f * s;
    if (combined_logs.empty()) {
        ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextSecondary), "暂无日志");
    } else {
        static uint64_t last_rendered_sequence = 0;
        const uint64_t newest_sequence = combined_logs.back().entry->sequence;
        ImGui::PushTextWrapPos(0.0f);
        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        for (const CombinedLogLine &line: combined_logs) {
            const auto kill = ParseKillLine(line.entry->text);
            const ImVec4 color = GetLogTextColor(*line.entry);
            const ImVec2 cursor = ImGui::GetCursorScreenPos();
            // 击杀行的竖标跟随击杀者阵营；普通日志仍按级别取色。
            const ImU32 mark_color = kill.has_value()
                                             ? RoboGo::ui::WithAlpha(TeamColorOf(kill->killer), 200)
                                             : GetLogMarkColor(*line.entry);
            draw_list->AddRectFilled(ImVec2(cursor.x, cursor.y + 3.0f * s),
                                     ImVec2(cursor.x + 3.0f * s, cursor.y + 15.0f * s),
                                     mark_color, 1.5f * s);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 10.0f * s);
            // 时间戳、来源、正文分三级取色：时间最弱，来源按「本车/系统」区分，正文按级别着色。
            ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextTertiary), "[%s]", line.entry->time);
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::TextColored(RoboGo::ui::V(line.source_color), "[%s]", line.source);
            ImGui::SameLine(0.0f, 5.0f);
            if (kill.has_value()) {
                // 「红3 × 蓝1」：击杀者/被击杀者分别用红蓝字体，中间的 × 保持中性。
                ImGui::TextColored(RoboGo::ui::V(TeamColorOf(kill->killer)), "%.*s",
                                   static_cast<int>(kill->killer.size()), kill->killer.data());
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextSecondary), "×");
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextColored(RoboGo::ui::V(TeamColorOf(kill->victim)), "%.*s",
                                   static_cast<int>(kill->victim.size()), kill->victim.data());
                if (line.entry->repeat_count > 1) {
                    ImGui::SameLine(0.0f, 5.0f);
                    ImGui::TextColored(RoboGo::ui::V(RoboGo::ui::kTextTertiary), "x%u",
                                       line.entry->repeat_count);
                }
            } else if (line.entry->repeat_count > 1) {
                ImGui::TextColored(color, "%s  x%u", line.entry->text.c_str(), line.entry->repeat_count);
            } else {
                ImGui::TextColored(color, "%s", line.entry->text.c_str());
            }
        }
        ImGui::PopTextWrapPos();
        if (newest_sequence != last_rendered_sequence) {
            // 首帧或原本就在底部时才跟随滚动；正在上翻阅读时不打断。
            if (last_rendered_sequence == 0 || was_at_bottom) {
                ImGui::SetScrollHereY(1.0f);
            }
            last_rendered_sequence = newest_sequence;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::End();
}
