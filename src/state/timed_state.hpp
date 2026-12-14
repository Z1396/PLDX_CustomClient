// timed_state.hpp：下行数据的来源、更新时刻与时效判定。
//
// 设计目标：
// - 每个 topic 只保留一份权威时标，handler 解析成功后自动刷新；
// - UI/规则模块读同一份时效视图，避免“旧数据当实时数据”；
// - 断链时显式标记 Lost，重连后由新消息自动恢复 Fresh；
// - 不依赖 UI、MQTT 或 State 的其他字段，便于独立测试。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "protocol/message_metadata.hpp"
namespace RoboGo::state {

enum class DataSource {
    Unknown,
    // 裁判系统 MQTT
    Referee,
    // 本机操作手输入
    Operator,
    // 队内终端共享
    TeamShared,
    // 模拟器/回放
    Simulator,
};

enum class DataValidity {
    // 尚未收到过有效数据
    Unknown,
    // 在超时窗口内
    Fresh,
    // 超过超时窗口，但曾有有效数据
    Stale,
    // 链路断开或显式失效
    Lost,
};

struct TopicTiming {
    std::chrono::steady_clock::time_point updated_at{};
    DataSource source = DataSource::Unknown;
    // 每次成功更新 +1
    std::uint64_t revision = 0;
    // 成功更新次数
    std::uint64_t count = 0;
    bool lost = false;
};

struct TopicTimingView {
    TopicTiming timing{};
    std::chrono::milliseconds age{0};
    std::chrono::milliseconds timeout{0};
    DataValidity validity = DataValidity::Unknown;
};

class TimedState {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    // handler 解析成功后调用；topic 必须是元数据中的已知下行。
    void MarkUpdated(std::string_view topic, DataSource source = DataSource::Referee,
                     TimePoint now = Clock::now());

    // 链路断开时调用；只标记曾经收到过数据的 topic。
    void MarkLost(std::string_view topic);
    void MarkAllLost();

    // 换局/重新登录时清空全部时标。
    void Reset();

    [[nodiscard]] TopicTimingView Query(std::string_view topic,
                                        TimePoint now = Clock::now()) const;

    // 供 F3/自检页显示：曾经有数据但已过期/失效的 topic 数量。
    [[nodiscard]] std::size_t StaleCount(TimePoint now = Clock::now()) const;
    [[nodiscard]] std::size_t LostCount() const;
    [[nodiscard]] bool HasData() const;

    // 按元数据频率推导超时：3 个周期，钳制在 120ms~3s；纯触发式 topic 不自然过期（24h）。
    [[nodiscard]] static std::chrono::milliseconds TimeoutFor(std::string_view topic);

private:
    [[nodiscard]] static std::optional<std::size_t> IndexOf(std::string_view topic);
    std::array<TopicTiming, protocol::kMessageMetadataCount> entries_{};
};

[[nodiscard]] const char *ToString(DataSource source);
[[nodiscard]] const char *ToString(DataValidity validity);

}  // namespace RoboGo::state
