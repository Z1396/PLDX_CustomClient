// message_codec_decode.cpp：下行消息解码与字段转 JSON（调试/测试用途）。
//
// 从 message_codec.cpp 拆出：DecodeMessage 把 protobuf 负载还原成 Message，
// FieldsToJson 以扁平 JSON 输出关键字段，供日志、调试面板与 sdk 测试使用。
// JSON 的键名与 messages.hpp 的字段名一致（数组字段输出为 JSON 数组），调用方按此解析。
#include "message_codec.hpp"
#include <messages.pb.h>

#include <array>
#include <cstdint>
#include <limits>
#include <sstream>
#include <utility>

namespace rm2027::internal {
namespace {

// 共用的解析前置步骤：校验长度上限后整段解析。
// 注意：ParseFromArray 的第二个参数是 int，超过 INT_MAX 的负载无法表达，故先行拒绝。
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

// JSON 布尔字面量文本，供 FieldsToJson 拼接时复用。
[[nodiscard]] const char *BoolText(const bool value) {
    return value ? "true" : "false";
}

/**
 * @brief 把字符串转义成可安全嵌入 JSON 双引号内联文本。
 * @param text 原始字符串（按字节处理，不校验 UTF-8）。
 * @return 转义后的文本，不含两侧的引号。
 * @note 只处理 JSON 强制要求的字符：引号、反斜杠与 <0x20 的控制字符（后者输出为 \u00XX）。
 * @note 非 ASCII 字节原样透传，因此输出依赖调用方输入已是合法 UTF-8。
 */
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
                // 其余控制字符没有专用短转义，统一写成 6 字符的 \u00XX 形式。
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

/**
 * @brief 按消息类型把 protobuf 二进制负载还原成对应的原生结构体。
 * @param type 消息类型，需与 payload 实际编码的消息一致。
 * @param payload 原始 protobuf 负载，允许为空串（空串可解析为全默认值）。
 * @param error 失败原因，仅在返回 nullptr 时写入。
 * @return 成功返回新分配的具体消息对象（由调用方持有）；解析失败或类型未知返回 nullptr。
 * @note 只做 protobuf 语法解析，不做业务范围校验，字段取值是否合理由上层判断。
 */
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
        // 以下是 6 条内置解码的下行消息，字段顺序与 proto/messages.hpp 一致；未登记类型走 default。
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
            // repeated 字段整段拷贝成 vector，长度由负载决定，这里不校验 8 台机器人上限。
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
            // reserved 是协议保留字段，原样透传，由上层决定是否解释。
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
            // 先按声明长度 reserve，避免逐项扩容；条目数同样由负载决定。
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

/**
 * @brief 把消息的关键字段序列化成扁平 JSON 对象文本。
 * @param message 已解码的消息对象，按 message->message_type 分派。
 * @return JSON 文本；类型不支持时返回 "{}"，保证调用方总能拿到合法 JSON。
 * @note 定位是日志/调试输出，不做美化：数字直接拼接，字符串经 EscapeJson，bool 输出 true/false。
 * @note 只输出关键字段子集（省略 proto 中的保留/调试字段）；键名与 messages.hpp 字段名一致，
 *       大小写敏感（如 outpost_R_health、total_CP_ally）。
 */
std::string FieldsToJson(const Message &message) {
    std::ostringstream out;
    // 逐 case 手工拼装：JSON 键名与 messages.hpp 的字段名一一对应，增删字段需同步两处。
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
            // 数组字段手工拼装：先输出 '['，元素之间补逗号；空数组自然输出为 []。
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
            // param 是自由文本，必须经过转义才能安全内联进 JSON 字符串。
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
            // 未内置解码的类型（含全部上行消息）统一返回空对象，与 C ABI 的文档约定一致。
            out << "{}";
            break;
    }
    return out.str();
}

}  // namespace rm2027::internal
