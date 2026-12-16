// message_codec_decode.cpp：下行消息解码与字段转 JSON（调试/测试用途）。
//
// 从 message_codec.cpp 拆出：DecodeMessage 把 protobuf 负载还原成 Message，
// FieldsToJson 以扁平 JSON 输出关键字段，供日志、调试面板与 sdk 测试使用。
// JSON 的键名与 messages.hpp 的字段名一致（数组字段输出为 JSON 数组），调用方按此解析。
// 本文件实现的解码与 JSON 字段接口。
#include "message_codec.hpp"
// protoc 生成的具体消息类；访问器名称对应 proto 字段，字段编号由生成代码负责。
#include <messages.pb.h>

// 以下标准头沿用现有 include 列表；当前实现主要使用 limits、sstream 与 cstdint。
#include <array>
#include <cstdint>
// std::numeric_limits<int>： protobuf 解析接口的长度上限。
#include <limits>
// std::ostringstream：手工拼接字段 JSON。
#include <sstream>
// 保留既有 utility include，避免改变依赖与编译顺序。
#include <utility>

// SDK 内部实现命名空间。
namespace rm2027::internal {
// 匿名命名空间：解析、转义等辅助函数不导出。
namespace {

// 共用的解析前置步骤：校验长度上限后整段解析。
// 注意：ParseFromArray 的第二个参数是 int，超过 INT_MAX 的负载无法表达，故先行拒绝。
[[nodiscard]] bool ParsePayload(const std::string_view payload, google::protobuf::MessageLite &message,
                                // 参数续行：错误文本输出。
                                std::string &error) {
    // ParseFromArray 的长度参数为 int；先把 size_t 与 INT_MAX 比较，避免窄化溢出。
    if (payload.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        // 超长输入直接拒绝，不把截断后的长度交给 protobuf。
        error = "负载超过 protobuf 可解析长度";
        // 返回失败，由具体 case 转为 nullptr。
        return false;
    }
    // 整段解析二进制数据；空指针配零长度在 protobuf 中按空消息处理。
    if (!message.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
        // wire 格式错误、截断或类型不匹配都会返回 false；此处不猜测具体字段原因。
        error = "protobuf 解析失败";
        // 不返回部分解码结果，避免调用方把不完整消息当成完整状态。
        return false;
    }
    // 解析成功；生成消息中的标量缺字段时保持 proto3 默认值。
    return true;
}

// JSON 布尔字面量文本，供 FieldsToJson 拼接时复用。
[[nodiscard]] const char *BoolText(const bool value) {
    // 返回静态字符串，不分配内存；true/false 均为合法 JSON 字面量。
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
    // 保存转义后的文本；按字节遍历以保留原始 UTF-8 序列。
    std::string out;
    // 预留略大于原文的空间，减少普通文本的首次扩容；转义增加的空间仍由 string 自动增长。
    out.reserve(text.size() + 2);
    // 使用无符号字符，保证 ch < 0x20 与十六进制索引不受 char 符号影响。
    for (const unsigned char ch : text) {
        // 按 JSON 必须转义的字符逐项处理。
        switch (ch) {
            // 双引号会终止 JSON 字符串，必须前置反斜杠。
            case '"':
                // 转义双引号。
                out += "\\\"";
                // 结束该转义分支。
                break;
            // 反斜杠自身写成两个反斜杠。
            case '\\':
                // 转义反斜杠。
                out += "\\\\";
                // 结束该转义分支。
                break;
            // 退格使用 JSON 的 \b 短转义。
            case '\b':
                // 转义退格符。
                out += "\\b";
                // 结束该转义分支。
                break;
            // 换页使用 \f。
            case '\f':
                // 转义换页符。
                out += "\\f";
                // 结束该转义分支。
                break;
            // 换行使用 \n，避免把裸换行写入 JSON 字符串。
            case '\n':
                // 转义换行符。
                out += "\\n";
                // 结束该转义分支。
                break;
            // 回车使用 \r。
            case '\r':
                // 转义回车符。
                out += "\\r";
                // 结束该转义分支。
                break;
            // 制表符使用 \t。
            case '\t':
                // 转义制表符。
                out += "\\t";
                // 结束该转义分支。
                break;
            // 其他字符原样输出。
            default:
                // 其余控制字符没有专用短转义，统一写成 6 字符的 \u00XX 形式。
                if (ch < 0x20) {
                    // 小写十六进制字符表，索引范围为 0~15。
                    static constexpr char kHex[] = "0123456789abcdef";
                    // U+0000~U+001F 的高两位固定为 00。
                    out += "\\u00";
                    // 输出控制字符的高四位十六进制数字。
                    out += kHex[(ch >> 4) & 0x0F];
                    // 输出低四位十六进制数字。
                    out += kHex[ch & 0x0F];
                // 否则作为普通字符写入数组。
                } else {
                    // 非控制字节原样追加；调用方需保证文本是合法 UTF-8。
                    out += static_cast<char>(ch);
                }
                // 结束 default 分支。
                break;
        }
    }
    // 返回不含两侧引号的转义内容，由 FieldsToJson 添加引号。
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
                                       // 参数续行：错误文本输出。
                                       std::string &error) {
    // 按调用方给出的消息类型选择 protobuf 类；type 必须与实际负载一致。
    switch (type) {
        // 上行解码仅用于单元测试/内部校验，运行时不走此路径。
        case MessageType::KeyboardMouseControl: {
            // 创建 KeyboardMouseControl 的 protobuf 消息，解析结果由它临时持有。
            ::KeyboardMouseControl pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 KeyboardMouseControl 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<KeyboardMouseControl>();
            // 鼠标 X 轴位移，按有符号整数还原
            message->mouse_x = pb.mouse_x();
            // 鼠标 Y 轴位移，按有符号整数还原
            message->mouse_y = pb.mouse_y();
            // 鼠标滚轮位移，按有符号整数还原
            message->mouse_z = pb.mouse_z();
            // 左键按下状态
            message->left_button_down = pb.left_button_down();
            // 右键按下状态
            message->right_button_down = pb.right_button_down();
            // 中键按下状态
            message->mid_button_down = pb.mid_button_down();
            // 键盘按键位掩码
            message->keyboard_value = pb.keyboard_value();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行自定义字节消息：解码仅用于内部校验/测试。
        case MessageType::CustomControl: {
            // 创建 CustomControl 的 protobuf 消息，解析结果由它临时持有。
            ::CustomControl pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 CustomControl 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<CustomControl>();
            // CustomControl 原始字节，允许 NUL，按 std::string 长度保存
            message->data = pb.data();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行地图指令：解码仅用于内部校验/测试。
        case MessageType::MapClickCmd: {
            // 创建 MapClickCmd 的 protobuf 消息，解析结果由它临时持有。
            ::MapClickCmd pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 MapClickCmd 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<MapClickCmd>();
            // 地图指令的发送范围值
            message->is_send_all = pb.is_send_all();
            // 机器人 ID 原始字节串；不按文本或十六进制解释
            message->robot_id = pb.robot_id();
            // 地图标记模式值
            message->mode = pb.mode();
            // 标定的对方机器人 ID
            message->enemy_id = pb.enemy_id();
            // 自定义图标 ASCII 码值
            message->ascii = pb.ascii();
            // 地图标记类型值
            message->type = pb.type();
            // 地图 X 坐标，单精度原值复制
            message->map_x = pb.map_x();
            // 地图 Y 坐标，单精度原值复制
            message->map_y = pb.map_y();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行装配指令：解码仅用于内部校验/测试。
        case MessageType::AssemblyCommand: {
            // 创建 AssemblyCommand 的 protobuf 消息，解析结果由它临时持有。
            ::AssemblyCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 AssemblyCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<AssemblyCommand>();
            // 装配操作类型
            message->operation = pb.operation();
            // 装配难度选择
            message->difficulty = pb.difficulty();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行性能选择指令：解码仅用于内部校验/测试。
        case MessageType::RobotPerformanceSelectionCommand: {
            // 创建 RobotPerformanceSelectionCommand 的 protobuf 消息，解析结果由它临时持有。
            ::RobotPerformanceSelectionCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 RobotPerformanceSelectionCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<RobotPerformanceSelectionCommand>();
            // 发射机构性能体系选择
            message->shooter = pb.shooter();
            // 底盘性能体系选择
            message->chassis = pb.chassis();
            // 哨兵控制方式选择
            message->sentry_control = pb.sentry_control();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行通用指令：解码仅用于内部校验/测试。
        case MessageType::CommonCommand: {
            // 创建 CommonCommand 的 protobuf 消息，解析结果由它临时持有。
            ::CommonCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 CommonCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<CommonCommand>();
            // 通用指令类型，SDK 不解释业务含义
            message->cmd_type = pb.cmd_type();
            // 事件参数原文；其格式由 event_id 与协议决定
            message->param = pb.param();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行能量机关指令：解码仅用于内部校验/测试。
        case MessageType::RuneActivateCommand: {
            // 创建 RuneActivateCommand 的 protobuf 消息，解析结果由它临时持有。
            ::RuneActivateCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 RuneActivateCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<RuneActivateCommand>();
            // 能量机关激活值，保留协议整数取值
            message->activate = pb.activate();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行飞镖指令：解码仅用于内部校验/测试。
        case MessageType::DartCommand: {
            // 创建 DartCommand 的 protobuf 消息，解析结果由它临时持有。
            ::DartCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 DartCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<DartCommand>();
            // 飞镖目标机器人 ID
            message->target_id = pb.target_id();
            // 飞镖闸门开关状态
            message->open = pb.open();
            // 飞镖发射确认状态
            message->launch_confirm = pb.launch_confirm();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 上行哨兵指令：解码仅用于内部校验/测试。
        case MessageType::SentryCtrlCommand: {
            // 创建 SentryCtrlCommand 的 protobuf 消息，解析结果由它临时持有。
            ::SentryCtrlCommand pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 SentryCtrlCommand 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<SentryCtrlCommand>();
            // 哨兵指令编号
            message->command_id = pb.command_id();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 以下是 6 条内置解码的下行消息，字段顺序与 proto/messages.hpp 一致；未登记类型走 default。
        case MessageType::GameStatus: {
            // 创建 GameStatus 的 protobuf 消息，解析结果由它临时持有。
            ::GameStatus pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 GameStatus 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<GameStatus>();
            // 当前局数
            message->current_round = pb.current_round();
            // 总局数
            message->total_rounds = pb.total_rounds();
            // 红方比分
            message->red_score = pb.red_score();
            // 蓝方比分
            message->blue_score = pb.blue_score();
            // 当前比赛阶段码
            message->current_stage = pb.current_stage();
            // 当前阶段剩余秒数，保留有符号值
            message->stage_countdown_sec = pb.stage_countdown_sec();
            // 当前阶段已经过秒数
            message->stage_elapsed_sec = pb.stage_elapsed_sec();
            // 比赛是否暂停
            message->is_paused = pb.is_paused();
            // 比赛结果码，具体含义由协议定义
            message->game_result = pb.game_result();
            // 比赛结束原因码
            message->end_reason = pb.end_reason();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 下行全局单位状态：包含两个 packed/repeated 整数数组。
        case MessageType::GlobalUnitStatus: {
            // 创建 GlobalUnitStatus 的 protobuf 消息，解析结果由它临时持有。
            ::GlobalUnitStatus pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 GlobalUnitStatus 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<GlobalUnitStatus>();
            // 己方基地血量
            message->base_health = pb.base_health();
            // 己方基地状态码
            message->base_status = pb.base_status();
            // 己方基地护盾值
            message->base_shield = pb.base_shield();
            // outpost_R 对应前哨站血量；R 命名沿用公开结构与协议
            message->outpost_R_health = pb.outpost_r_health();
            // outpost_R 对应前哨站状态码
            message->outpost_R_status = pb.outpost_r_status();
            // 对方基地血量
            message->enemy_base_health = pb.enemy_base_health();
            // 对方基地状态码
            message->enemy_base_status = pb.enemy_base_status();
            // 对方基地护盾值
            message->enemy_base_shield = pb.enemy_base_shield();
            // outpost_B 对应前哨站血量；B 命名沿用公开结构与协议
            message->outpost_B_health = pb.outpost_b_health();
            // outpost_B 对应前哨站状态码
            message->outpost_B_status = pb.outpost_b_status();
            // repeated 字段整段拷贝成 vector，长度由负载决定，这里不校验 8 台机器人上限。
            message->robot_health.assign(pb.robot_health().begin(), pb.robot_health().end());
            // 拷贝 repeated 字段数组。
            message->robot_bullets.assign(pb.robot_bullets().begin(), pb.robot_bullets().end());
            // 己方累计总伤害
            message->total_damage_ally = pb.total_damage_ally();
            // 对方累计总伤害
            message->total_damage_enemy = pb.total_damage_enemy();
            // 己方累计控制点数
            message->total_CP_ally = pb.total_cp_ally();
            // 对方累计控制点数
            message->total_CP_enemy = pb.total_cp_enemy();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 下行全局后勤状态：解析经济与科技字段。
        case MessageType::GlobalLogisticsStatus: {
            // 创建 GlobalLogisticsStatus 的 protobuf 消息，解析结果由它临时持有。
            ::GlobalLogisticsStatus pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 GlobalLogisticsStatus 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<GlobalLogisticsStatus>();
            // 当前剩余经济
            message->remaining_economy = pb.remaining_economy();
            // 累计获得经济总量；按 protobuf 生成类型还原
            message->total_economy_obtained = pb.total_economy_obtained();
            // 己方科技等级
            message->tech_level = pb.tech_level();
            // 己方加密等级
            message->encryption_level = pb.encryption_level();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 下行裁判事件：event_id 与文本参数。
        case MessageType::Event: {
            // 创建 Event 的 protobuf 消息，解析结果由它临时持有。
            ::Event pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 Event 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<Event>();
            // 裁判事件编号
            message->event_id = pb.event_id();
            // 事件参数原文；其格式由 event_id 与协议决定
            message->param = pb.param();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 下行本车动态状态：血量、热量、经验与补给能力等。
        case MessageType::RobotDynamicStatus: {
            // 创建 RobotDynamicStatus 的 protobuf 消息，解析结果由它临时持有。
            ::RobotDynamicStatus pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 RobotDynamicStatus 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<RobotDynamicStatus>();
            // 本车当前血量
            message->current_health = pb.current_health();
            // 本车当前热量
            message->current_heat = pb.current_heat();
            // 最近一次弹丸射速
            message->last_projectile_fire_rate = pb.last_projectile_fire_rate();
            // reserved 是协议保留字段，原样透传，由上层决定是否解释。
            message->reserved = pb.reserved();
            // 当前缓冲能量
            message->current_buffer_energy = pb.current_buffer_energy();
            // 当前经验值
            message->current_experience = pb.current_experience();
            // 升级所需经验值
            message->experience_for_upgrade = pb.experience_for_upgrade();
            // 累计发射弹丸数
            message->total_projectiles_fired = pb.total_projectiles_fired();
            // 剩余发弹量
            message->remaining_ammo = pb.remaining_ammo();
            // 是否处于脱战状态
            message->is_out_of_combat = pb.is_out_of_combat();
            // 脱战倒计时
            message->out_of_combat_countdown = pb.out_of_combat_countdown();
            // 是否允许远程回血
            message->can_remote_heal = pb.can_remote_heal();
            // 是否允许远程补给弹药
            message->can_remote_ammo = pb.can_remote_ammo();
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 下行雷达信息：逐条解析嵌套机器人位置记录。
        case MessageType::RadarInfoToClient: {
            // 创建 RadarInfoToClient 的 protobuf 消息，解析结果由它临时持有。
            ::RadarInfoToClient pb;
            // 按当前 case 的具体类型解析整段负载；失败时不构造对外消息。
            if (!ParsePayload(payload, pb, error)) {
                // 解析失败，提前返回空指针；具体 protobuf 原因见 error。
                return nullptr;
            }
            // 分配 RadarInfoToClient 原生消息；成功返回后所有权转移给调用方。
            auto message = std::make_unique<RadarInfoToClient>();
            // 先按声明长度 reserve，避免逐项扩容；条目数同样由负载决定。
            message->robots_info.reserve(static_cast<std::size_t>(pb.robots_info_size()));
            // 遍历 protobuf repeated robots_info；条目数由负载决定。
            for (const auto &item : pb.robots_info()) {
                // 创建一条雷达机器人记录，随后复制位置与高亮状态。
                RadarSingleRobotInfo info;
                // 嵌套记录字段 target_pos_x 从 target_pos_x() 复制。
                info.target_pos_x = item.target_pos_x();
                // 嵌套记录字段 target_pos_y 从 target_pos_y() 复制。
                info.target_pos_y = item.target_pos_y();
                // 嵌套记录字段 is_high_light 从 is_high_light() 复制。
                info.is_high_light = item.is_high_light();
                // 将完成字段映射的一条记录追加到输出数组。
                message->robots_info.push_back(info);
            }
            // 该类型字段复制完成，返回已填充的多态消息。
            return message;
        }
        // 未登记的消息类型统一走拒绝分支。
        default:
            // default：当前只实现表中列出的 15 种类型，其余类型明确拒绝。
            error = "该消息类型不支持解码";
            // 不支持的类型直接返回空指针，错误原因已写入 error。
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
    // 创建输出流；所有 JSON 文本直接追加到其内部缓冲。
    std::ostringstream out;
    // 逐 case 手工拼装：JSON 键名与 messages.hpp 的字段名一一对应，增删字段需同步两处。
    switch (message.message_type) {
        // 下行比赛状态：解析十个标量字段。
        case MessageType::GameStatus: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const GameStatus &>(message);
            // 输出字段 current_round, total_rounds, red_score, blue_score, current_stage, stage_countdown_sec, stage_elapsed_sec, is_paused, game_result, end_reason；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "{\"current_round\":" << m.current_round << ",\"total_rounds\":" << m.total_rounds
                // JSON 续行：红蓝比分。
                << ",\"red_score\":" << m.red_score << ",\"blue_score\":" << m.blue_score
                // JSON 续行：当前阶段。
                << ",\"current_stage\":" << m.current_stage
                // JSON 续行：阶段倒计时。
                << ",\"stage_countdown_sec\":" << m.stage_countdown_sec
                // JSON 续行：阶段已进行时间。
                << ",\"stage_elapsed_sec\":" << m.stage_elapsed_sec
                // JSON 续行：是否暂停。
                << ",\"is_paused\":" << BoolText(m.is_paused)
                // JSON 续行：比赛结果与结束原因。
                << ",\"game_result\":" << m.game_result << ",\"end_reason\":" << m.end_reason
                // JSON 对象结束。
                << "}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 下行全局单位状态：包含两个 packed/repeated 整数数组。
        case MessageType::GlobalUnitStatus: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const GlobalUnitStatus &>(message);
            // 输出字段 base_health, base_status, base_shield, outpost_R_health, outpost_R_status, enemy_base_health, enemy_base_status, enemy_base_shield, outpost_B_health, outpost_B_status, robot_health；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "{\"base_health\":" << m.base_health << ",\"base_status\":" << m.base_status
                // JSON 续行：基地护盾。
                << ",\"base_shield\":" << m.base_shield
                // JSON 续行：红方前哨血量。
                << ",\"outpost_R_health\":" << m.outpost_R_health
                // JSON 续行：红方前哨状态。
                << ",\"outpost_R_status\":" << m.outpost_R_status
                // JSON 续行：敌方基地血量。
                << ",\"enemy_base_health\":" << m.enemy_base_health
                // JSON 续行：敌方基地状态。
                << ",\"enemy_base_status\":" << m.enemy_base_status
                // JSON 续行：敌方基地护盾。
                << ",\"enemy_base_shield\":" << m.enemy_base_shield
                // JSON 续行：蓝方前哨血量。
                << ",\"outpost_B_health\":" << m.outpost_B_health
                // JSON 续行：蓝方前哨状态并开始血量数组。
                << ",\"outpost_B_status\":" << m.outpost_B_status << ",\"robot_health\":[";
            // 数组字段手工拼装：先输出 '['，元素之间补逗号；空数组自然输出为 []。
            for (std::size_t i = 0; i < m.robot_health.size(); ++i) {
                // 除首个元素外，先补数组元素分隔逗号。
                if (i != 0) {
                    // 非首个元素前输出逗号，保证数组语法合法。
                    out << ',';
                }
                // 输出 robot_health 的当前数值。
                out << m.robot_health[i];
            }
            // 输出字段 robot_bullets；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "],\"robot_bullets\":[";
            // 按原生 vector 顺序输出 robot_bullets 数组。
            for (std::size_t i = 0; i < m.robot_bullets.size(); ++i) {
                // 除首个元素外，先补数组元素分隔逗号。
                if (i != 0) {
                    // 非首个元素前输出逗号，保证数组语法合法。
                    out << ',';
                }
                // 输出 robot_bullets 的当前数值。
                out << m.robot_bullets[i];
            }
            // 输出字段 total_damage_ally, total_damage_enemy, total_CP_ally, total_CP_enemy；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "],\"total_damage_ally\":" << m.total_damage_ally
                // JSON 续行：敌方累计伤害。
                << ",\"total_damage_enemy\":" << m.total_damage_enemy
                // JSON 续行：己方累计控制点。
                << ",\"total_CP_ally\":" << m.total_CP_ally
                // JSON 续行：敌方累计控制点并结束对象。
                << ",\"total_CP_enemy\":" << m.total_CP_enemy << "}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 下行全局后勤状态：解析经济与科技字段。
        case MessageType::GlobalLogisticsStatus: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const GlobalLogisticsStatus &>(message);
            // 输出字段 remaining_economy, total_economy_obtained, tech_level, encryption_level；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "{\"remaining_economy\":" << m.remaining_economy
                // JSON 续行：累计经济。
                << ",\"total_economy_obtained\":" << m.total_economy_obtained
                // JSON 续行：科技等级。
                << ",\"tech_level\":" << m.tech_level
                // JSON 续行：加密等级并结束对象。
                << ",\"encryption_level\":" << m.encryption_level << "}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 下行裁判事件：event_id 与文本参数。
        case MessageType::Event: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const Event &>(message);
            // param 是自由文本，必须经过转义才能安全内联进 JSON 字符串。
            out << "{\"event_id\":" << m.event_id << ",\"param\":\"" << EscapeJson(m.param)
                // 闭合 param 字符串并结束对象。
                << "\"}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 下行本车动态状态：血量、热量、经验与补给能力等。
        case MessageType::RobotDynamicStatus: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const RobotDynamicStatus &>(message);
            // 输出字段 current_health, current_heat, last_projectile_fire_rate, reserved, current_buffer_energy, current_experience, experience_for_upgrade, total_projectiles_fired, remaining_ammo, is_out_of_combat, out_of_combat_countdown, can_remote_heal, can_remote_ammo；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
            out << "{\"current_health\":" << m.current_health << ",\"current_heat\":"
                // JSON 续行：当前热量。
                << m.current_heat << ",\"last_projectile_fire_rate\":"
                // JSON 续行：上次发射速率与保留字段。
                << m.last_projectile_fire_rate << ",\"reserved\":" << m.reserved
                // JSON 续行：当前缓冲能量。
                << ",\"current_buffer_energy\":" << m.current_buffer_energy
                // JSON 续行：当前经验值。
                << ",\"current_experience\":" << m.current_experience
                // JSON 续行：升级所需经验。
                << ",\"experience_for_upgrade\":" << m.experience_for_upgrade
                // JSON 续行：累计发射弹丸数。
                << ",\"total_projectiles_fired\":" << m.total_projectiles_fired
                // JSON 续行：剩余弹药与脱战标记。
                << ",\"remaining_ammo\":" << m.remaining_ammo << ",\"is_out_of_combat\":"
                // JSON 续行：脱战标记布尔文本。
                << BoolText(m.is_out_of_combat)
                // JSON 续行：脱战倒计时。
                << ",\"out_of_combat_countdown\":" << m.out_of_combat_countdown
                // JSON 续行：是否可远程回血。
                << ",\"can_remote_heal\":" << BoolText(m.can_remote_heal)
                // JSON 续行：是否可远程兑换弹药并结束对象。
                << ",\"can_remote_ammo\":" << BoolText(m.can_remote_ammo) << "}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 下行雷达信息：逐条解析嵌套机器人位置记录。
        case MessageType::RadarInfoToClient: {
            // 取得具体派生消息的 const 引用；本函数只读，不修改消息。
            const auto &m = static_cast<const RadarInfoToClient &>(message);
            // 输出 robots_info 数组；每条记录在循环内展开为嵌套 object。
            out << "{\"robots_info\":[";
            // 逐条输出雷达机器人记录，顺序与原生数组一致。
            for (std::size_t i = 0; i < m.robots_info.size(); ++i) {
                // 除首个元素外，先补数组元素分隔逗号。
                if (i != 0) {
                    // 非首个元素前输出逗号，保证数组语法合法。
                    out << ',';
                }
                // 引用当前雷达记录，避免复制嵌套结构。
                const auto &info = m.robots_info[i];
                // 输出字段 target_pos_x, target_pos_y, is_high_light；各值按原生类型输出，布尔字段由 BoolText 转成 JSON true/false。
                out << "{\"target_pos_x\":" << info.target_pos_x
                    // JSON 续行：目标位置 Y 坐标。
                    << ",\"target_pos_y\":" << info.target_pos_y
                    // 结束单条雷达记录对象。
                    << ",\"is_high_light\":" << info.is_high_light << "}";
            }
            // 输出数组或对象的结束括号。
            out << "]}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
        }
        // 未支持的消息类型分支。
        default:
            // 未支持类型分支：输出空对象。
            // 未内置解码的类型（含全部上行消息）统一返回空对象，与 C ABI 的文档约定一致。
            out << "{}";
            // 该类型 JSON 已拼完，结束 switch。
            break;
    }
    // 返回流中完整 JSON 文本；返回值拥有独立字符串内存。
    return out.str();
}

}  // namespace rm2027::internal
