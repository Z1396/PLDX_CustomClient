// command_service.cpp：指令预检、限频、幂等、审计与回执状态机实现。
//
// 上游：UI/面板（经 CommandActions）与 command_sender 提交离散赛事指令；
// 下游：通过 Bind 注入的 publish 回调交给 MQTT，不直接依赖 MqttClient，便于单测。
// 关键约束：所有状态（records_ / last_sent_ / idempotency_）只在持 mutex_ 时读写；
// 注意：publish_ 在持锁状态下调用，回调实现里不可再次进入 CommandService，否则自死锁。
#include "io/command_service.hpp"
#include "protocol/outgoing_validator.hpp"
#include <spdlog/spdlog.h>

#include <algorithm>
#include <functional>
#include <utility>

namespace RoboGo::io {

namespace {
// 审计环形上限：面板只展示最近指令，超出后丢最旧，保证长时间运行内存有界。
constexpr std::size_t kMaxRecords = 256;
}  // namespace

/**
 * @brief 构造服务。
 * @param clock 时间源；默认取 steady_clock，测试可注入手动推进的时钟。
 * @note 构造后处于未绑定状态，Submit 会直接拒绝，直到 Bind 成功。
 */
CommandService::CommandService(ClockFn clock) : clock_(std::move(clock)) {}

/**
 * @brief 进程默认实例。
 * @return 首次调用时构造的单例；Application 启动时 Bind、退出时 Unbind。
 * @note 函数内静态变量保证初始化线程安全（C++11 起），但 Bind/Unbind 的顺序仍由主线程负责。
 */
CommandService &CommandService::Default() {
    static CommandService service;
    return service;
}

/**
 * @brief 绑定连接状态查询与发布出口。
 * @param connected 返回当前 MQTT 是否可用；Submit/Tick 每次都会重新询问，缓存状态会误判。
 * @param publish 实际发布函数，须同步返回；异常由 Submit 捕获并转为拒绝。
 * @note 与 Unbind 一样持有 mutex_，需在主线程调用，且不要与 Submit 相互递归。
 */
void CommandService::Bind(ConnectedFn connected, PublishFn publish) {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = std::move(connected);
    publish_ = std::move(publish);
}

// 解绑：清空两个回调，之后 Submit 走“未绑定”拒绝分支；历史审计记录保留，便于排障。
void CommandService::Unbind() {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = {};
    publish_ = {};
}

// 两个回调都存在才算已绑定，缺一个都无法完成一次发布。
bool CommandService::IsBound() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<bool>(connected_) && static_cast<bool>(publish_);
}

/**
 * @brief 取某条 topic 的限频/幂等/回执超时策略。
 * @param topic 线上协议名，部分 topic 有专属规则。
 * @param command_class 指令类别，未命中专属 topic 时按类别取默认值。
 * @return Policy 值对象（间隔/幂等窗口/回执超时/是否启用幂等）。
 * @note 纯函数、不读状态，Submit 与 Tick 都调用它，保证“发送时的策略”与“超时判定”一致。
 */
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
    // 普通赛事指令：100ms 间隔 + 150ms 幂等窗口，覆盖 UI 误双击而不误伤正常操作。
    return Policy{std::chrono::milliseconds(100), std::chrono::milliseconds(150),
                  std::chrono::milliseconds(1500), true};
}

/**
 * @brief 追加一条审计记录并返回其 id。
 * @param topic 线上协议名。
 * @param options 提交选项；label 为空时回落到 topic。
 * @param status 初始状态。
 * @param detail 可读原因/说明。
 * @param bytes 序列化后字节数，未序列化时为 0。
 * @param now 记录时间，created_at 与 updated_at 都取它。
 * @return 新记录的 id（单调递增，从 1 开始）。
 * @note 必须在持 mutex_ 时调用；超过 kMaxRecords 丢最旧，因此返回的 id 仍对应当前尾部记录。
 */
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

/**
 * @brief 统一的拒绝出口：打印 DEBUG 日志，按 track 决定是否落审计。
 * @param options 提交选项；track=false 时不写记录（如未绑定/断链这类预期状态）。
 * @param topic 线上协议名。
 * @param detail 中文拒绝原因，同时写入 result.detail 与审计记录。
 * @param bytes 已序列化时的字节数，供审计展示。
 * @return accepted=false、status=Rejected 的结果；未写记录时 record_id 保持 0。
 * @note 必须在持 mutex_ 时调用（PushRecordLocked 的前提）。
 */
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

/**
 * @brief 提交一条上行指令：预检 -> 校验/序列化 -> 确认 -> 限频 -> 幂等 -> 发布 -> 记账。
 * @param topic 线上协议名，必须与消息短类型名一致。
 * @param message 待发送消息。
 * @param options 提交选项；按值接收，函数内部会就地修改 track。
 * @return accepted=true 表示已交给 publish_（不代表对端收到）；否则 status=Rejected。
 * @note 整段持 mutex_；publish_ 抛出的异常会被转成拒绝结果，不会向上传播。
 */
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
    // 这里再问一次连接状态：Bind 阶段缓存的结果可能已经过期（例如刚断线）。
    if (!connected_()) {
        SPDLOG_WARN("指令未发送 topic={}：MQTT 未连接", topic);
        return RejectLocked(options, topic, "MQTT 未连接");
    }

    // 校验与序列化一次完成：失败时不会走到 publish_，这是“门禁”语义的全部保证。
    const auto serialized = protocol::ValidateAndSerialize(topic, message);
    if (!serialized.has_value()) {
        const std::string detail = protocol::FormatValidationError(serialized.error());
        SPDLOG_WARN("指令被协议校验拒绝 topic={} reason={}", topic, detail);
        return RejectLocked(options, topic, detail);
    }
    // 危险动作（发射/确认装配）必须由 UI 显式二次确认，否则一律拒绝。
    if (options.command_class == CommandClass::Critical && !options.confirmed) {
        SPDLOG_WARN("关键指令未确认 topic={} label={}", topic,
                    options.label.empty() ? topic : options.label);
        return RejectLocked(options, topic, "关键指令需要二次确认", serialized->size());
    }

    const Policy policy = PolicyFor(topic, options.command_class);
    // 限频按 topic 维度计，与 payload 无关：同 topic 的任意指令都受同一节流。
    if (policy.min_interval.count() > 0) {
        const auto last = last_sent_.find(std::string(topic));
        if (last != last_sent_.end() && now < last->second + policy.min_interval) {
            return RejectLocked(options, topic, "超过该指令的频率上限", serialized->size());
        }
    }
    // 幂等键 = hash(topic + 换行 + 序列化负载)：内容完全相同的重复提交视为误触。
    // 换行分隔防止 "AB"+"C" 与 "A"+"BC" 这类拼接碰撞。
    const std::size_t key = std::hash<std::string>{}(
            std::string(topic) + '\n' + *serialized);
    if (policy.idempotent && policy.idempotency_window.count() > 0) {
        const auto duplicate = idempotency_.find(key);
        if (duplicate != idempotency_.end() &&
            now < duplicate->second + policy.idempotency_window) {
            return RejectLocked(options, topic, "重复指令（幂等窗口内）", serialized->size());
        }
    }

    // 发布失败可能是异常（队列满、底层错误），统一转成拒绝：UI 只需处理返回值，不必 try/catch。
    try {
        publish_(std::string(topic), *serialized);
    } catch (const std::exception &error) {
        return RejectLocked(options, topic, std::string("发布异常: ") + error.what(),
                            serialized->size());
    } catch (...) {
        return RejectLocked(options, topic, "发布异常", serialized->size());
    }

    // 只有确实发布成功才更新时间戳：被拒绝的尝试不应占用下一次的限频/幂等配额。
    last_sent_[std::string(topic)] = now;
    if (policy.idempotent) idempotency_[key] = now;
    // 不写审计的快路径：仍返回成功状态，只是没有 record_id。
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

/**
 * @brief 把一条协议回执关联到等待中的审计记录。
 * @param topic 回执所属 topic，必须与提交时一致。
 * @param protocol_command_id 协议层 command_id，对应 CommandOptions::protocol_command_id。
 * @param success true 标 Acked，false 标 Failed。
 * @param detail 可选说明；为空时按成功/失败填默认文案。
 * @note 从尾部反向扫描取最近一条匹配记录；找不到匹配（重复回执、记录已被环形淘汰）时静默返回。
 */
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

// 主循环/UI 每帧调用一次，把 Submitted 记录推进到终态。
// 只处理 Submitted：Acked/Failed/Timeout 是终态，不会被重复改写。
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

/**
 * @brief 拷出一份审计记录，供面板渲染。
 * @return 记录副本；调用方可在锁外安全使用。
 * @note 按时间正序（旧 -> 新）；数量不超过 kMaxRecords。
 */
std::vector<CommandRecord> CommandService::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {records_.begin(), records_.end()};
}

// 当前审计记录条数（上限 kMaxRecords），供面板显示统计。
std::size_t CommandService::RecordCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

// 指令类别 -> 中文短名；未知值返回 "未知"，保证日志不出现空串。
const char *ToString(const CommandClass command_class) {
    switch (command_class) {
        case CommandClass::Control: return "控制";
        case CommandClass::Action: return "指令";
        case CommandClass::Critical: return "关键";
    }
    return "未知";
}

// 指令状态 -> 中文短名，与审计面板的列文案保持一致。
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
