// outgoing_validator.hpp：上行指令发送前的官方协议约束校验。
// protobuf 只能描述字段类型，无法表达字节长度、数组元素个数和位宽；
// 本模块集中处理这些规则，不依赖 MQTT、UI 或全局 State，便于单元测试与复用。
#pragma once

#include <expected>
#include <string>
#include <string_view>

#include <google/protobuf/message_lite.h>

namespace RoboGo::protocol {

// 校验失败原因：rule_id 用于日志/测试追踪，actual 与 limit 使用同一度量口径。
struct ValidationError {
    // 稳定的规则标识，供日志检索和单元测试精确断言。
    std::string rule_id;
    // 本次发送使用的 MQTT/protocol topic 名。
    std::string topic;
    // 违规字段名；消息级或序列化错误时为空。
    std::string field;
    // 实际值文本，必须与 limit 使用相同度量口径。
    std::string actual;
    // 合法边界文本，例如 "<= 60"、"== 7" 或 "0 或 8"。
    std::string limit;
    // 面向日志和 UI 的中文失败原因。
    std::string message;
};

// 校验 topic 与消息类型，并执行官方字段约束。
// 未知 topic 不在此拒绝：现有调用方可能通过统一出口发送测试或扩展消息；
// 只有已登记的规则会被执行。消息类型与 topic 不一致时拒绝，防止误发。
[[nodiscard]] std::expected<void, ValidationError> ValidateOutgoing(
    // 参数续行：topic 与消息对象。
    std::string_view topic, const google::protobuf::MessageLite &message);

// 便于日志输出的单行错误文本。
[[nodiscard]] std::string FormatValidationError(const ValidationError &error);

// 校验并序列化。成功返回负载；失败返回 ValidationError（此时不应调用 MQTT publish）。
// 单独暴露这一步，使「校验失败不会进入发布路径」可以被单元测试直接证明。
[[nodiscard]] std::expected<std::string, ValidationError> ValidateAndSerialize(
    // 参数续行：topic 与消息对象。
    std::string_view topic, const google::protobuf::MessageLite &message);

}  // namespace RoboGo::protocol
