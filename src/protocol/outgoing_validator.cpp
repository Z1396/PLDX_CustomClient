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

// 上行校验器所属协议命名空间。
namespace RoboGo::protocol {
// 匿名命名空间：常量、类型名工具和规则辅助函数不对外暴露。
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

/**
 * @brief 取得消息的完整 protobuf 类型名，仅用于错误诊断。
 * @param message 任意 protobuf 消息。
 * @return 含 package（若生成代码提供）的类型名字符串。
 */
std::string TypeName(const google::protobuf::MessageLite &message) {
    // GetTypeName 返回 string_view 风格的只读名称；复制为 std::string 以便装入错误对象。
    return std::string(message.GetTypeName());
}

/**
 * @brief 取得去掉 package 前缀的 protobuf 短类型名。
 * @param message 任意 protobuf 消息。
 * @return 最后一个点之后的类型名；没有点时返回完整名称。
 * @note 用于与线上 topic 精确比对，避免不同生成版本的 package 差异造成误判。
 */
std::string ShortTypeName(const google::protobuf::MessageLite &message) {
    // 先取得完整类型名，兼容生成代码返回带 package 名称的情况。
    std::string full_name(message.GetTypeName());
    // 从右侧查找最后一个点，点后才是 message 的短名。
    const auto dot = full_name.rfind('.');
    // 无点说明本来就是短名；有点则截取点之后的子串。
    return dot == std::string::npos ? full_name : full_name.substr(dot + 1);
}

/**
 * @brief 统一构造校验失败结果：rule_id 供日志检索与测试断言，actual/limit 必须同口径。
 * @param field 具体字段名；整条消息级错误可为空。
 * @param message 中文原因。
 * @return 永远是一个失败结果，便于各分支直接 return。
 */
std::expected<void, ValidationError> Fail(std::string_view rule_id,
                                          // topic 是失败诊断中的线上话题名。
                                          std::string_view topic,
                                          // field 为出错字段，按值接收以便移入错误对象。
                                          std::string field,
                                          // actual 是实际长度、数量或位宽的文本形式。
                                          std::string actual,
                                          // limit 是同一口径下的合法边界文本。
                                          std::string limit,
                                          // message 是供日志和 UI 展示的中文原因。
                                          std::string message) {
    // unexpected 明确把本次结果标记为失败，并聚合所有诊断字段。
    return std::unexpected(ValidationError{
        // rule_id 与 topic 从 string_view 转为拥有所有权的字符串。
        std::string(rule_id), std::string(topic), std::move(field),
        // 其余字符串参数直接移动，避免重复复制诊断内容。
        std::move(actual), std::move(limit), std::move(message)});
}

/**
 * @brief 长度类规则：actual <= maximum 才通过。
 * @note 边界值本身合法（官方给的是上限），只有严格超出才拒绝。
 */
std::expected<void, ValidationError> CheckAtMost(std::string_view rule_id,
                                                 // topic 用于定位违规消息的线上名称。
                                                 std::string_view topic,
                                                 // field 指向被检查的 bytes/string 字段。
                                                 std::string field,
                                                 // actual 为实际字节数。
                                                 std::size_t actual,
                                                 // maximum 为协议允许的最大字节数。
                                                 std::size_t maximum) {
    // 上限值本身合法，只有 actual 严格大于 maximum 才构造错误。
    if (actual <= maximum) return {};
    // 失败时把实际值和 "<= 上限" 转成可直接比对的文本。
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                // 错误详情续行：最大长度描述与原因。
                "<= " + std::to_string(maximum), "长度超过官方上限");
}

/**
 * @brief 固定长度类规则：actual 必须等于 expected（robot_id 之类定长串短一位也会被对端丢弃）。
 */
std::expected<void, ValidationError> CheckEquals(std::string_view rule_id,
                                                 // topic 是当前发送的协议消息名。
                                                 std::string_view topic,
                                                 // field 是待校验的定长字符串字段。
                                                 std::string field,
                                                 // actual 是字段当前字节数。
                                                 std::size_t actual,
                                                 // expected 是官方要求的固定字节数。
                                                 std::size_t expected) {
    // 只有完全相等才通过，不把“更短”视为可接受的前缀。
    if (actual == expected) return {};
    // 不等时报告实际长度和 "== 期望值"，包括超长与不足两种情况。
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                // 错误详情续行：期望长度描述与原因。
                "== " + std::to_string(expected), "长度不符合官方固定值");
}

/**
 * @brief 元素数量规则：0（本帧未携带该字段）或恰好 expected 个都合法。
 * @note 允许 0 是因为这些 repeated 字段按需发送，空数组代表“本次不更新”，不算违规。
 */
std::expected<void, ValidationError> CheckZeroOrCount(std::string_view rule_id,
                                                       // topic 为待校验的线上消息名。
                                                       std::string_view topic,
                                                       // field 为 repeated 字段名。
                                                       std::string field,
                                                       // actual 使用 protobuf size 返回的 int。
                                                       int actual,
                                                       // expected 为官方完整数组的元素数。
                                                       int expected) {
    // 空数组表示未携带或不更新；完整数组必须恰好为 expected 项。
    if (actual == 0 || actual == expected) return {};
    // 其他非零且不等于 expected 的长度一律拒绝。
    return Fail(rule_id, topic, std::move(field), std::to_string(actual),
                // 错误详情续行：期望元素数量描述与原因。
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
    // topic 是准备发布到 MQTT 的协议消息名。
    const std::string_view topic,
    // message 是待检查的 protobuf 基类引用，实际类型由下方 dynamic_cast 识别。
    const google::protobuf::MessageLite &message) {
    // topic 是线上协议名；protobuf 全名为 package.Message 或 Message（取决于生成版本）。
    // 用描述符短名比对，避免依赖 package 命名；类型错了，后面所有长度规则都没有意义。
    // 将 string_view 复制为期望短类型名，供精确比较。
    const std::string expected_type(topic);
    // 从消息描述符取得去掉 package 的实际类型名。
    const std::string actual_type = ShortTypeName(message);
    // topic 与消息类型不一致时立即失败，避免把合法消息发到错误主题。
    if (actual_type != expected_type) {
        // actual 保留完整类型名，limit 填期望 topic，便于定位调用点传参错误。
        return Fail("TYPE_MISMATCH", topic, "message", TypeName(message), std::string(topic),
                    // 错误详情续行：消息类型与 topic 不一致原因。
                    "消息类型与 topic 不一致");
    }

    // 以下按消息类型逐条套规则；dynamic_cast 失败表示该类型没有登记约束。
    // CustomControl.data：官方最大 60 字节，读取 protobuf bytes/string 的实际长度。
    if (const auto *m = dynamic_cast<const CustomControl *>(&message)) {
        // 命中类型后直接返回长度检查结果，不再尝试后续类型。
        return CheckAtMost("F01-CUSTOM-CONTROL-60B", topic, "data", m->data().size(),
                           // 参数续行：自定义控制最大字节数。
                           kCustomControlMaxBytes);
    }
    // CustomByteBlock.data：官方上限 300 字节，与 2.4kbit 自定义数据口径对应。
    if (const auto *m = dynamic_cast<const CustomByteBlock *>(&message)) {
        // 使用 data().size() 检查原始字节数，而不是字符显示宽度。
        return CheckAtMost("F01-CUSTOM-BYTE-BLOCK-300B", topic, "data", m->data().size(),
                           // 参数续行：自定义字节块最大字节数。
                           kCustomByteBlockMaxBytes);
    }
    // MapClickInfo.robot_id：线上字段固定 7 字节；注意此处也覆盖该类型的发送复用路径。
    if (const auto *m = dynamic_cast<const MapClickInfo *>(&message)) {
        // 长度不足或超过 7 都失败，群发全零 ID 也必须保持 7 字节。
        return CheckEquals("F01-MAP-CLICK-INFO-7B", topic, "robot_id", m->robot_id().size(),
                           // 参数续行：地图点击 robot_id 固定字节数。
                           kMapClickRobotIdBytes);
    }
    // MapClickCmd.robot_id：与 MapClickInfo 使用相同的固定 7 字节约束。
    if (const auto *m = dynamic_cast<const MapClickCmd *>(&message)) {
        // 对地图点击指令的 robot_id 执行精确长度检查。
        return CheckEquals("F01-MAP-CLICK-CMD-7B", topic, "robot_id", m->robot_id().size(),
                           // 参数续行：地图点击 robot_id 固定字节数。
                           kMapClickRobotIdBytes);
    }
    // 键鼠位掩码只定义了 bit 0~15，更高位会被对端忽略甚至判为非法，这里直接拒绝。
    if (const auto *m = dynamic_cast<const KeyboardMouseControl *>(&message)) {
        // 0xFFFF 及以下表示没有超出低 16 位，直接通过本类型检查。
        if (m->keyboard_value() <= 0xFFFFu) return {};
        // 高 16 位存在未知标志：报告实际无符号值和允许上限。
        return Fail("F01-KEYBOARD-16BIT", topic, "keyboard_value",
                    // 参数续行：键盘值上限与原因。
                    std::to_string(m->keyboard_value()), "<= 65535",
                    // 参数续行：键盘值范围说明文本。
                    "官方仅使用 bit 0~15");
    }
    // GlobalUnitStatus.robot_health：允许未携带或完整 8 项。
    if (const auto *m = dynamic_cast<const GlobalUnitStatus *>(&message)) {
        // 使用 repeated 字段的元素数，而不是序列化后的字节长度。
        return CheckZeroOrCount("F01-GLOBAL-UNIT-8", topic, "robot_health",
                                // 参数续行：实际元素数与期望数量。
                                m->robot_health_size(), kGlobalUnitRobotHealthCount);
    }
    // RadarInfoToClient.robots_info：允许空数组或最多约定的完整 8 项目标数组。
    if (const auto *m = dynamic_cast<const RadarInfoToClient *>(&message)) {
        // 检查嵌套模型中的目标数；flat 解码路径另有逐值上限。
        return CheckZeroOrCount("F01-RADAR-8", topic, "robots_info",
                                // 参数续行：实际元素数与雷达目标数量。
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
    // 按固定字段顺序拼接，actual 与 limit 相邻便于比较；空字段也保留对应标签。
    return "rule=" + error.rule_id + " topic=" + error.topic + " field=" + error.field +
           // 日志参数续行：实际值、限制值与原因。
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
    // topic 同时参与类型一致性检查和错误诊断。
    const std::string_view topic,
    // message 是已经填充完毕、等待校验和序列化的上行消息。
    const google::protobuf::MessageLite &message) {
    // 先执行 topic/类型匹配和已登记的字段约束。
    const auto validation = ValidateOutgoing(topic, message);
    // 校验失败时不尝试序列化，更不会把消息交给 MQTT 发布路径。
    if (!validation.has_value()) {
        // 复制 expected 中的错误并转换为失败返回值，保留原 rule_id 与字段上下文。
        return std::unexpected(validation.error());
    }
    // 序列化输出缓冲区；成功时由 protobuf 写入完整二进制负载。
    std::string serialized;
    // 序列化失败属于 protobuf 内部错误（如必填字段缺失），与协议规则失败区分开 rule_id。
    if (!message.SerializeToString(&serialized)) {
        // 序列化错误不对应具体长度/数量字段，因此 field/actual/limit 均留空。
        return std::unexpected(ValidationError{
            // 参数续行：失败状态与 topic。
            "SERIALIZE_FAILED", std::string(topic), "", "",
            // 参数续行：空字段与序列化失败原因。
            "", "protobuf 序列化失败"});
    }
    // 返回可直接发布的二进制字符串；调用方只有拿到 value 才能继续发布。
    return serialized;
}

}  // namespace RoboGo::protocol
