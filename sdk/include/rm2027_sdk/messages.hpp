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
    // 键鼠控制；75Hz 上限。
    KeyboardMouseControl = 1,
    // 自定义控制通道；原始字节由双方电控约定。
    CustomControl,
    // 地图点击/标记指令。
    MapClickCmd,
    // 英雄/重装装配指令。
    AssemblyCommand,
    // 机器人性能体系选择。
    RobotPerformanceSelectionCommand,
    // 通用指令（确认复活、兑换等）。
    CommonCommand,
    // 能量机关激活。
    RuneActivateCommand,
    // 飞镖控制。
    DartCommand,
    // 哨兵控制指令。
    SentryCtrlCommand,
    // ---------- 关键下行 ----------
    // 比赛阶段、比分与倒计时。
    GameStatus,
    // 全局建筑与机器人血量。
    GlobalUnitStatus,
    // 经济与科技等级。
    GlobalLogisticsStatus,
    // 裁判系统事件。
    Event,
    // 本车实时血量、热量、弹量等。
    RobotDynamicStatus,
    // 雷达机器人位置。
    RadarInfoToClient,
};

// 所有消息的公共基类：携带类型标签，便于 send() 与类型回调分派。
// 注意字段名为 message_type，避免与 MapClickCmd/MapClickInfo 的协议字段 type 冲突。
struct Message {
    // 由派生消息在构造时传入自己的类型标签。
    explicit Message(MessageType kind) : message_type(kind) {}
    // 多态基类必须有虚析构，才能通过 unique_ptr<Message> 正确释放派生对象。
    virtual ~Message() = default;

    // 消息允许拷贝，便于测试或调用方缓存；序列化发送仍推荐移动以避免复制。
    Message(const Message &) = default;
    // 允许默认拷贝赋值。
    Message &operator=(const Message &) = default;

    // 运行时类型标签，供 Client::send 和回调分派使用。
    MessageType message_type;
};

// 2.2.1 KeyboardMouseControl（上行，75Hz）。
struct KeyboardMouseControl final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::KeyboardMouseControl;
    // 构造时把类型写入基类。
    KeyboardMouseControl() : Message(kType) {}

    // 鼠标 x 轴移动速度
    std::int32_t mouse_x = 0;
    // 鼠标 y 轴移动速度
    std::int32_t mouse_y = 0;
    // 鼠标滚轮移动速度
    std::int32_t mouse_z = 0;
    // 左键是否按下
    bool left_button_down = false;
    // 右键是否按下
    bool right_button_down = false;
    // 中键是否按下
    bool mid_button_down = false;
    // 键盘按键位掩码（bit0-15）
    std::uint32_t keyboard_value = 0;
};

// 2.2.2 CustomControl（上行，75Hz，最大 60 字节）。
struct CustomControl final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::CustomControl;
    // 构造时把类型写入基类。
    CustomControl() : Message(kType) {}

    // 原始自定义数据（<= 60 字节）
    std::string data;
};

// 2.2.18 MapClickCmd（上行，触发式）。
struct MapClickCmd final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::MapClickCmd;
    // 构造时把类型写入基类。
    MapClickCmd() : Message(kType) {}

    // 发送范围 0/1/2
    std::uint32_t is_send_all = 0;
    // 目标机器人 ID 列表（固定 7 字节原始数据）
    std::string robot_id;
    // 标记类型 1-4
    std::uint32_t mode = 0;
    // 标定的对方 ID
    std::uint32_t enemy_id = 0;
    // 自定义图标 ASCII 码
    std::uint32_t ascii = 0;
    // 标记模式 1=地图 2=对方机器人
    std::uint32_t type = 0;
    // 地图坐标 X
    float map_x = 0.0F;
    // 地图坐标 Y
    float map_y = 0.0F;
};

// 2.2.21 AssemblyCommand（上行，触发式，最高 10Hz）。
struct AssemblyCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::AssemblyCommand;
    // 构造时把类型写入基类。
    AssemblyCommand() : Message(kType) {}

    // 装配操作类型 0/1/2
    std::uint32_t operation = 0;
    // 选中的装配难度
    std::uint32_t difficulty = 0;
};

// 2.2.23 RobotPerformanceSelectionCommand（上行，触发式，最高 10Hz）。
struct RobotPerformanceSelectionCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::RobotPerformanceSelectionCommand;
    // 构造时把类型写入基类。
    RobotPerformanceSelectionCommand() : Message(kType) {}

    // 发射机构性能体系
    std::uint32_t shooter = 0;
    // 底盘性能体系
    std::uint32_t chassis = 0;
    // 哨兵控制方式
    std::uint32_t sentry_control = 0;
};

// 2.2.25 CommonCommand（上行，触发式，最高 10Hz）。
struct CommonCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::CommonCommand;
    // 构造时把类型写入基类。
    CommonCommand() : Message(kType) {}

    // 指令类型
    std::uint32_t cmd_type = 0;
    // 参数
    std::uint32_t param = 0;
};

// 2.2.26 RuneActivateCommand（上行，触发式，最高 10Hz）。
struct RuneActivateCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::RuneActivateCommand;
    // 构造时把类型写入基类。
    RuneActivateCommand() : Message(kType) {}

    // 1=开启
    std::uint32_t activate = 0;
};

// 2.2.29 DartCommand（上行，触发式，最高 10Hz）。
struct DartCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::DartCommand;
    // 构造时把类型写入基类。
    DartCommand() : Message(kType) {}

    // 目标 ID
    std::uint32_t target_id = 0;
    // 闸门开关
    bool open = false;
    // 是否确认发射
    bool launch_confirm = false;
};

// 2.2.31 SentryCtrlCommand（上行，触发式，最高 10Hz）。
struct SentryCtrlCommand final : Message {
    // 消息类型枚举值。
    static constexpr MessageType kType = MessageType::SentryCtrlCommand;
    // 构造时把类型写入基类。
    SentryCtrlCommand() : Message(kType) {}

    // 指令编号（0=无效）
    std::uint32_t command_id = 0;
};

// 2.2.3 GameStatus（下行，5Hz）。
struct GameStatus final : Message {
    // 本消息对应的类型标签，供 on<T> 注册和 encode/decode 分派。
    static constexpr MessageType kType = MessageType::GameStatus;
    // 默认构造时自动写入 GameStatus 标签。
    GameStatus() : Message(kType) {}

    // 当前局数。
    std::uint32_t current_round = 0;
    // 总局数。
    std::uint32_t total_rounds = 0;
    // 红方比分。
    std::uint32_t red_score = 0;
    // 蓝方比分。
    std::uint32_t blue_score = 0;
    // 比赛阶段码（0 未开始、1 准备、2 自检、3 五秒倒计时、4 比赛中、5 结算）。
    std::uint32_t current_stage = 0;
    // 当前阶段剩余秒数；协议为有符号数。
    std::int32_t stage_countdown_sec = 0;
    // 当前阶段已经过秒数。
    std::int32_t stage_elapsed_sec = 0;
    // 比赛是否暂停。
    bool is_paused = false;
    // 比赛结果码，具体含义由裁判系统协议定义。
    std::uint32_t game_result = 0;
    // 比赛结束原因码。
    std::uint32_t end_reason = 0;
};

// 2.2.4 GlobalUnitStatus（下行，1Hz）。
struct GlobalUnitStatus final : Message {
    // 全局建筑/机器人状态消息标签。
    static constexpr MessageType kType = MessageType::GlobalUnitStatus;
    // 默认构造并设置类型标签。
    GlobalUnitStatus() : Message(kType) {}

    // 己方基地当前血量。
    std::uint32_t base_health = 0;
    // 己方基地状态码。
    std::uint32_t base_status = 0;
    // 己方基地护盾值。
    std::uint32_t base_shield = 0;
    // 对方前哨站血量（字段名中的 R 沿用协议命名）。
    std::uint32_t outpost_R_health = 0;
    // 对方前哨站状态码。
    std::uint32_t outpost_R_status = 0;
    // 对方基地血量。
    std::uint32_t enemy_base_health = 0;
    // 对方基地状态码。
    std::uint32_t enemy_base_status = 0;
    // 对方基地护盾值。
    std::uint32_t enemy_base_shield = 0;
    // 己方前哨站血量（字段名中的 B 沿用协议命名）。
    std::uint32_t outpost_B_health = 0;
    // 己方前哨站状态码。
    std::uint32_t outpost_B_status = 0;
    // 己方 1/3/4/7 + 对方 1/3/4/7 的机器人血量，顺序由协议数组约定。
    std::vector<std::uint32_t> robot_health;
    // 己方对应机器人的剩余累计发弹量。
    std::vector<std::int32_t> robot_bullets;
    // 己方造成的总伤害。
    std::uint32_t total_damage_ally = 0;
    // 对方造成的总伤害。
    std::uint32_t total_damage_enemy = 0;
    // 己方累计控制点数。
    std::uint32_t total_CP_ally = 0;
    // 对方累计控制点数。
    std::uint32_t total_CP_enemy = 0;
};

// 2.2.5 GlobalLogisticsStatus（下行，1Hz）。
struct GlobalLogisticsStatus final : Message {
    // 全局后勤状态消息标签。
    static constexpr MessageType kType = MessageType::GlobalLogisticsStatus;
    // 默认构造并写入类型标签。
    GlobalLogisticsStatus() : Message(kType) {}

    // 当前可用经济。
    std::uint32_t remaining_economy = 0;
    // 累计获得的经济总量；64 位避免长时间比赛溢出。
    std::uint64_t total_economy_obtained = 0;
    // 己方科技等级。
    std::uint32_t tech_level = 0;
    // 己方加密等级。
    std::uint32_t encryption_level = 0;
};

// 2.2.7 Event（下行，触发式）。
struct Event final : Message {
    // 裁判事件消息标签。
    static constexpr MessageType kType = MessageType::Event;
    // 默认构造并写入类型标签。
    Event() : Message(kType) {}

    // 事件编号；不同编号对应不同判罚/事件类型。
    std::int32_t event_id = 0;
    // 事件参数（含义随 event_id 变化），可能是文本或序列化后的参数内容。
    std::string param;
};

// 2.2.11 RobotDynamicStatus（下行，10Hz）。
struct RobotDynamicStatus final : Message {
    // 本车实时动态状态消息标签。
    static constexpr MessageType kType = MessageType::RobotDynamicStatus;
    // 默认构造并写入类型标签。
    RobotDynamicStatus() : Message(kType) {}

    // 当前血量。
    std::uint32_t current_health = 0;
    // 当前热量；协议单位与热量上限由机器人/裁判系统定义。
    float current_heat = 0.0F;
    // 最近一次弹丸射速。
    float last_projectile_fire_rate = 0.0F;
    // 协议保留字段，原值透传，不赋予业务含义。
    std::uint32_t reserved = 0;
    // 当前缓冲能量。
    std::uint32_t current_buffer_energy = 0;
    // 当前经验值。
    std::uint32_t current_experience = 0;
    // 升级所需经验值。
    std::uint32_t experience_for_upgrade = 0;
    // 累计已发射弹丸数。
    std::uint32_t total_projectiles_fired = 0;
    // 剩余发弹量。
    std::uint32_t remaining_ammo = 0;
    // 是否处于脱战状态。
    bool is_out_of_combat = false;
    // 脱战倒计时。
    std::uint32_t out_of_combat_countdown = 0;
    // 是否允许远程回血。
    bool can_remote_heal = false;
    // 是否允许远程补给弹药。
    bool can_remote_ammo = false;
};

// 2.2.19 雷达单个机器人信息。
struct RadarSingleRobotInfo {
    // 目标 X 坐标，单位 cm；场地坐标原点与方向由雷达协议约定。
    std::uint32_t target_pos_x = 0;
    // 目标 Y 坐标，单位 cm。
    std::uint32_t target_pos_y = 0;
    // 高亮状态：0=否，1=是，2=是但定位离线。
    std::uint32_t is_high_light = 0;
};

// 2.2.19 RadarInfoToClient（下行，触发式），8 台机器人位置。
struct RadarInfoToClient final : Message {
    // 雷达位置消息标签。
    static constexpr MessageType kType = MessageType::RadarInfoToClient;
    // 默认构造并写入类型标签。
    RadarInfoToClient() : Message(kType) {}

    // 机器人位置列表；2027 标准通常为 8 条，顺序与雷达协议数组一致。
    std::vector<RadarSingleRobotInfo> robots_info;
};

}  // namespace rm2027
