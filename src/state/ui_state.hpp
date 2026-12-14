// ui_state.hpp：纯界面状态（日志、事件提示、序号），不参与协议解析。
#pragma once

#include <pch.hpp>

namespace RoboGo::state {

// 一条日志记录（本车日志或系统日志）。
struct LogEntry {
    // 时间戳字符串，格式 "HH:MM:SS"。
    char time[9];
    // 日志正文。
    std::string text;
    // 0: INFO, 1: WARNING, 2: ERROR
    int type = 0;
    // 单调递增序号，用于排序与去重。
    uint64_t sequence = 0;
    // 连续重复次数：去重窗口内再次到达时累加。
    uint32_t repeat_count = 1;
};

// 一条顶部事件提示（Event 消息的可视化摘要）。
struct EventToast {
    // 提示正文（已翻译成中文）
    std::string text;
    // 产生该提示的本地时刻
    std::chrono::steady_clock::time_point time;
    // 紧要程度：0 普通 / 1 重要 / 2 危急
    int level = 0;
};

// 界面状态：只被 UI 线程读写，不进入协议快照。
struct UiState {
    // 下一条日志的全局自增序号（两个日志列表共用）
    uint64_t next_log_sequence = 1;
    // 本车日志
    std::vector<LogEntry> vehicle_logs;
    // 系统日志
    std::vector<LogEntry> system_logs;
    // 上一条系统日志的写入时刻：把短时间重复投递的文本折叠成 ×N。
    std::chrono::steady_clock::time_point last_system_log_time{};
    // 顶部事件提示队列
    std::vector<EventToast> event_toasts;
};

}  // namespace RoboGo::state
