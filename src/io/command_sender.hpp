// 下行指令统一出口：序列化、发布、日志只在这里实现一次。
// 各面板不再各写一套 Publish 模板 / Send 封装，新增一种指令只需在这里加一个构造器。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]

#include <chrono>
#include <optional>

#include "io/command_service.hpp"
#include "io/mqtt_client.hpp"
#include "protocol/outgoing_validator.hpp"
namespace RoboGo::io {

// 能量机关为触发式指令，协议上限 10Hz；界面只允许逐次确认，不做自动循环。
inline constexpr auto kRuneActivateMinInterval = std::chrono::milliseconds(100);

// 可注入 steady_clock 时间点的独立限频器。只有成功交给发布出口后才应 MarkSent；
// 未连接、校验失败等未发布尝试不会占用下一次发送配额。
class RuneActivateRateLimiter {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    [[nodiscard]] bool IsDue(TimePoint now) const noexcept {
        return !last_sent_.has_value() || now >= *last_sent_ + kRuneActivateMinInterval;
    }

    [[nodiscard]] bool TryAcquire(TimePoint now) noexcept {
        if (!IsDue(now)) return false;
        MarkSent(now);
        return true;
    }

    void MarkSent(TimePoint now) noexcept {
        last_sent_ = now;
    }

    [[nodiscard]] std::chrono::milliseconds Remaining(TimePoint now) const noexcept {
        if (!last_sent_.has_value()) return std::chrono::milliseconds(0);
        const TimePoint next_allowed = *last_sent_ + kRuneActivateMinInterval;
        if (now >= next_allowed) return std::chrono::milliseconds(0);
        return std::chrono::ceil<std::chrono::milliseconds>(next_allowed - now);
    }

private:
    std::optional<TimePoint> last_sent_;
};

[[nodiscard]] inline bool IsRuneActivateLinkReady(
    MqttClient::ConnectionState connection_state) noexcept {
    return connection_state == MqttClient::ConnectionState::Connected;
}

[[nodiscard]] inline RuneActivateCommand MakeRuneActivateCommand() {
    RuneActivateCommand command;
    // 协议固定：1=开启。
    command.set_activate(1);
    return command;
}

enum class RuneActivateSendResult {
    // 已通过 PublishCommand 交给 MQTT 异步发布，不代表裁判系统已回执。
    Queued,
    // 未连接/未完成订阅，未序列化发布。
    NotConnected,
    // 距上次成功提交不足 100ms，未发布。
    RateLimited,
    // 协议校验、序列化失败，未发布。
    PublishFailed,
};

template<typename Message, typename MqttClientT = MqttClient>
bool PublishCommand(MqttClientT &mqtt_client, const char *topic, const Message &message,
                    bool log_info = true);

// 能量机关唯一发送入口：先检查真实连接状态和 10Hz 窗口，再走统一 PublishCommand。
// now 可由测试注入；默认读取 steady_clock，UI 不需要自行计算间隔。
template<typename MqttClientT>
inline RuneActivateSendResult SendRuneActivateCommand(
    MqttClientT &mqtt_client, RuneActivateRateLimiter &limiter,
    RuneActivateRateLimiter::TimePoint now = RuneActivateRateLimiter::Clock::now()) {
    if (!IsRuneActivateLinkReady(mqtt_client.get_connection_state())) {
        SPDLOG_WARN("能量机关激活指令未发送：MQTT 未连接或订阅未就绪");
        return RuneActivateSendResult::NotConnected;
    }
    if (!limiter.IsDue(now)) return RuneActivateSendResult::RateLimited;

    if (CommandService::Default().IsBound()) {
        CommandOptions options;
        options.command_class = CommandClass::Action;
        options.label = "RuneActivateCommand";
        const auto result = CommandService::Default().Submit(
                "RuneActivateCommand", MakeRuneActivateCommand(), options);
        if (!result.accepted) return RuneActivateSendResult::PublishFailed;
    } else if (!PublishCommand(mqtt_client, "RuneActivateCommand", MakeRuneActivateCommand())) {
        return RuneActivateSendResult::PublishFailed;
    }
    limiter.MarkSent(now);
    return RuneActivateSendResult::Queued;
}


// 统一的指令发布：序列化成功才发布，并打一条 INFO 摘要（话题 + 字节数）。
// 返回值只代表"序列化成功并已交给 publish()"，**不代表对端收到**——未连接时 publish() 内部会
// 静默丢弃，这里照样返回 true。要判断链路是否通，请看 MqttClient 的连接状态，别看这个返回值。
template<typename Message, typename MqttClientT>
/**
 * @brief 序列化并发布一条上行 protobuf 指令，是全项目指令发布的唯一出口
 * @param mqtt_client MQTT 客户端；模板化仅为允许测试提供同 publish 接口的替身。
 * @param topic 上行话题名。
 * @param message 已填好字段的 protobuf 消息。
 * @note 序列化失败只打 ERROR 并返回 false；成功则打一条 INFO 摘要（话题 + 字节数）。
 * @note 各面板不再各写一套 Publish/Send 封装，新增指令只需在本文件加一个构造器。
 */
bool PublishCommand(MqttClientT &mqtt_client, const char *topic, const Message &message,
                    const bool log_info) {
    const auto result = RoboGo::protocol::ValidateAndSerialize(topic, message);
    if (!result.has_value()) {
        SPDLOG_ERROR("指令被协议校验拒绝，未发布：{}",
                     RoboGo::protocol::FormatValidationError(result.error()));
        return false;
    }
    // 只有校验与序列化都成功才会到达 publish()；失败路径不会触碰 MQTT。
    mqtt_client.publish(topic, *result);
    if (log_info) {
        SPDLOG_INFO("下发指令 topic={} bytes={}", topic, result->size());
    }
    return true;
}

// 离散赛事指令：优先走 CommandService（审计/限频/回执）；未绑定服务时回退到
// 原有 PublishCommand 快路径，保证单元测试与独立调用方行为不突变。
template<typename Message>
inline bool SubmitOrPublish(MqttClient &mqtt_client, const char *topic, const Message &message,
                            const CommandOptions &options) {
    if (CommandService::Default().IsBound()) {
        return CommandService::Default().Submit(topic, message, options).accepted;
    }
    return PublishCommand(mqtt_client, topic, message);
}

/**
 * @brief 通用指令（CommonCommand）：cmd_type 区分回血 / 复活 / 弹药兑换等，param 为附带参数（如发弹量）。，目标话题 CommonCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendCommonCommand(MqttClient &mqtt_client, uint32_t cmd_type, uint32_t param = 0) {
    CommonCommand command;
    command.set_cmd_type(cmd_type);
    command.set_param(param);
    // 动作类型由 cmd_type 区分（兑换 / 回血 / 复活等），param 只是该动作的附带参数（如发弹量）。
    CommandOptions options;
    options.command_class = CommandClass::Action;
    options.label = "CommonCommand";
    (void)SubmitOrPublish(mqtt_client, "CommonCommand", command, options);
}

/**
 * @brief 哨兵控制指令（SentryCtrlCommand）：1 补弹 / 3 远程补弹 / 4 远程回血 / 5 确认复活 / 6 金币复活 / 7-12 切换姿态。，目标话题 SentryCtrlCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendSentryCtrlCommand(MqttClient &mqtt_client, uint32_t command_id) {
    SentryCtrlCommand command;
    command.set_command_id(command_id);
    CommandOptions options;
    options.command_class = CommandClass::Action;
    options.label = "SentryCtrlCommand";
    options.expects_ack = true;
    options.protocol_command_id = command_id;
    (void)SubmitOrPublish(mqtt_client, "SentryCtrlCommand", command, options);
}

/**
 * @brief 飞镖指令（DartCommand）：目标编号、闸门开关、是否确认发射。，目标话题 DartCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendDartCommand(MqttClient &mqtt_client, uint32_t target_id, bool open, bool launch_confirm) {
    DartCommand command;
    command.set_target_id(target_id);
    command.set_open(open);
    command.set_launch_confirm(launch_confirm);
    // 飞镖指令只带目标与发射意图；闸门状态由 DartSelectTargetStatusSync 下行同步。
    CommandOptions options;
    options.label = launch_confirm ? "DartCommand(launch)" : "DartCommand";
    options.command_class = launch_confirm ? CommandClass::Critical : CommandClass::Action;
    // 发射入口已在 UI 二次确认
    options.confirmed = launch_confirm;
    (void)SubmitOrPublish(mqtt_client, "DartCommand", command, options);
}

/**
 * @brief 装配指令（AssemblyCommand）：difficulty 难度，operation 0 开始兑换 / 1 确认装配 / 2 取消装配。，目标话题 AssemblyCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendAssemblyCommand(MqttClient &mqtt_client, uint32_t difficulty, uint32_t operation) {
    AssemblyCommand command;
    command.set_difficulty(difficulty);
    command.set_operation(operation);
    CommandOptions options;
    options.label = operation == 1 ? "AssemblyCommand(confirm)" : "AssemblyCommand";
    // 确认装配属于不可逆关键动作；开始/取消仍按普通指令限频。
    options.command_class = operation == 1 ? CommandClass::Critical : CommandClass::Action;
    options.confirmed = operation == 1;
    (void)SubmitOrPublish(mqtt_client, "AssemblyCommand", command, options);
}

// 地图点击：协议限制 3s 一次，由 CommandService 的 MapClickCmd 策略统一限频。
inline bool SendMapClickCommand(MqttClient &mqtt_client, const MapClickCmd &command) {
    CommandOptions options;
    options.command_class = CommandClass::Action;
    options.label = "MapClickCmd";
    return SubmitOrPublish(mqtt_client, "MapClickCmd", command, options);
}

// 性能体系选择：赛前/重选时下发，统一进入指令审计。
inline void SendRobotPerformanceSelectionCommand(MqttClient &mqtt_client,
                                                 const RobotPerformanceSelectionCommand &command) {
    CommandOptions options;
    options.command_class = CommandClass::Action;
    options.label = "RobotPerformanceSelectionCommand";
    (void)SubmitOrPublish(mqtt_client, "RobotPerformanceSelectionCommand", command, options);
}

}  // namespace RoboGo::io



