// command_service.cpp：指令预检、限频、幂等、审计与回执状态机实现。
#include "io/command_service.hpp"
#include "protocol/outgoing_validator.hpp"
#include <spdlog/spdlog.h>

#include <algorithm>
#include <functional>
#include <utility>

namespace RoboGo::io {

namespace {
constexpr std::size_t kMaxRecords = 256;
}  // namespace

CommandService::CommandService(ClockFn clock) : clock_(std::move(clock)) {}

CommandService &CommandService::Default() {
    static CommandService service;
    return service;
}

void CommandService::Bind(ConnectedFn connected, PublishFn publish) {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = std::move(connected);
    publish_ = std::move(publish);
}

void CommandService::Unbind() {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = {};
    publish_ = {};
}

bool CommandService::IsBound() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<bool>(connected_) && static_cast<bool>(publish_);
}

CommandService::Policy CommandService::PolicyFor(const std::string_view topic,
                                                 const CommandClass command_class) {
    // 地图点击协议限制 3s 一次；重复窗口交给 min_interval，不再额外做 payload 去重。
    if (topic == "MapClickCmd") {
        return Policy{std::chrono::milliseconds(3000), std::chrono::milliseconds(0),
                      std::chrono::milliseconds(1500), false};
    }
    // 能量机关保留原有 100ms 限频器，这里只做审计与校验，避免双重限频误拒。
    if (topic == "RuneActivateCommand") {
        return Policy{std::chrono::milliseconds(0), std::chrono::milliseconds(0),
                      std::chrono::milliseconds(1500), false};
    }
    if (command_class == CommandClass::Critical) {
        return Policy{std::chrono::milliseconds(300), std::chrono::milliseconds(500),
                      std::chrono::milliseconds(3000), true};
    }
    if (command_class == CommandClass::Control) {
        return Policy{std::chrono::milliseconds(0), std::chrono::milliseconds(0),
                      std::chrono::milliseconds(1500), false};
    }
    return Policy{std::chrono::milliseconds(100), std::chrono::milliseconds(150),
                  std::chrono::milliseconds(1500), true};
}

std::uint64_t CommandService::PushRecordLocked(const std::string_view topic,
                                               CommandOptions &options, const CommandStatus status,
                                               std::string detail, const std::size_t bytes,
                                               const TimePoint now) {
    CommandRecord record;
    record.id = next_record_id_++;
    record.topic = std::string(topic);
    record.label = options.label.empty() ? record.topic : options.label;
    record.command_class = options.command_class;
    record.status = status;
    record.detail = std::move(detail);
    record.bytes = bytes;
    record.protocol_command_id = options.protocol_command_id;
    record.expects_ack = options.expects_ack;
    record.created_at = now;
    record.updated_at = now;
    records_.push_back(std::move(record));
    while (records_.size() > kMaxRecords) records_.pop_front();
    return records_.back().id;
}

CommandResult CommandService::RejectLocked(CommandOptions &options, const std::string_view topic,
                                           std::string detail, const std::size_t bytes) {
    CommandResult result;
    result.status = CommandStatus::Rejected;
    result.detail = detail;
    SPDLOG_DEBUG("指令被拒绝 topic={} reason={}", topic, detail);
    if (options.track) {
        result.record_id = PushRecordLocked(topic, options, CommandStatus::Rejected,
                                            std::move(detail), bytes, clock_());
    }
    return result;
}

CommandResult CommandService::Submit(const std::string_view topic,
                                     const google::protobuf::MessageLite &message,
                                     CommandOptions options) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint now = clock_();

    if (!connected_ || !publish_) {
        const std::string detail = "CommandService 未绑定或 MQTT 未连接";
        SPDLOG_DEBUG("指令未发送 topic={} reason={}", topic, detail);
        // 未绑定/断链属于预期状态，不写审计刷屏
        options.track = false;
        return RejectLocked(options, topic, detail);
    }
    if (!connected_()) {
        SPDLOG_WARN("指令未发送 topic={}：MQTT 未连接", topic);
        return RejectLocked(options, topic, "MQTT 未连接");
    }

    const auto serialized = protocol::ValidateAndSerialize(topic, message);
    if (!serialized.has_value()) {
        const std::string detail = protocol::FormatValidationError(serialized.error());
        SPDLOG_WARN("指令被协议校验拒绝 topic={} reason={}", topic, detail);
        return RejectLocked(options, topic, detail);
    }
    if (options.command_class == CommandClass::Critical && !options.confirmed) {
        SPDLOG_WARN("关键指令未确认 topic={} label={}", topic,
                    options.label.empty() ? topic : options.label);
        return RejectLocked(options, topic, "关键指令需要二次确认", serialized->size());
    }

    const Policy policy = PolicyFor(topic, options.command_class);
    if (policy.min_interval.count() > 0) {
        const auto last = last_sent_.find(std::string(topic));
        if (last != last_sent_.end() && now < last->second + policy.min_interval) {
            return RejectLocked(options, topic, "超过该指令的频率上限", serialized->size());
        }
    }
    const std::size_t key = std::hash<std::string>{}(
            std::string(topic) + '\n' + *serialized);
    if (policy.idempotent && policy.idempotency_window.count() > 0) {
        const auto duplicate = idempotency_.find(key);
        if (duplicate != idempotency_.end() &&
            now < duplicate->second + policy.idempotency_window) {
            return RejectLocked(options, topic, "重复指令（幂等窗口内）", serialized->size());
        }
    }

    try {
        publish_(std::string(topic), *serialized);
    } catch (const std::exception &error) {
        return RejectLocked(options, topic, std::string("发布异常: ") + error.what(),
                            serialized->size());
    } catch (...) {
        return RejectLocked(options, topic, "发布异常", serialized->size());
    }

    last_sent_[std::string(topic)] = now;
    if (policy.idempotent) idempotency_[key] = now;
    if (!options.track) {
        CommandResult result;
        result.accepted = true;
        result.status = CommandStatus::Submitted;
        result.detail = "已提交";
        return result;
    }

    CommandResult result;
    result.accepted = true;
    result.status = CommandStatus::Submitted;
    result.detail = "已提交";
    result.record_id = PushRecordLocked(topic, options, CommandStatus::Submitted, "已提交",
                                        serialized->size(), now);
    SPDLOG_INFO("下发指令 topic={} bytes={} record={}", topic, serialized->size(),
                result.record_id);
    return result;
}

void CommandService::Acknowledge(const std::string_view topic,
                                 const std::uint32_t protocol_command_id, const bool success,
                                 std::string detail) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = records_.rbegin(); it != records_.rend(); ++it) {
        if (it->status != CommandStatus::Submitted || !it->expects_ack ||
            !it->protocol_command_id.has_value() ||
            *it->protocol_command_id != protocol_command_id || it->topic != topic) {
            continue;
        }
        it->status = success ? CommandStatus::Acked : CommandStatus::Failed;
        it->detail = detail.empty() ? (success ? "回执成功" : "回执失败") : std::move(detail);
        it->updated_at = clock_();
        return;
    }
}

void CommandService::Tick() {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint now = clock_();
    // 断链失效安全：链路断开后，所有仍在等回执的指令都不会再收到回执，
    // 立即标记 Failed 并记录原因；恢复连接后不会补发/续跑断链前的动作。
    const bool link_lost = connected_ && !connected_();
    for (CommandRecord &record : records_) {
        if (record.status != CommandStatus::Submitted) continue;
        if (link_lost) {
            record.status = CommandStatus::Failed;
            record.detail = "链路断开：指令未确认，已取消";
            record.updated_at = now;
            continue;
        }
        if (!record.expects_ack) continue;
        const Policy policy = PolicyFor(record.topic, record.command_class);
        if (now >= record.updated_at + policy.ack_timeout) {
            record.status = CommandStatus::Timeout;
            record.detail = "等待回执超时";
            record.updated_at = now;
        }
    }
}

std::vector<CommandRecord> CommandService::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {records_.begin(), records_.end()};
}

std::size_t CommandService::RecordCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

const char *ToString(const CommandClass command_class) {
    switch (command_class) {
        case CommandClass::Control: return "控制";
        case CommandClass::Action: return "指令";
        case CommandClass::Critical: return "关键";
    }
    return "未知";
}

const char *ToString(const CommandStatus status) {
    switch (status) {
        case CommandStatus::Rejected: return "拒绝";
        case CommandStatus::Submitted: return "已提交";
        case CommandStatus::Acked: return "已回执";
        case CommandStatus::Failed: return "回执失败";
        case CommandStatus::Timeout: return "超时";
    }
    return "未知";
}

}  // namespace RoboGo::io
