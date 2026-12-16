// message_codec.hpp：SDK 内部编解码接口。
//
// 该头文件位于 sdk/src，不随公共 API 安装；公开头文件不会看到 protobuf。
#pragma once

// std::unique_ptr：解码函数返回多态消息对象的独占所有权。
#include <memory>
// std::string：二进制负载、错误文本与 JSON 文本。
#include <string>
// std::string_view：不复制的 topic 与输入负载视图。
#include <string_view>

// 公共消息类型与结构体定义；本内部接口不向安装目录暴露。
#include "rm2027_sdk/messages.hpp"
// SDK 内部实现命名空间，与公开 rm2027 API 区分。
namespace rm2027::internal {

/**
 * @brief 取消息类型对应的 MQTT topic。
 * @param type 已登记的消息类型。
 * @return 指向静态字面量的 topic；未知类型返回空视图，所有权不转移。
 */
[[nodiscard]] std::string_view TopicOf(MessageType type);
/**
 * @brief 按精确匹配的 topic 反查消息类型。
 * @param topic 待查找的 topic（即 proto 消息名）。
 * @param type 命中时输出类型；未命中时保持原值。
 * @return true 表示命中，false 表示未登记。
 */
[[nodiscard]] bool TypeFromTopic(std::string_view topic, MessageType &type);
/**
 * @brief 判断消息类型是否属于九条上行控制消息。
 * @param type 待判断的类型。
 * @return true 表示允许 Client 向 Server 发送。
 */
[[nodiscard]] bool IsUpstream(MessageType type);
/**
 * @brief 判断类型是否登记在内部 topic 映射表中。
 * @param type 待判断的类型。
 * @return true 表示可用于当前编解码分派，不代表一定可上行编码。
 */
[[nodiscard]] bool IsKnownType(MessageType type);

/**
 * @brief 将上行原生消息编码为 protobuf 二进制负载。
 * @param message 多态消息，运行时类型必须与 message_type 一致。
 * @param payload 输出字符串；调用前会被清空，生命周期由调用方持有。
 * @param error 失败时输出可读原因；成功时不保证清空。
 * @return true 表示序列化成功；false 表示类型不支持或 protobuf 序列化失败。
 */
[[nodiscard]] bool EncodeMessage(const Message &message, std::string &payload, std::string &error);

/**
 * @brief 将 protobuf 二进制负载解码为具体原生消息。
 * @param type 负载对应的消息类型。
 * @param payload 输入字节视图，函数不持有其内存，返回前完成解析。
 * @param error 失败时输出原因；成功时不保证清空。
 * @return 成功时返回独占的新消息；失败或类型不支持时返回 nullptr。
 */
[[nodiscard]] std::unique_ptr<Message> DecodeMessage(MessageType type, std::string_view payload,
                                                     // 参数续行：错误文本输出。
                                                     std::string &error);

/**
 * @brief 将已解码消息的已支持字段拼成扁平 JSON 对象。
 * @param message 消息基类引用，按 message_type 向下转型。
 * @return 合法 JSON 对象文本；未支持类型返回 "{}"，不抛出协议字段缺失错误。
 */
[[nodiscard]] std::string FieldsToJson(const Message &message);

}  // namespace rm2027::internal
