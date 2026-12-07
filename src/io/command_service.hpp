// command_service.hpp：上行指令统一服务。
//
// 职责：
// - 协议校验 + 序列化（复用 outgoing_validator）；
// - 连接状态、关键动作确认、按 topic 限频、幂等去重；
// - 指令状态机与审计记录（Submitted/Acked/Failed/Timeout）；
// - 通过可注入的 transport 回调发布，便于单元测试，不直接依赖 MqttClient。
//
// 高频连续量（KeyboardMouseControl / CustomControl）仍走 PublishCommand 快路径，
// 避免 75Hz 审计记录和无锁路径上的额外开销；离散赛事指令统一走本服务。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <google/protobuf/message_lite.h>

namespace RoboGo::io {

enum class CommandClass {
    Control,  // 连续控制量（预留；高频路径目前仍走 PublishCommand）
    Action,   // 普通赛事指令
    Critical, // 发射/确认装配等危险动作，必须显式 confirmed
};

enum class CommandStatus {
    Rejected,  // 未通过预检/校验/限频/幂等
    Submitted, // 已交给发布回调，不代表对端收到
    Acked,     // 收到协议回执且成功
    Failed,    // 收到协议回执且失败
    Timeout,   // 期待回执但超时
};

struct CommandOptions {
    CommandClass command_class = CommandClass::Action;
    std::string label;                       // 审计用可读名称，空则使用 topic
    bool expects_ack = false;                // 是否等待 Acknowledge
    std::optional<std::uint32_t> protocol_command_id; // 与回执中的 command_id 对应
    bool confirmed = false;                  // Critical 必须为 true，表示 UI 已二次确认
    bool track = true;                       // false 时不写审计记录（高频路径预留）
};

struct CommandResult {
    bool accepted = false;
    CommandStatus status = CommandStatus::Rejected;
    std::string detail;
    std::uint64_t record_id = 0;
};

struct CommandRecord {
    std::uint64_t id = 0;
    std::string topic;
    std::string label;
    CommandClass command_class = CommandClass::Action;
    CommandStatus status = CommandStatus::Rejected;
    std::string detail;
    std::size_t bytes = 0;
    std::optional<std::uint32_t> protocol_command_id;
    bool expects_ack = false;
    std::chrono::steady_clock::time_point created_at{};
    std::chrono::steady_clock::time_point updated_at{};
};

class CommandService {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using ClockFn = std::function<TimePoint()>;
    using ConnectedFn = std::function<bool()>;
    using PublishFn = std::function<void(std::string, std::string)>;

    explicit CommandService(ClockFn clock = [] { return Clock::now(); });

    // 进程默认实例：Application 启动时 Bind 到 MqttClient，退出时 Unbind。
    static CommandService &Default();

    void Bind(ConnectedFn connected, PublishFn publish);
    void Unbind();
    [[nodiscard]] bool IsBound() const;

    // 预检通过后发布。失败时 accepted=false，detail 给出原因。
    CommandResult Submit(std::string_view topic, const google::protobuf::MessageLite &message,
                         CommandOptions options = {});

    // 协议回执：按 topic + protocol_command_id 匹配最近一条 Submitted 记录。
    void Acknowledge(std::string_view topic, std::uint32_t protocol_command_id, bool success,
                     std::string detail = {});

    // 主循环/UI 每帧调用，把等待回执超时的记录标为 Timeout。
    void Tick();

    [[nodiscard]] std::vector<CommandRecord> Snapshot() const;
    [[nodiscard]] std::size_t RecordCount() const;

private:
    struct Policy {
        std::chrono::milliseconds min_interval{100};
        std::chrono::milliseconds idempotency_window{150};
        std::chrono::milliseconds ack_timeout{1500};
        bool idempotent = true;
    };
    [[nodiscard]] static Policy PolicyFor(std::string_view topic, CommandClass command_class);
    [[nodiscard]] CommandResult RejectLocked(CommandOptions &options, std::string_view topic,
                                             std::string detail, std::size_t bytes = 0);
    [[nodiscard]] std::uint64_t PushRecordLocked(std::string_view topic, CommandOptions &options,
                                                 CommandStatus status, std::string detail,
                                                 std::size_t bytes, TimePoint now);

    ClockFn clock_;
    mutable std::mutex mutex_;
    ConnectedFn connected_;
    PublishFn publish_;
    std::unordered_map<std::string, TimePoint> last_sent_;
    std::unordered_map<std::size_t, TimePoint> idempotency_;
    std::deque<CommandRecord> records_;
    std::uint64_t next_record_id_ = 1;
};

[[nodiscard]] const char *ToString(CommandClass command_class);
[[nodiscard]] const char *ToString(CommandStatus status);

}  // namespace RoboGo::io
