// messages.hpp：RM2027 通信 SDK 的公开原生消息结构体。
//
// 设计约定：
// - 只使用标准库类型（std::string/uint32_t/float/bool/std::vector），不暴露 protobuf；
// - 字段名称、编号与 proto/messages.proto 一致，供外部 C++ 程序直接构造/读取；
// - 结构体本身不包含序列化逻辑，encode/decode 由 SDK 内部实现（见 sdk/src/message_codec.hpp）；
// - bytes 字段用 std::string 承载原始字节（可能包含 '\0'），长度即字节数。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rm2027 {

// 消息类型编号。前 9 条为上行（Client -> Server），后 6 条为 SDK 内置解码的关键下行。
enum class MessageType : std::uint16_t {
    // ---------- 上行 ----------
    KeyboardMouseControl = 1,
    CustomControl,
    MapClickCmd,
    AssemblyCommand,
    RobotPerformanceSelectionCommand,
    CommonCommand,
    RuneActivateCommand,
    DartCommand,
    SentryCtrlCommand,
    // ---------- 关键下行 ----------
    GameStatus,
    GlobalUnitStatus,
    GlobalLogisticsStatus,
    Event,
    RobotDynamicStatus,
    RadarInfoToClient,
};

// 所有消息的公共基类：携带类型标签，便于 send() 与类型回调分派。
// 注意字段名为 message_type，避免与 MapClickCmd/MapClickInfo 的协议字段 type 冲突。
struct Message {
    explicit Message(MessageType kind) : message_type(kind) {}
    virtual ~Message() = default;

    Message(const Message &) = default;
    Message &operator=(const Message &) = default;

    MessageType message_type;
};

// 2.2.1 KeyboardMouseControl（上行，75Hz）。
struct KeyboardMouseControl final : Message {
    static constexpr MessageType kType = MessageType::KeyboardMouseControl;
    KeyboardMouseControl() : Message(kType) {}

    std::int32_t mouse_x = 0;            // 鼠标 x 轴移动速度
    std::int32_t mouse_y = 0;            // 鼠标 y 轴移动速度
    std::int32_t mouse_z = 0;            // 鼠标滚轮移动速度
    bool left_button_down = false;       // 左键是否按下
    bool right_button_down = false;      // 右键是否按下
    bool mid_button_down = false;        // 中键是否按下
    std::uint32_t keyboard_value = 0;    // 键盘按键位掩码（bit0-15）
};

// 2.2.2 CustomControl（上行，75Hz，最大 60 字节）。
struct CustomControl final : Message {
    static constexpr MessageType kType = MessageType::CustomControl;
    CustomControl() : Message(kType) {}

    std::string data;  // 原始自定义数据（<= 60 字节）
};

// 2.2.18 MapClickCmd（上行，触发式）。
struct MapClickCmd final : Message {
    static constexpr MessageType kType = MessageType::MapClickCmd;
    MapClickCmd() : Message(kType) {}

    std::uint32_t is_send_all = 0;   // 发送范围 0/1/2
    std::string robot_id;            // 目标机器人 ID 列表（固定 7 字节原始数据）
    std::uint32_t mode = 0;          // 标记类型 1-4
    std::uint32_t enemy_id = 0;      // 标定的对方 ID
    std::uint32_t ascii = 0;         // 自定义图标 ASCII 码
    std::uint32_t type = 0;          // 标记模式 1=地图 2=对方机器人
    float map_x = 0.0F;              // 地图坐标 X
    float map_y = 0.0F;              // 地图坐标 Y
};

// 2.2.21 AssemblyCommand（上行，触发式，最高 10Hz）。
struct AssemblyCommand final : Message {
    static constexpr MessageType kType = MessageType::AssemblyCommand;
    AssemblyCommand() : Message(kType) {}

    std::uint32_t operation = 0;   // 装配操作类型 0/1/2
    std::uint32_t difficulty = 0;  // 选中的装配难度
};

// 2.2.23 RobotPerformanceSelectionCommand（上行，触发式，最高 10Hz）。
struct RobotPerformanceSelectionCommand final : Message {
    static constexpr MessageType kType = MessageType::RobotPerformanceSelectionCommand;
    RobotPerformanceSelectionCommand() : Message(kType) {}

    std::uint32_t shooter = 0;         // 发射机构性能体系
    std::uint32_t chassis = 0;         // 底盘性能体系
    std::uint32_t sentry_control = 0;  // 哨兵控制方式
};

// 2.2.25 CommonCommand（上行，触发式，最高 10Hz）。
struct CommonCommand final : Message {
    static constexpr MessageType kType = MessageType::CommonCommand;
    CommonCommand() : Message(kType) {}

    std::uint32_t cmd_type = 0;  // 指令类型
    std::uint32_t param = 0;     // 参数
};

// 2.2.26 RuneActivateCommand（上行，触发式，最高 10Hz）。
struct RuneActivateCommand final : Message {
    static constexpr MessageType kType = MessageType::RuneActivateCommand;
    RuneActivateCommand() : Message(kType) {}

    std::uint32_t activate = 0;  // 1=开启
};

// 2.2.29 DartCommand（上行，触发式，最高 10Hz）。
struct DartCommand final : Message {
    static constexpr MessageType kType = MessageType::DartCommand;
    DartCommand() : Message(kType) {}

    std::uint32_t target_id = 0;     // 目标 ID
    bool open = false;               // 闸门开关
    bool launch_confirm = false;     // 是否确认发射
};

// 2.2.31 SentryCtrlCommand（上行，触发式，最高 10Hz）。
struct SentryCtrlCommand final : Message {
    static constexpr MessageType kType = MessageType::SentryCtrlCommand;
    SentryCtrlCommand() : Message(kType) {}

    std::uint32_t command_id = 0;  // 指令编号（0=无效）
};

// 2.2.3 GameStatus（下行，5Hz）。
struct GameStatus final : Message {
    static constexpr MessageType kType = MessageType::GameStatus;
    GameStatus() : Message(kType) {}

    std::uint32_t current_round = 0;
    std::uint32_t total_rounds = 0;
    std::uint32_t red_score = 0;
    std::uint32_t blue_score = 0;
    std::uint32_t current_stage = 0;
    std::int32_t stage_countdown_sec = 0;
    std::int32_t stage_elapsed_sec = 0;
    bool is_paused = false;
    std::uint32_t game_result = 0;
    std::uint32_t end_reason = 0;
};

// 2.2.4 GlobalUnitStatus（下行，1Hz）。
struct GlobalUnitStatus final : Message {
    static constexpr MessageType kType = MessageType::GlobalUnitStatus;
    GlobalUnitStatus() : Message(kType) {}

    std::uint32_t base_health = 0;
    std::uint32_t base_status = 0;
    std::uint32_t base_shield = 0;
    std::uint32_t outpost_R_health = 0;
    std::uint32_t outpost_R_status = 0;
    std::uint32_t enemy_base_health = 0;
    std::uint32_t enemy_base_status = 0;
    std::uint32_t enemy_base_shield = 0;
    std::uint32_t outpost_B_health = 0;
    std::uint32_t outpost_B_status = 0;
    std::vector<std::uint32_t> robot_health;  // 己方 1/3/4/7 + 对方 1/3/4/7
    std::vector<std::int32_t> robot_bullets;  // 己方剩余累计发弹量
    std::uint32_t total_damage_ally = 0;
    std::uint32_t total_damage_enemy = 0;
    std::uint32_t total_CP_ally = 0;
    std::uint32_t total_CP_enemy = 0;
};

// 2.2.5 GlobalLogisticsStatus（下行，1Hz）。
struct GlobalLogisticsStatus final : Message {
    static constexpr MessageType kType = MessageType::GlobalLogisticsStatus;
    GlobalLogisticsStatus() : Message(kType) {}

    std::uint32_t remaining_economy = 0;
    std::uint64_t total_economy_obtained = 0;
    std::uint32_t tech_level = 0;
    std::uint32_t encryption_level = 0;
};

// 2.2.7 Event（下行，触发式）。
struct Event final : Message {
    static constexpr MessageType kType = MessageType::Event;
    Event() : Message(kType) {}

    std::int32_t event_id = 0;
    std::string param;  // 事件参数（含义随 event_id 变化）
};

// 2.2.11 RobotDynamicStatus（下行，10Hz）。
struct RobotDynamicStatus final : Message {
    static constexpr MessageType kType = MessageType::RobotDynamicStatus;
    RobotDynamicStatus() : Message(kType) {}

    std::uint32_t current_health = 0;
    float current_heat = 0.0F;
    float last_projectile_fire_rate = 0.0F;
    std::uint32_t reserved = 0;
    std::uint32_t current_buffer_energy = 0;
    std::uint32_t current_experience = 0;
    std::uint32_t experience_for_upgrade = 0;
    std::uint32_t total_projectiles_fired = 0;
    std::uint32_t remaining_ammo = 0;
    bool is_out_of_combat = false;
    std::uint32_t out_of_combat_countdown = 0;
    bool can_remote_heal = false;
    bool can_remote_ammo = false;
};

// 2.2.19 雷达单个机器人信息。
struct RadarSingleRobotInfo {
    std::uint32_t target_pos_x = 0;   // cm
    std::uint32_t target_pos_y = 0;   // cm
    std::uint32_t is_high_light = 0;  // 0=否 1=是 2=是但定位离线
};

// 2.2.19 RadarInfoToClient（下行，触发式），8 台机器人位置。
struct RadarInfoToClient final : Message {
    static constexpr MessageType kType = MessageType::RadarInfoToClient;
    RadarInfoToClient() : Message(kType) {}

    std::vector<RadarSingleRobotInfo> robots_info;
};

}  // namespace rm2027
