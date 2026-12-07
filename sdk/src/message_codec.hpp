// message_codec.hpp：SDK 内部编解码接口。
//
// 该头文件位于 sdk/src，不随公共 API 安装；公开头文件不会看到 protobuf。
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "rm2027_sdk/messages.hpp"
namespace rm2027::internal {

// topic（= proto message 名）与 MessageType 的映射。
[[nodiscard]] std::string_view TopicOf(MessageType type);
[[nodiscard]] bool TypeFromTopic(std::string_view topic, MessageType &type);
[[nodiscard]] bool IsUpstream(MessageType type);
[[nodiscard]] bool IsKnownType(MessageType type);

// 把原生结构体序列化为 protobuf 负载。失败时 error 非空。
[[nodiscard]] bool EncodeMessage(const Message &message, std::string &payload, std::string &error);

// 按类型解析 protobuf 负载。失败返回 nullptr 并写入 error。
[[nodiscard]] std::unique_ptr<Message> DecodeMessage(MessageType type, std::string_view payload,
                                                     std::string &error);

// 把原生结构体转成字段 JSON（C ABI 使用）；不支持的 type 返回 "{}"。
[[nodiscard]] std::string FieldsToJson(const Message &message);

}  // namespace rm2027::internal
