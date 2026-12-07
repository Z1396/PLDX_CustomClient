// outgoing_validator.cpp：六类官方长度/数量/位宽约束的实现。
#include "protocol/outgoing_validator.hpp"
#include <messages.pb.h>

#include <cstddef>
#include <cstdint>
#include <typeinfo>

namespace RoboGo::protocol {
namespace {

constexpr std::size_t kCustomControlMaxBytes = 60;   // §2.2.2，图传 0x0311
constexpr std::size_t kCustomByteBlockMaxBytes = 300; // §2.2.20，2.4 kbit
constexpr std::size_t kMapClickRobotIdBytes = 7;      // §2.2.17 / §2.2.18
constexpr int kGlobalUnitRobotHealthCount = 8;       // 己方 1/3/4/7 + 对方 1/3/4/7
constexpr int kRadarTargetCount = 8;                 // 同上

std::string TypeName(const google::protobuf::MessageLite &message) {
    return std::string(message.GetTypeName());
}

std::string ShortTypeName(const google::protobuf::MessageLite &message) {
    std::string full_name(message.GetTypeName());
    const auto dot = full_name.rfind('.');
    return dot == std::string::npos ? full_name : full_name.substr(dot + 1);
}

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

std::expected<void, ValidationError> CheckAtMost(std::string_view rule_id,
                                                 std::string_view topic,
                                                 std::string field,
                                                 std::size_t actual,
                                                 std::size_t maximum) {
    if (actual <= maximum) return {};
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                "<= " + std::to_string(maximum), "长度超过官方上限");
}

std::expected<void, ValidationError> CheckEquals(std::string_view rule_id,
                                                 std::string_view topic,
                                                 std::string field,
                                                 std::size_t actual,
                                                 std::size_t expected) {
    if (actual == expected) return {};
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                "== " + std::to_string(expected), "长度不符合官方固定值");
}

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

std::expected<void, ValidationError> ValidateOutgoing(
    const std::string_view topic, const google::protobuf::MessageLite &message) {
    // topic 是线上协议名；protobuf 全名为 package.Message 或 Message（取决于生成版本）。
    // 用描述符短名比对，避免依赖 package 命名。
    const std::string expected_type(topic);
    const std::string actual_type = ShortTypeName(message);
    if (actual_type != expected_type) {
        return Fail("TYPE_MISMATCH", topic, "message", TypeName(message), std::string(topic),
                    "消息类型与 topic 不一致");
    }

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
    return {};
}

std::string FormatValidationError(const ValidationError &error) {
    return "rule=" + error.rule_id + " topic=" + error.topic + " field=" + error.field +
           " actual=" + error.actual + " limit=" + error.limit + " reason=" + error.message;
}

std::expected<std::string, ValidationError> ValidateAndSerialize(
    const std::string_view topic, const google::protobuf::MessageLite &message) {
    const auto validation = ValidateOutgoing(topic, message);
    if (!validation.has_value()) {
        return std::unexpected(validation.error());
    }
    std::string serialized;
    if (!message.SerializeToString(&serialized)) {
        return std::unexpected(ValidationError{
            "SERIALIZE_FAILED", std::string(topic), "", "",
            "", "protobuf 序列化失败"});
    }
    return serialized;
}

}  // namespace RoboGo::protocol
