// message_codec.cpp：SDK 内部 protobuf 编解码与字段 JSON 序列化。
//
// 复用仓库生成的 gen/messages.pb.cc（Lite 运行时），不复制协议定义。
#include "message_codec.hpp"
#include <messages.pb.h>

#include <array>
#include <cstdint>
#include <limits>
#include <sstream>
#include <utility>

namespace rm2027::internal {
namespace {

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

constexpr std::size_t kUpstreamCount = 9;

[[nodiscard]] bool ParsePayload(const std::string_view payload, google::protobuf::MessageLite &message,
                                std::string &error) {
    if (payload.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        error = "负载超过 protobuf 可解析长度";
        return false;
    }
    if (!message.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
        error = "protobuf 解析失败";
        return false;
    }
    return true;
}

[[nodiscard]] const char *BoolText(const bool value) {
    return value ? "true" : "false";
}

std::string EscapeJson(const std::string &text) {
    std::string out;
    out.reserve(text.size() + 2);
    for (const unsigned char ch : text) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (ch < 0x20) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(ch >> 4) & 0x0F];
                    out += kHex[ch & 0x0F];
                } else {
                    out += static_cast<char>(ch);
                }
                break;
        }
    }
    return out;
}

}  // namespace

std::string_view TopicOf(const MessageType type) {
    for (const auto &entry : kTopics) {
        if (entry.type == type) {
            return entry.topic;
        }
    }
    return {};
}

bool TypeFromTopic(const std::string_view topic, MessageType &type) {
    for (const auto &entry : kTopics) {
        if (entry.topic == topic) {
            type = entry.type;
            return true;
        }
    }
    return false;
}

bool IsUpstream(const MessageType type) {
    return static_cast<std::uint16_t>(type) <= static_cast<std::uint16_t>(MessageType::SentryCtrlCommand);
}

bool IsKnownType(const MessageType type) {
    for (const auto &entry : kTopics) {
        if (entry.type == type) {
            return true;
        }
    }
    return false;
}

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
    error = "该消息类型不支持上行编码";
    return false;
}

std::unique_ptr<Message> DecodeMessage(const MessageType type, const std::string_view payload,
                                       std::string &error) {
    switch (type) {
        // 上行解码仅用于单元测试/内部校验，运行时不走此路径。
        case MessageType::KeyboardMouseControl: {
            ::KeyboardMouseControl pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<KeyboardMouseControl>();
            message->mouse_x = pb.mouse_x();
            message->mouse_y = pb.mouse_y();
            message->mouse_z = pb.mouse_z();
            message->left_button_down = pb.left_button_down();
            message->right_button_down = pb.right_button_down();
            message->mid_button_down = pb.mid_button_down();
            message->keyboard_value = pb.keyboard_value();
            return message;
        }
        case MessageType::CustomControl: {
            ::CustomControl pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<CustomControl>();
            message->data = pb.data();
            return message;
        }
        case MessageType::MapClickCmd: {
            ::MapClickCmd pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<MapClickCmd>();
            message->is_send_all = pb.is_send_all();
            message->robot_id = pb.robot_id();
            message->mode = pb.mode();
            message->enemy_id = pb.enemy_id();
            message->ascii = pb.ascii();
            message->type = pb.type();
            message->map_x = pb.map_x();
            message->map_y = pb.map_y();
            return message;
        }
        case MessageType::AssemblyCommand: {
            ::AssemblyCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<AssemblyCommand>();
            message->operation = pb.operation();
            message->difficulty = pb.difficulty();
            return message;
        }
        case MessageType::RobotPerformanceSelectionCommand: {
            ::RobotPerformanceSelectionCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<RobotPerformanceSelectionCommand>();
            message->shooter = pb.shooter();
            message->chassis = pb.chassis();
            message->sentry_control = pb.sentry_control();
            return message;
        }
        case MessageType::CommonCommand: {
            ::CommonCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<CommonCommand>();
            message->cmd_type = pb.cmd_type();
            message->param = pb.param();
            return message;
        }
        case MessageType::RuneActivateCommand: {
            ::RuneActivateCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<RuneActivateCommand>();
            message->activate = pb.activate();
            return message;
        }
        case MessageType::DartCommand: {
            ::DartCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<DartCommand>();
            message->target_id = pb.target_id();
            message->open = pb.open();
            message->launch_confirm = pb.launch_confirm();
            return message;
        }
        case MessageType::SentryCtrlCommand: {
            ::SentryCtrlCommand pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<SentryCtrlCommand>();
            message->command_id = pb.command_id();
            return message;
        }
        case MessageType::GameStatus: {
            ::GameStatus pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<GameStatus>();
            message->current_round = pb.current_round();
            message->total_rounds = pb.total_rounds();
            message->red_score = pb.red_score();
            message->blue_score = pb.blue_score();
            message->current_stage = pb.current_stage();
            message->stage_countdown_sec = pb.stage_countdown_sec();
            message->stage_elapsed_sec = pb.stage_elapsed_sec();
            message->is_paused = pb.is_paused();
            message->game_result = pb.game_result();
            message->end_reason = pb.end_reason();
            return message;
        }
        case MessageType::GlobalUnitStatus: {
            ::GlobalUnitStatus pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<GlobalUnitStatus>();
            message->base_health = pb.base_health();
            message->base_status = pb.base_status();
            message->base_shield = pb.base_shield();
            message->outpost_R_health = pb.outpost_r_health();
            message->outpost_R_status = pb.outpost_r_status();
            message->enemy_base_health = pb.enemy_base_health();
            message->enemy_base_status = pb.enemy_base_status();
            message->enemy_base_shield = pb.enemy_base_shield();
            message->outpost_B_health = pb.outpost_b_health();
            message->outpost_B_status = pb.outpost_b_status();
            message->robot_health.assign(pb.robot_health().begin(), pb.robot_health().end());
            message->robot_bullets.assign(pb.robot_bullets().begin(), pb.robot_bullets().end());
            message->total_damage_ally = pb.total_damage_ally();
            message->total_damage_enemy = pb.total_damage_enemy();
            message->total_CP_ally = pb.total_cp_ally();
            message->total_CP_enemy = pb.total_cp_enemy();
            return message;
        }
        case MessageType::GlobalLogisticsStatus: {
            ::GlobalLogisticsStatus pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<GlobalLogisticsStatus>();
            message->remaining_economy = pb.remaining_economy();
            message->total_economy_obtained = pb.total_economy_obtained();
            message->tech_level = pb.tech_level();
            message->encryption_level = pb.encryption_level();
            return message;
        }
        case MessageType::Event: {
            ::Event pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<Event>();
            message->event_id = pb.event_id();
            message->param = pb.param();
            return message;
        }
        case MessageType::RobotDynamicStatus: {
            ::RobotDynamicStatus pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<RobotDynamicStatus>();
            message->current_health = pb.current_health();
            message->current_heat = pb.current_heat();
            message->last_projectile_fire_rate = pb.last_projectile_fire_rate();
            message->reserved = pb.reserved();
            message->current_buffer_energy = pb.current_buffer_energy();
            message->current_experience = pb.current_experience();
            message->experience_for_upgrade = pb.experience_for_upgrade();
            message->total_projectiles_fired = pb.total_projectiles_fired();
            message->remaining_ammo = pb.remaining_ammo();
            message->is_out_of_combat = pb.is_out_of_combat();
            message->out_of_combat_countdown = pb.out_of_combat_countdown();
            message->can_remote_heal = pb.can_remote_heal();
            message->can_remote_ammo = pb.can_remote_ammo();
            return message;
        }
        case MessageType::RadarInfoToClient: {
            ::RadarInfoToClient pb;
            if (!ParsePayload(payload, pb, error)) {
                return nullptr;
            }
            auto message = std::make_unique<RadarInfoToClient>();
            message->robots_info.reserve(static_cast<std::size_t>(pb.robots_info_size()));
            for (const auto &item : pb.robots_info()) {
                RadarSingleRobotInfo info;
                info.target_pos_x = item.target_pos_x();
                info.target_pos_y = item.target_pos_y();
                info.is_high_light = item.is_high_light();
                message->robots_info.push_back(info);
            }
            return message;
        }
        default:
            error = "该消息类型不支持解码";
            return nullptr;
    }
}

std::string FieldsToJson(const Message &message) {
    std::ostringstream out;
    switch (message.message_type) {
        case MessageType::GameStatus: {
            const auto &m = static_cast<const GameStatus &>(message);
            out << "{\"current_round\":" << m.current_round << ",\"total_rounds\":" << m.total_rounds
                << ",\"red_score\":" << m.red_score << ",\"blue_score\":" << m.blue_score
                << ",\"current_stage\":" << m.current_stage
                << ",\"stage_countdown_sec\":" << m.stage_countdown_sec
                << ",\"stage_elapsed_sec\":" << m.stage_elapsed_sec
                << ",\"is_paused\":" << BoolText(m.is_paused)
                << ",\"game_result\":" << m.game_result << ",\"end_reason\":" << m.end_reason
                << "}";
            break;
        }
        case MessageType::GlobalUnitStatus: {
            const auto &m = static_cast<const GlobalUnitStatus &>(message);
            out << "{\"base_health\":" << m.base_health << ",\"base_status\":" << m.base_status
                << ",\"base_shield\":" << m.base_shield
                << ",\"outpost_R_health\":" << m.outpost_R_health
                << ",\"outpost_R_status\":" << m.outpost_R_status
                << ",\"enemy_base_health\":" << m.enemy_base_health
                << ",\"enemy_base_status\":" << m.enemy_base_status
                << ",\"enemy_base_shield\":" << m.enemy_base_shield
                << ",\"outpost_B_health\":" << m.outpost_B_health
                << ",\"outpost_B_status\":" << m.outpost_B_status << ",\"robot_health\":[";
            for (std::size_t i = 0; i < m.robot_health.size(); ++i) {
                if (i != 0) {
                    out << ',';
                }
                out << m.robot_health[i];
            }
            out << "],\"robot_bullets\":[";
            for (std::size_t i = 0; i < m.robot_bullets.size(); ++i) {
                if (i != 0) {
                    out << ',';
                }
                out << m.robot_bullets[i];
            }
            out << "],\"total_damage_ally\":" << m.total_damage_ally
                << ",\"total_damage_enemy\":" << m.total_damage_enemy
                << ",\"total_CP_ally\":" << m.total_CP_ally
                << ",\"total_CP_enemy\":" << m.total_CP_enemy << "}";
            break;
        }
        case MessageType::GlobalLogisticsStatus: {
            const auto &m = static_cast<const GlobalLogisticsStatus &>(message);
            out << "{\"remaining_economy\":" << m.remaining_economy
                << ",\"total_economy_obtained\":" << m.total_economy_obtained
                << ",\"tech_level\":" << m.tech_level
                << ",\"encryption_level\":" << m.encryption_level << "}";
            break;
        }
        case MessageType::Event: {
            const auto &m = static_cast<const Event &>(message);
            out << "{\"event_id\":" << m.event_id << ",\"param\":\"" << EscapeJson(m.param)
                << "\"}";
            break;
        }
        case MessageType::RobotDynamicStatus: {
            const auto &m = static_cast<const RobotDynamicStatus &>(message);
            out << "{\"current_health\":" << m.current_health << ",\"current_heat\":"
                << m.current_heat << ",\"last_projectile_fire_rate\":"
                << m.last_projectile_fire_rate << ",\"reserved\":" << m.reserved
                << ",\"current_buffer_energy\":" << m.current_buffer_energy
                << ",\"current_experience\":" << m.current_experience
                << ",\"experience_for_upgrade\":" << m.experience_for_upgrade
                << ",\"total_projectiles_fired\":" << m.total_projectiles_fired
                << ",\"remaining_ammo\":" << m.remaining_ammo << ",\"is_out_of_combat\":"
                << BoolText(m.is_out_of_combat)
                << ",\"out_of_combat_countdown\":" << m.out_of_combat_countdown
                << ",\"can_remote_heal\":" << BoolText(m.can_remote_heal)
                << ",\"can_remote_ammo\":" << BoolText(m.can_remote_ammo) << "}";
            break;
        }
        case MessageType::RadarInfoToClient: {
            const auto &m = static_cast<const RadarInfoToClient &>(message);
            out << "{\"robots_info\":[";
            for (std::size_t i = 0; i < m.robots_info.size(); ++i) {
                if (i != 0) {
                    out << ',';
                }
                const auto &info = m.robots_info[i];
                out << "{\"target_pos_x\":" << info.target_pos_x
                    << ",\"target_pos_y\":" << info.target_pos_y
                    << ",\"is_high_light\":" << info.is_high_light << "}";
            }
            out << "]}";
            break;
        }
        default:
            out << "{}";
            break;
    }
    return out.str();
}

}  // namespace rm2027::internal
