// message_codec.cpp：SDK 内部的 topic 映射与 protobuf 上行编码。
//
// 复用仓库生成的 messages.pb（Lite 运行时），不复制协议定义；下行解码与字段 JSON 见
// message_codec_decode.cpp。
#include "message_codec.hpp"
#include <messages.pb.h>

#include <array>
#include <cstdint>
#include <limits>
#include <sstream>
#include <utility>

namespace rm2027::internal {
namespace {

// topic 与消息类型的对应项；topic 即 proto 的 message 名，`std::string_view` 指向字面量，无需释放。
struct TopicEntry {
    MessageType type;
    std::string_view topic;
};

// 顺序与 messages.hpp 的枚举一致，便于人工核对。
constexpr std::array<TopicEntry, 15> kTopics{{
        {MessageType::KeyboardMouseControl, "KeyboardMouseControl"},
        {MessageType::CustomControl, "CustomControl"},
        {MessageType::MapClickCmd, "MapClickCmd"},
        {MessageType::AssemblyCommand, "AssemblyCommand"},
        {MessageType::RobotPerformanceSelectionCommand, "RobotPerformanceSelectionCommand"},
        {MessageType::CommonCommand, "CommonCommand"},
        {MessageType::RuneActivateCommand, "RuneActivateCommand"},
        {MessageType::DartCommand, "DartCommand"},
        {MessageType::SentryCtrlCommand, "SentryCtrlCommand"},
        {MessageType::GameStatus, "GameStatus"},
        {MessageType::GlobalUnitStatus, "GlobalUnitStatus"},
        {MessageType::GlobalLogisticsStatus, "GlobalLogisticsStatus"},
        {MessageType::Event, "Event"},
        {MessageType::RobotDynamicStatus, "RobotDynamicStatus"},
        {MessageType::RadarInfoToClient, "RadarInfoToClient"},
}};

}  // namespace

/**
 * @brief 取消息类型对应的 MQTT topic（即 proto 消息名）。
 * @param type 消息类型。
 * @return 对应的 topic；类型未登记时返回空 string_view（调用方需自行判空）。
 * @note 表仅 15 项，线性扫描足够，无需额外索引结构。
 */
std::string_view TopicOf(const MessageType type) {
    for (const auto &entry : kTopics) {
        if (entry.type == type) {
            return entry.topic;
        }
    }
    return {};
}

/**
 * @brief 由 topic 反查消息类型（下行分发与 C ABI 的 send_json 入口都走这里）。
 * @param topic MQTT topic / proto 消息名，要求精确匹配。
 * @param type 输出参数，命中时写入。
 * @return 命中返回 true；未登记时返回 false，且不改动 type。
 */
bool TypeFromTopic(const std::string_view topic, MessageType &type) {
    for (const auto &entry : kTopics) {
        if (entry.topic == topic) {
            type = entry.type;
            return true;
        }
    }
    return false;
}

/**
 * @brief 判断类型是否属于 Client -> Server 的上行消息。
 * @return type 的枚举值不超 SentryCtrlCommand（即前 9 条）时为 true。
 * @note 依赖 MessageType 的枚举取值顺序，而不是 kTopics 表；改动枚举顺序会直接影响判定结果。
 */
bool IsUpstream(const MessageType type) {
    return static_cast<std::uint16_t>(type) <= static_cast<std::uint16_t>(MessageType::SentryCtrlCommand);
}

// 判断类型是否在 kTopics 中登记（编码/解码均可支持的类型集合）。
bool IsKnownType(const MessageType type) {
    for (const auto &entry : kTopics) {
        if (entry.type == type) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 把原生结构体序列化为 protobuf 二进制负载。
 * @param message 待发送的消息，按 message->message_type 选择字段映射。
 * @param payload 输出负载；进入时先清空，失败时保持为空串。
 * @param error 失败原因，仅在返回 false 时写入。
 * @return 类型属于 9 条上行消息且序列化成功时返回 true。
 * @note 逐字段显式 set_xxx，不用反射：运行的是 protobuf Lite，没有 descriptor 可用。
 * @note Lite 的 SerializeToString 不提供失败细节，因此失败时 error 也留空，由调用方兜底文案。
 */
bool EncodeMessage(const Message &message, std::string &payload, std::string &error) {
    payload.clear();
    switch (message.message_type) {
        case MessageType::KeyboardMouseControl: {
            const auto &m = static_cast<const KeyboardMouseControl &>(message);
            ::KeyboardMouseControl pb;
            pb.set_mouse_x(m.mouse_x);
            pb.set_mouse_y(m.mouse_y);
            pb.set_mouse_z(m.mouse_z);
            pb.set_left_button_down(m.left_button_down);
            pb.set_right_button_down(m.right_button_down);
            pb.set_mid_button_down(m.mid_button_down);
            pb.set_keyboard_value(m.keyboard_value);
            return pb.SerializeToString(&payload);
        }
        case MessageType::CustomControl: {
            const auto &m = static_cast<const CustomControl &>(message);
            ::CustomControl pb;
            pb.set_data(m.data);
            return pb.SerializeToString(&payload);
        }
        case MessageType::MapClickCmd: {
            const auto &m = static_cast<const MapClickCmd &>(message);
            ::MapClickCmd pb;
            pb.set_is_send_all(m.is_send_all);
            // robot_id 是协议规定的 7 字节原始数据（bytes），C ABI 侧以十六进制字符串传入，这里原样拷贝。
            pb.set_robot_id(m.robot_id);
            pb.set_mode(m.mode);
            pb.set_enemy_id(m.enemy_id);
            pb.set_ascii(m.ascii);
            pb.set_type(m.type);
            pb.set_map_x(m.map_x);
            pb.set_map_y(m.map_y);
            return pb.SerializeToString(&payload);
        }
        case MessageType::AssemblyCommand: {
            const auto &m = static_cast<const AssemblyCommand &>(message);
            ::AssemblyCommand pb;
            pb.set_operation(m.operation);
            pb.set_difficulty(m.difficulty);
            return pb.SerializeToString(&payload);
        }
        case MessageType::RobotPerformanceSelectionCommand: {
            const auto &m = static_cast<const RobotPerformanceSelectionCommand &>(message);
            ::RobotPerformanceSelectionCommand pb;
            pb.set_shooter(m.shooter);
            pb.set_chassis(m.chassis);
            pb.set_sentry_control(m.sentry_control);
            return pb.SerializeToString(&payload);
        }
        case MessageType::CommonCommand: {
            const auto &m = static_cast<const CommonCommand &>(message);
            ::CommonCommand pb;
            pb.set_cmd_type(m.cmd_type);
            pb.set_param(m.param);
            return pb.SerializeToString(&payload);
        }
        case MessageType::RuneActivateCommand: {
            const auto &m = static_cast<const RuneActivateCommand &>(message);
            ::RuneActivateCommand pb;
            pb.set_activate(m.activate);
            return pb.SerializeToString(&payload);
        }
        case MessageType::DartCommand: {
            const auto &m = static_cast<const DartCommand &>(message);
            ::DartCommand pb;
            pb.set_target_id(m.target_id);
            pb.set_open(m.open);
            pb.set_launch_confirm(m.launch_confirm);
            return pb.SerializeToString(&payload);
        }
        case MessageType::SentryCtrlCommand: {
            const auto &m = static_cast<const SentryCtrlCommand &>(message);
            ::SentryCtrlCommand pb;
            pb.set_command_id(m.command_id);
            return pb.SerializeToString(&payload);
        }
        default:
            break;
    }
    // 走到这里是下行类型或未登记类型：本函数只负责上行，交由调用方按"不支持"处理。
    error = "该消息类型不支持上行编码";
    return false;
}


}  // namespace rm2027::internal
