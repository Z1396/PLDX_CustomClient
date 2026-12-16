// command_sender.hpp：上行离散指令的构造、选项填充与统一发布入口。
//
// 职责：把面板参数转换为具体 protobuf 消息，补齐 CommandService 所需的类别、
//       审计标签、回执关联和二次确认信息；未绑定服务时回退到直接发布。
// 上游：CommandActions 与各 UI 面板；下游：CommandService 或 PublishCommand，
//       最终由 MqttClient 发布到对应 topic。
// 线程模型：发送函数本身无可变共享状态；RuneActivateRateLimiter 由调用方持有，
//       默认能量机关限频器约定只在 UI 主线程访问，测试可注入独立实例和时间。
// 不变量：只有成功提交到发布出口才标记能量机关限频时间；PublishCommand 的 true
//       只表示校验、序列化和 publish() 调用成功，不表示对端已收到或执行。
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
/**
 * @brief 能量机关激活指令的独立限频器。
 * @note 只保存最近一次成功提交的稳态时间；不负责连接检查、序列化或发布。
 *       单实例不做内部加锁，默认实例按 UI 主线程独占约定使用。
 */
class RuneActivateRateLimiter {
    // 公开时钟别名、到期查询、配额占用、标记发送和剩余时间接口。
public:
    // 限频使用单调时钟，避免系统时间回拨改变冷却窗口。
    using Clock = std::chrono::steady_clock;
    // 可注入的时间点类型，便于测试精确推进时钟。
    using TimePoint = Clock::time_point;

    /**
     * @brief 判断现在是否允许再次提交。
     * @param now 当前时间。
     * @return 从未发送或距上次成功提交已满 100ms 时为 true。
     */
    [[nodiscard]] bool IsDue(TimePoint now) const noexcept {
        // 无历史记录时立即可发；否则当前时间必须到达下次允许时间。
        return !last_sent_.has_value() || now >= *last_sent_ + kRuneActivateMinInterval;
    }

    /**
     * @brief 逻辑上的“检查并占用”：到期时同时记录本次发送时间。
     * @param now 本次发送时间。
     * @return true=已占用配额；false=仍在冷却，状态不变。
     */
    [[nodiscard]] bool TryAcquire(TimePoint now) noexcept {
        // 未到期则不更新 last_sent_，调用方不得继续发送。
        if (!IsDue(now)) return false;
        // 到期后记录时间，消耗本次配额。
        MarkSent(now);
        // 返回已成功占用。
        return true;
    }

    /**
     * @brief 显式把某次成功提交记为限频起点。
     * @param now 提交时间；允许测试或外部发送入口注入。
     */
    void MarkSent(TimePoint now) noexcept {
        // optional 首次赋值后即建立冷却基线，后续赋值移动窗口。
        last_sent_ = now;
    }

    /**
     * @brief 查询距离下次允许提交还剩多少时间。
     * @param now 当前时间。
     * @return 非负毫秒数，向上取整；从未发送或窗口已过时为 0。
     */
    [[nodiscard]] std::chrono::milliseconds Remaining(TimePoint now) const noexcept {
        // 没有发送历史就没有冷却。
        if (!last_sent_.has_value()) return std::chrono::milliseconds(0);
        // 下次允许时间 = 上次成功提交时间 + 协议最小间隔。
        const TimePoint next_allowed = *last_sent_ + kRuneActivateMinInterval;
        // 已到达或超过允许时间，剩余为 0。
        if (now >= next_allowed) return std::chrono::milliseconds(0);
        // 向上取整避免 UI 显示 0ms 却仍被 IsDue 拒绝。
        return std::chrono::ceil<std::chrono::milliseconds>(next_allowed - now);
    }

    // 私有冷却状态。
private:
    // 最近一次成功提交时间；nullopt 表示尚未建立冷却基线。
    std::optional<TimePoint> last_sent_;
};

/**
 * @brief 判断 MQTT 状态是否满足能量机关发送条件。
 * @param connection_state 调用方当场读取的连接状态。
 * @return 仅 Connected 为 true；连接中、订阅中、断开均为 false。
 */
[[nodiscard]] inline bool IsRuneActivateLinkReady(
    // 函数参数续行：MQTT 连接状态。
    MqttClient::ConnectionState connection_state) noexcept {
    // 不把中间状态视为就绪，避免指令在订阅完成前被底层丢弃。
    return connection_state == MqttClient::ConnectionState::Connected;
}

/**
 * @brief 构造唯一的能量机关激活消息。
 * @return activate 已填为协议固定开启值的 protobuf 对象。
 */
[[nodiscard]] inline RuneActivateCommand MakeRuneActivateCommand() {
    // 使用默认构造的空消息，避免携带未设置字段。
    RuneActivateCommand command;
    // 协议固定：1=开启。
    command.set_activate(1);
    // 返回消息值，由统一发布路径序列化。
    return command;
}

/**
 * @brief 能量机关激活提交结果，供动作门面映射为 UI 状态。
 * @note 只有 Queued 消耗限频配额；其余结果均表示本次未交给发布出口。
 */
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

/**
 * @brief 统一序列化、协议校验并发布一条指令的前置声明。
 * @tparam Message protobuf 消息类型。
 * @tparam MqttClientT MQTT 客户端或测试替身类型。
 * @param mqtt_client 发布出口；topic 线上话题名；message 待发送消息。
 * @param log_info 是否记录成功 INFO 摘要，默认开启。
 * @return true=校验、序列化和 publish 调用成功；false=校验或序列化失败。
 */
template<typename Message, typename MqttClientT = MqttClient>
// 函数参数续行：消息对象与日志开关。
bool PublishCommand(MqttClientT &mqtt_client, const char *topic, const Message &message,
                    // 参数续行：是否记录信息日志。
                    bool log_info = true);

/**
 * @brief 能量机关唯一发送入口：连接检查、限频、构造消息并提交发布。
 * @tparam MqttClientT MQTT 客户端或提供 get_connection_state/publish 的测试替身。
 * @param mqtt_client MQTT 客户端；limiter 为调用方持有的限频器。
 * @param now 本次发送时间，默认取 steady_clock::now，可由测试注入。
 * @return Queued、NotConnected、RateLimited 或 PublishFailed。
 * @note 只有成功提交才调用 limiter.MarkSent；CommandService 已绑定时优先走服务。
 */
// 能量机关唯一发送入口：先检查真实连接状态和 10Hz 窗口，再走统一 PublishCommand。
// now 可由测试注入；默认读取 steady_clock，UI 不需要自行计算间隔。
template<typename MqttClientT>
// 参数续行：模板客户端与限频器。
inline RuneActivateSendResult SendRuneActivateCommand(
    // 参数续行：限频器与当前时间。
    MqttClientT &mqtt_client, RuneActivateRateLimiter &limiter,
    // 参数续行：当前时间点默认值。
    RuneActivateRateLimiter::TimePoint now = RuneActivateRateLimiter::Clock::now()) {
    // 发送前实时检查连接状态，未就绪时不构造发布、不消耗限频配额。
    if (!IsRuneActivateLinkReady(mqtt_client.get_connection_state())) {
        // 记录可操作的告警：需要等待连接与订阅完成。
        SPDLOG_WARN("能量机关激活指令未发送：MQTT 未连接或订阅未就绪");
        // 返回未连接，供 UI 更新按钮状态。
        return RuneActivateSendResult::NotConnected;
    }
    // 连接就绪后再检查 10Hz 冷却；限频拒绝同样不更新上次发送时间。
    if (!limiter.IsDue(now)) return RuneActivateSendResult::RateLimited;

    // 服务已绑定时优先走统一审计、校验和发布回调。
    if (CommandService::Default().IsBound()) {
        // 能量机关属于普通动作，其独立限频已在本函数完成。
        CommandOptions options;
        // 选择 Action 策略，避免触发 Critical 的额外确认要求。
        options.command_class = CommandClass::Action;
        // 审计面板使用协议消息名作为可读标签。
        options.label = "RuneActivateCommand";
        // 提交即时构造的激活消息；服务内部还会执行协议校验。
        const auto result = CommandService::Default().Submit(
                // 参数续行：topic 名与指令选项。
                "RuneActivateCommand", MakeRuneActivateCommand(), options);
        // 任一门禁或发布回调失败都映射为发布失败，并且不标记限频。
        if (!result.accepted) return RuneActivateSendResult::PublishFailed;
    // 未绑定 CommandService 时进入直接发布回退分支。
    } else if (!PublishCommand(mqtt_client, "RuneActivateCommand", MakeRuneActivateCommand())) {
        // 未绑定 CommandService 时回退到直接发布；失败则不进入成功分支。
        return RuneActivateSendResult::PublishFailed;
    }
    // 只有服务接受或直接发布成功才建立本次冷却基线。
    limiter.MarkSent(now);
    // 已交给发布出口；不代表裁判系统已执行。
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
                    // 参数续行：是否记录日志。
                    const bool log_info) {
    // 先按 topic 对应规则校验并序列化，expected 同时承载 payload 或结构化错误。
    const auto result = RoboGo::protocol::ValidateAndSerialize(topic, message);
    // 无值表示 topic/消息不匹配或字段约束失败。
    if (!result.has_value()) {
        // 输出字段级拒绝原因，便于定位面板参数或协议版本不一致。
        SPDLOG_ERROR("指令被协议校验拒绝，未发布：{}",
                     // 参数续行：格式化校验错误文本。
                     RoboGo::protocol::FormatValidationError(result.error()));
        // 告知调用方未发布；此处不消耗调用方的成功配额。
        return false;
    }
    // 只有校验与序列化都成功才会到达 publish()；失败路径不会触碰 MQTT。
    mqtt_client.publish(topic, *result);
    // 默认记录成功提交的 topic 与序列化字节数，高频调用方可关闭该日志。
    if (log_info) {
        // 仅在允许 INFO 摘要时记录 topic 和序列化后的字节数。
        SPDLOG_INFO("下发指令 topic={} bytes={}", topic, result->size());
    }
    // 表示已完成同步发布调用，不表示对端收到或执行。
    return true;
}

/**
 * @brief 优先提交到 CommandService，未绑定时回退到直接发布。
 * @tparam Message protobuf 消息类型。
 * @param mqtt_client 未绑定服务时使用的 MQTT 客户端。
 * @param topic 线上话题名；message 为待发送消息；options 为服务审计/策略选项。
 * @return true=服务接受或直接发布调用成功；false=预检、校验或发布失败。
 */
// 离散赛事指令：优先走 CommandService（审计/限频/回执）；未绑定服务时回退到
// 原有 PublishCommand 快路径，保证单元测试与独立调用方行为不突变。
template<typename Message>
// 函数参数续行：topic 与消息对象。
inline bool SubmitOrPublish(MqttClient &mqtt_client, const char *topic, const Message &message,
                            // 参数续行：指令选项。
                            const CommandOptions &options) {
    // 已绑定审计服务时，所有预检、限频和发布结果以 Submit 为准。
    if (CommandService::Default().IsBound()) {
        // 只把 accepted 暴露给旧发送接口；详细拒绝原因保留在 CommandResult 中。
        return CommandService::Default().Submit(topic, message, options).accepted;
    }
    // 独立测试或服务未启动时使用无审计的直接发布快路径。
    return PublishCommand(mqtt_client, topic, message);
}

/**
 * @brief 通用指令（CommonCommand）：cmd_type 区分回血 / 复活 / 弹药兑换等，param 为附带参数（如发弹量）。，目标话题 CommonCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendCommonCommand(MqttClient &mqtt_client, uint32_t cmd_type, uint32_t param = 0) {
    // 默认构造通用赛事指令，未设置的 protobuf 字段保持默认值。
    CommonCommand command;
    // 写入具体动作/指令类型编号；取值含义需作者对照当前协议确认。
    command.set_cmd_type(cmd_type);
    // 写入该动作的附带参数；不同 cmd_type 下参数含义需作者确认。
    command.set_param(param);
    // 动作类型由 cmd_type 区分（兑换 / 回血 / 复活等），param 只是该动作的附带参数（如发弹量）。
    // 按普通动作提交，复用服务的限频、幂等和审计策略。
    CommandOptions options;
    // 普通赛事指令不需要 Critical 的二次确认门禁。
    options.command_class = CommandClass::Action;
    // 审计记录使用固定协议标签，而不是动态拼接参数。
    options.label = "CommonCommand";
    // 旧接口不返回提交结果；失败原因由 CommandService 日志/审计记录保留。
    (void)SubmitOrPublish(mqtt_client, "CommonCommand", command, options);
}

/**
 * @brief 哨兵控制指令（SentryCtrlCommand）：1 补弹 / 3 远程补弹 / 4 远程回血 / 5 确认复活 / 6 金币复活 / 7-12 切换姿态。，目标话题 SentryCtrlCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendSentryCtrlCommand(MqttClient &mqtt_client, uint32_t command_id) {
    // 构造哨兵控制消息。
    SentryCtrlCommand command;
    // 写入哨兵指令编号，同时作为后续回执匹配键。
    command.set_command_id(command_id);
    // 填充普通动作的提交选项。
    CommandOptions options;
    // 哨兵控制按普通动作限频和审计，不强制 UI 二次确认。
    options.command_class = CommandClass::Action;
    // 指定审计面板中的指令名称。
    options.label = "SentryCtrlCommand";
    // 哨兵指令需要等待协议回执，超时后由 CommandService 标记。
    options.expects_ack = true;
    // 保存协议 command_id，Acknowledge 用它关联最近一条 Submitted 记录。
    options.protocol_command_id = command_id;
    // 提交或直接发布；返回值被旧 void 接口有意忽略。
    (void)SubmitOrPublish(mqtt_client, "SentryCtrlCommand", command, options);
}

/**
 * @brief 飞镖指令（DartCommand）：目标编号、闸门开关、是否确认发射。，目标话题 DartCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendDartCommand(MqttClient &mqtt_client, uint32_t target_id, bool open, bool launch_confirm) {
    // 构造飞镖控制/发射消息。
    DartCommand command;
    // 写入目标编号；有效范围由协议校验器检查。
    command.set_target_id(target_id);
    // 写入闸门或开关意图，具体电平/布尔语义需作者对照协议确认。
    command.set_open(open);
    // 原样写入发射确认标志，不能由本层自动补为 true。
    command.set_launch_confirm(launch_confirm);
    // 飞镖指令只带目标与发射意图；闸门状态由 DartSelectTargetStatusSync 下行同步。
    // 根据是否为发射确认选择审计标签。
    CommandOptions options;
    // 发射动作单独标记，便于在审计记录中区分普通闸门操作。
    options.label = launch_confirm ? "DartCommand(launch)" : "DartCommand";
    // 只有已确认的发射按 Critical 处理；其他飞镖操作仍是普通动作。
    options.command_class = launch_confirm ? CommandClass::Critical : CommandClass::Action;
    // 发射入口已在 UI 二次确认
    // confirmed 与 launch_confirm 同源，供 CommandService 的 Critical 门禁检查。
    options.confirmed = launch_confirm;
    // 统一提交；失败不在此重复弹窗，由上层审计/结果查询处理。
    (void)SubmitOrPublish(mqtt_client, "DartCommand", command, options);
}

/**
 * @brief 装配指令（AssemblyCommand）：difficulty 难度，operation 0 开始兑换 / 1 确认装配 / 2 取消装配。，目标话题 AssemblyCommand
 * @param mqtt_client MQTT 客户端，最终由 publish() 投递。
 * @note 统一走 PublishCommand：序列化失败只记 ERROR 并返回 false，不会误发空包。
 * @note publish() 内部还会再判一次 connection_state，订阅完成前的指令会被静默丢弃。
 */
inline void SendAssemblyCommand(MqttClient &mqtt_client, uint32_t difficulty, uint32_t operation) {
    // 构造装配指令消息。
    AssemblyCommand command;
    // 写入难度参数；合法枚举/范围由 outgoing_validator 校验。
    command.set_difficulty(difficulty);
    // 写入操作类型；现有注释称 0=开始兑换、1=确认装配、2=取消，具体以协议为准。
    command.set_operation(operation);
    // 准备审计与安全策略选项。
    CommandOptions options;
    // 仅 operation==1 的确认操作使用特殊标签。
    options.label = operation == 1 ? "AssemblyCommand(confirm)" : "AssemblyCommand";
    // 确认装配属于不可逆关键动作；开始/取消仍按普通指令限频。
    options.command_class = operation == 1 ? CommandClass::Critical : CommandClass::Action;
    // 确认装配的调用即视为已经确认；其余操作不经过 Critical 门禁。
    options.confirmed = operation == 1;
    // 提交到统一服务或直接发布，忽略旧接口的布尔返回值。
    (void)SubmitOrPublish(mqtt_client, "AssemblyCommand", command, options);
}

/**
 * @brief 发送地图点击指令。
 * @param mqtt_client MQTT 客户端；command 为已填写的地图点击消息。
 * @return 是否通过限频、校验并交给发布出口。
 * @note MapClickCmd 的 3 秒专属策略由 CommandService::PolicyFor 提供。
 */
// 地图点击：协议限制 3s 一次，由 CommandService 的 MapClickCmd 策略统一限频。
inline bool SendMapClickCommand(MqttClient &mqtt_client, const MapClickCmd &command) {
    // 地图点击按普通动作处理；专属 3 秒策略由 CommandService::PolicyFor 提供。
    CommandOptions options;
    // 使用 Action 类别，具体 topic 策略优先于类别默认值。
    options.command_class = CommandClass::Action;
    // 固定审计标签，便于筛选地图点击记录。
    options.label = "MapClickCmd";
    // 返回是否通过限频、校验并交给发布出口。
    return SubmitOrPublish(mqtt_client, "MapClickCmd", command, options);
}

/**
 * @brief 发送机器人性能体系选择指令。
 * @param mqtt_client MQTT 客户端。
 * @param command 调用方已填好的性能选择消息；本函数不修改其字段。
 * @note 统一进入 CommandService 审计；未绑定服务时回退到直接发布。
 */
// 性能体系选择：赛前/重选时下发，统一进入指令审计。
inline void SendRobotPerformanceSelectionCommand(MqttClient &mqtt_client,
                                                 // 函数参数续行：性能选择指令。
                                                 const RobotPerformanceSelectionCommand &command) {
    // 性能体系选择按普通赛事动作审计和限频。
    CommandOptions options;
    // 选择 Action 默认策略，不要求 Critical 二次确认。
    options.command_class = CommandClass::Action;
    // 标签与协议 topic 保持一致，便于关联日志。
    options.label = "RobotPerformanceSelectionCommand";
    // 原样提交调用方已填好的消息，本函数不修改任何性能选项。
    (void)SubmitOrPublish(mqtt_client, "RobotPerformanceSelectionCommand", command, options);
}

}  // namespace RoboGo::io



