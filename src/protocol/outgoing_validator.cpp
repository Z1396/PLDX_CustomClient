// outgoing_validator.cpp：六类官方长度/数量/位宽约束的实现。
//
// 上游：CommandService::Submit 与 PublishCommand 在序列化前调用，是所有上行指令的公共门禁；
// 下游：只返回错误，不发布、不记录审计，保证“校验失败不会进入发布路径”。
// 关键约束：规则以 rule_id 稳定输出（日志与测试按它断言），actual 与 limit 必须同口径，
// 否则日志里无法直接比对；未登记规则的消息一律放行，由调用方自行保证类型正确。
#include "protocol/outgoing_validator.hpp"
#include <messages.pb.h>

#include <cstddef>
#include <cstdint>
#include <typeinfo>

namespace RoboGo::protocol {
namespace {

// 官方上限常量：注释里的 §编号对应赛事手册条款，改动前请先核对手册。
// §2.2.2，图传 0x0311
constexpr std::size_t kCustomControlMaxBytes = 60;
// §2.2.20，2.4 kbit
constexpr std::size_t kCustomByteBlockMaxBytes = 300;
// §2.2.17 / §2.2.18
constexpr std::size_t kMapClickRobotIdBytes = 7;
// 己方 1/3/4/7 + 对方 1/3/4/7
constexpr int kGlobalUnitRobotHealthCount = 8;
// 同上
constexpr int kRadarTargetCount = 8;

// 完整类型名（含 package），仅用于错误信息里保留可追溯的原始值。
std::string TypeName(const google::protobuf::MessageLite &message) {
    return std::string(message.GetTypeName());
}

// 去掉 package 前缀后的短名，用于与线上 topic 比对：
// 不同生成版本可能带或不带 package，短名比对可以避免依赖 package 命名。
std::string ShortTypeName(const google::protobuf::MessageLite &message) {
    std::string full_name(message.GetTypeName());
    const auto dot = full_name.rfind('.');
    return dot == std::string::npos ? full_name : full_name.substr(dot + 1);
}

/**
 * @brief 统一构造校验失败结果：rule_id 供日志检索与测试断言，actual/limit 必须同口径。
 * @param field 具体字段名；整条消息级错误可为空。
 * @param message 中文原因。
 * @return 永远是一个失败结果，便于各分支直接 return。
 */
std::expected<void, ValidationError> Fail(std::string_view rule_id,
                                          std::string_view topic,
                                          std::string field,
                                          std::string actual,
                                          std::string limit,
                                          std::string message) {
    return std::unexpected(ValidationError{
        std::string(rule_id), std::string(topic), std::move(field),
        std::move(actual), std::move(limit), std::move(message)});
}

/**
 * @brief 长度类规则：actual <= maximum 才通过。
 * @note 边界值本身合法（官方给的是上限），只有严格超出才拒绝。
 */
std::expected<void, ValidationError> CheckAtMost(std::string_view rule_id,
                                                 std::string_view topic,
                                                 std::string field,
                                                 std::size_t actual,
                                                 std::size_t maximum) {
    if (actual <= maximum) return {};
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                "<= " + std::to_string(maximum), "长度超过官方上限");
}

/**
 * @brief 固定长度类规则：actual 必须等于 expected（robot_id 之类定长串短一位也会被对端丢弃）。
 */
std::expected<void, ValidationError> CheckEquals(std::string_view rule_id,
                                                 std::string_view topic,
                                                 std::string field,
                                                 std::size_t actual,
                                                 std::size_t expected) {
    if (actual == expected) return {};
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                "== " + std::to_string(expected), "长度不符合官方固定值");
}

/**
 * @brief 元素数量规则：0（本帧未携带该字段）或恰好 expected 个都合法。
 * @note 允许 0 是因为这些 repeated 字段按需发送，空数组代表“本次不更新”，不算违规。
 */
std::expected<void, ValidationError> CheckZeroOrCount(std::string_view rule_id,
                                                       std::string_view topic,
                                                       std::string field,
                                                       int actual,
                                                       int expected) {
    if (actual == 0 || actual == expected) return {};
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                "0 或 " + std::to_string(expected), "元素数量不符合官方约定");
}

}  // namespace

/**
 * @brief 校验 topic 与消息类型一致性，并执行已登记的官方字段约束。
 * @param topic 线上协议名（MQTT 上行话题），要求与消息短类型名完全一致。
 * @param message 待发送的上行消息。
 * @return 通过返回空 expected；失败返回第一条命中的 ValidationError。
 * @note 未登记规则的消息直接放行：保留统一出口对测试/扩展消息的可用性，
 *       但类型不匹配仍会拒绝，防止把消息发到错误 topic 上。
 */
std::expected<void, ValidationError> ValidateOutgoing(
    const std::string_view topic, const google::protobuf::MessageLite &message) {
    // topic 是线上协议名；protobuf 全名为 package.Message 或 Message（取决于生成版本）。
    // 用描述符短名比对，避免依赖 package 命名；类型错了，后面所有长度规则都没有意义。
    const std::string expected_type(topic);
    const std::string actual_type = ShortTypeName(message);
    if (actual_type != expected_type) {
        return Fail("TYPE_MISMATCH", topic, "message", TypeName(message), std::string(topic),
                    "消息类型与 topic 不一致");
    }

    // 以下按消息类型逐条套规则；dynamic_cast 失败表示该类型没有登记约束。
    if (const auto *m = dynamic_cast<const CustomControl *>(&message)) {
        return CheckAtMost("F01-CUSTOM-CONTROL-60B", topic, "data", m->data().size(),
                           kCustomControlMaxBytes);
    }
    if (const auto *m = dynamic_cast<const CustomByteBlock *>(&message)) {
        return CheckAtMost("F01-CUSTOM-BYTE-BLOCK-300B", topic, "data", m->data().size(),
                           kCustomByteBlockMaxBytes);
    }
    if (const auto *m = dynamic_cast<const MapClickInfo *>(&message)) {
        return CheckEquals("F01-MAP-CLICK-INFO-7B", topic, "robot_id", m->robot_id().size(),
                           kMapClickRobotIdBytes);
    }
    if (const auto *m = dynamic_cast<const MapClickCmd *>(&message)) {
        return CheckEquals("F01-MAP-CLICK-CMD-7B", topic, "robot_id", m->robot_id().size(),
                           kMapClickRobotIdBytes);
    }
    // 键鼠位掩码只定义了 bit 0~15，更高位会被对端忽略甚至判为非法，这里直接拒绝。
    if (const auto *m = dynamic_cast<const KeyboardMouseControl *>(&message)) {
        if (m->keyboard_value() <= 0xFFFFu) return {};
        return Fail("F01-KEYBOARD-16BIT", topic, "keyboard_value",
                    std::to_string(m->keyboard_value()), "<= 65535",
                    "官方仅使用 bit 0~15");
    }
    if (const auto *m = dynamic_cast<const GlobalUnitStatus *>(&message)) {
        return CheckZeroOrCount("F01-GLOBAL-UNIT-8", topic, "robot_health",
                                m->robot_health_size(), kGlobalUnitRobotHealthCount);
    }
    if (const auto *m = dynamic_cast<const RadarInfoToClient *>(&message)) {
        return CheckZeroOrCount("F01-RADAR-8", topic, "robots_info",
                                m->robots_info_size(), kRadarTargetCount);
    }
    // 未登记规则的其它消息：不做字段校验，直接放行（见函数头 @note）。
    return {};
}

/**
 * @brief 把校验错误拼成单行文本，供日志与 UI 详情展示。
 * @param error 校验失败结果。
 * @return 形如 "rule=... topic=... field=... actual=... limit=... reason=..." 的字符串。
 * @note 字段顺序固定，便于 grep 与人工比对；空字段会以 "field=" 空值形式出现。
 */
std::string FormatValidationError(const ValidationError &error) {
    return "rule=" + error.rule_id + " topic=" + error.topic + " field=" + error.field +
           " actual=" + error.actual + " limit=" + error.limit + " reason=" + error.message;
}

/**
 * @brief 校验并序列化一条上行指令。
 * @param topic 线上协议名。
 * @param message 待发送消息。
 * @return 成功返回可发布的负载；失败返回 ValidationError，调用方不得再调用 publish。
 * @note 单独暴露这一步，使“校验失败不会进入发布路径”可以被单元测试直接证明。
 */
std::expected<std::string, ValidationError> ValidateAndSerialize(
    const std::string_view topic, const google::protobuf::MessageLite &message) {
    const auto validation = ValidateOutgoing(topic, message);
    if (!validation.has_value()) {
        return std::unexpected(validation.error());
    }
    std::string serialized;
    // 序列化失败属于 protobuf 内部错误（如必填字段缺失），与协议规则失败区分开 rule_id。
    if (!message.SerializeToString(&serialized)) {
        return std::unexpected(ValidationError{
            "SERIALIZE_FAILED", std::string(topic), "", "",
            "", "protobuf 序列化失败"});
    }
    return serialized;
}

}  // namespace RoboGo::protocol
