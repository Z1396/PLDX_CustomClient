// message_codec.cpp：SDK 内部的 topic 映射与 protobuf 上行编码。
//
// 复用仓库生成的 messages.pb（Lite 运行时），不复制协议定义；下行解码与字段 JSON 见
// message_codec_decode.cpp。
// 本文件实现的内部接口。
#include "message_codec.hpp"
// protoc 生成的 protobuf Lite 消息类；字段编号与类型以 .proto 为准，本文件只做同名映射。
#include <messages.pb.h>

// std::array：编译期固定长度 topic 表。
#include <array>
// std::uint16_t：IsUpstream 中使用的枚举底层宽度。
#include <cstdint>
// 以下标准头在本编译单元未直接使用；保留既有 include 列表与顺序，避免影响编译环境。
#include <limits>
#include <sstream>
// std::move：错误文本等辅助操作的潜在移动语义。
#include <utility>

// SDK 内部编解码命名空间。
namespace rm2027::internal {
// 匿名命名空间：映射表只在本编译单元可见，避免导出额外符号。
namespace {

// topic 与消息类型的对应项；topic 即 proto 的 message 名，`std::string_view` 指向字面量，无需释放。
struct TopicEntry {
    // 原生枚举中的运行时类型标签。
    MessageType type;
    // 指向静态字符串字面量的 MQTT topic，不拥有内存。
    std::string_view topic;
};

// 顺序与 messages.hpp 的枚举一致，便于人工核对；共 9 条上行与 6 条关键下行。
constexpr std::array<TopicEntry, 15> kTopics{{
        // 上行：键鼠控制。
        {MessageType::KeyboardMouseControl, "KeyboardMouseControl"},
        // 上行：自定义原始字节通道。
        {MessageType::CustomControl, "CustomControl"},
        // 上行：地图点击/标记。
        {MessageType::MapClickCmd, "MapClickCmd"},
        // 上行：装配指令。
        {MessageType::AssemblyCommand, "AssemblyCommand"},
        // 上行：机器人性能体系选择。
        {MessageType::RobotPerformanceSelectionCommand, "RobotPerformanceSelectionCommand"},
        // 上行：通用指令。
        {MessageType::CommonCommand, "CommonCommand"},
        // 上行：能量机关激活。
        {MessageType::RuneActivateCommand, "RuneActivateCommand"},
        // 上行：飞镖控制。
        {MessageType::DartCommand, "DartCommand"},
        // 上行：哨兵控制。
        {MessageType::SentryCtrlCommand, "SentryCtrlCommand"},
        // 下行：比赛状态。
        {MessageType::GameStatus, "GameStatus"},
        // 下行：全局单位状态。
        {MessageType::GlobalUnitStatus, "GlobalUnitStatus"},
        // 下行：全局后勤状态。
        {MessageType::GlobalLogisticsStatus, "GlobalLogisticsStatus"},
        // 下行：裁判事件。
        {MessageType::Event, "Event"},
        // 下行：本车实时动态状态。
        {MessageType::RobotDynamicStatus, "RobotDynamicStatus"},
        // 下行：雷达机器人位置。
        {MessageType::RadarInfoToClient, "RadarInfoToClient"},
// 编解码分派表结束。
}};

}  // namespace

/**
 * @brief 取消息类型对应的 MQTT topic（即 proto 消息名）。
 * @param type 消息类型。
 * @return 对应的 topic；类型未登记时返回空 string_view（调用方需自行判空）。
 * @note 表仅 15 项，线性扫描足够，无需额外索引结构。
 */
std::string_view TopicOf(const MessageType type) {
    // 顺序扫描静态表；每项只读，可由任意线程并发调用。
    for (const auto &entry : kTopics) {
        // 找到枚举值相同的项后立即返回其静态 topic。
        if (entry.type == type) {
            // string_view 复制仅含指针和长度，不分配字符串。
            return entry.topic;
        }
    }
    // 未登记类型返回空视图，不抛异常；调用方必须按空 topic 拒绝发送/订阅。
    return {};
}

/**
 * @brief 由 topic 反查消息类型（下行分发与 C ABI 的 send_json 入口都走这里）。
 * @param topic MQTT topic / proto 消息名，要求精确匹配。
 * @param type 输出参数，命中时写入。
 * @return 命中返回 true；未登记时返回 false，且不改动 type。
 */
bool TypeFromTopic(const std::string_view topic, MessageType &type) {
    // 逐项目视比较 topic；string_view 比较同时校验长度与字节内容。
    for (const auto &entry : kTopics) {
        // 仅在精确匹配时写输出参数，避免未命中时改变调用方的探测值。
        if (entry.topic == topic) {
            // 写入与 proto 消息名对应的内部类型标签。
            type = entry.type;
            // 命中后提前结束扫描。
            return true;
        }
    }
    // 未识别的 topic 不修改 type，由调用方决定忽略、计数或回调空 JSON。
    return false;
}

/**
 * @brief 判断类型是否属于 Client -> Server 的上行消息。
 * @return type 的枚举值不超 SentryCtrlCommand（即前 9 条）时为 true。
 * @note 依赖 MessageType 的枚举取值顺序，而不是 kTopics 表；改动枚举顺序会直接影响判定结果。
 */
bool IsUpstream(const MessageType type) {
    // 依赖公开枚举前九项连续且哨兵指令为最后一项上行；未知的小枚举值也会通过此判断。
    return static_cast<std::uint16_t>(type) <= static_cast<std::uint16_t>(MessageType::SentryCtrlCommand);
}

// 判断类型是否在 kTopics 中登记（编码/解码均可支持的类型集合）。
bool IsKnownType(const MessageType type) {
    // 只读遍历所有已登记 topic。
    for (const auto &entry : kTopics) {
        // 任一枚举值匹配即说明类型已知。
        if (entry.type == type) {
            // 无需继续查找，立即返回。
            return true;
        }
    }
    // 未出现在静态表中的类型按未知处理。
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
    // 先清空输出，防止序列化失败后调用方误用上一次遗留的负载。
    payload.clear();
    // 按基类中的类型标签选择具体派生消息；调用方必须保证对象实际类型匹配。
    switch (message.message_type) {
        // 键鼠控制：映射三个有符号轴、三个按键布尔量和键盘位掩码。
        case MessageType::KeyboardMouseControl: {
            // 向下转型读取具体字段；引用不转移所有权。
            const auto &m = static_cast<const KeyboardMouseControl &>(message);
            // 构造 protobuf 消息，生成类负责字段编号和未知字段序列化。
            ::KeyboardMouseControl pb;
            // mouse_x -> 同名 proto 字段，表示 X 轴移动。
            pb.set_mouse_x(m.mouse_x);
            // mouse_y -> 同名 proto 字段，表示 Y 轴移动。
            pb.set_mouse_y(m.mouse_y);
            // mouse_z -> 同名 proto 字段，表示滚轮移动。
            pb.set_mouse_z(m.mouse_z);
            // 左键状态映射到 left_button_down。
            pb.set_left_button_down(m.left_button_down);
            // 右键状态映射到 right_button_down。
            pb.set_right_button_down(m.right_button_down);
            // 中键状态映射到 mid_button_down。
            pb.set_mid_button_down(m.mid_button_down);
            // 键盘按键位掩码映射到 keyboard_value，不拆成逐键字段。
            pb.set_keyboard_value(m.keyboard_value);
            // 直接序列化到输出字符串并返回是否成功；成功/失败都立即结束本分支。
            return pb.SerializeToString(&payload);
        }
        // 自定义控制：data 在 proto 中是 bytes，可包含 NUL。
        case MessageType::CustomControl: {
            // 取得 CustomControl 的具体字段视图。
            const auto &m = static_cast<const CustomControl &>(message);
            // 创建对应的 protobuf 消息。
            ::CustomControl pb;
            // 原样复制字节串，不做十六进制解码；JSON 入口已先完成解码。
            pb.set_data(m.data);
            // 序列化并直接返回结果。
            return pb.SerializeToString(&payload);
        }
        // 地图点击指令：数值字段按公开结构体类型映射，坐标为 float。
        case MessageType::MapClickCmd: {
            // 取得地图指令派生对象。
            const auto &m = static_cast<const MapClickCmd &>(message);
            // 创建 protobuf 地图指令。
            ::MapClickCmd pb;
            // is_send_all 是 uint32 协议值（不是 bool），直接映射。
            pb.set_is_send_all(m.is_send_all);
            // robot_id 是协议规定的 7 字节原始数据（bytes），C ABI 侧以十六进制字符串传入，这里原样拷贝。
            pb.set_robot_id(m.robot_id);
            // mode -> 同名 proto 字段，表示标记类型。
            pb.set_mode(m.mode);
            // enemy_id -> 同名 proto 字段，表示标定对方 ID。
            pb.set_enemy_id(m.enemy_id);
            // ascii -> 同名 proto 字段，承载自定义图标 ASCII 码。
            pb.set_ascii(m.ascii);
            // type -> 同名 proto 字段；注意基类类型标签叫 message_type，避免了命名冲突。
            pb.set_type(m.type);
            // map_x -> 同名 float 字段，不做坐标换算。
            pb.set_map_x(m.map_x);
            // map_y -> 同名 float 字段，不做坐标换算。
            pb.set_map_y(m.map_y);
            // 返回序列化结果。
            return pb.SerializeToString(&payload);
        }
        // 装配指令：操作码与难度码两个 uint32 字段。
        case MessageType::AssemblyCommand: {
            // 取得装配指令对象。
            const auto &m = static_cast<const AssemblyCommand &>(message);
            // 创建 protobuf 装配指令。
            ::AssemblyCommand pb;
            // operation -> 同名 proto 字段。
            pb.set_operation(m.operation);
            // difficulty -> 同名 proto 字段。
            pb.set_difficulty(m.difficulty);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 机器人性能体系选择：三个独立性能/控制选项。
        case MessageType::RobotPerformanceSelectionCommand: {
            // 取得性能选择消息。
            const auto &m = static_cast<const RobotPerformanceSelectionCommand &>(message);
            // 创建对应 protobuf 消息。
            ::RobotPerformanceSelectionCommand pb;
            // shooter -> 发射机构性能体系。
            pb.set_shooter(m.shooter);
            // chassis -> 底盘性能体系。
            pb.set_chassis(m.chassis);
            // sentry_control -> 哨兵控制方式。
            pb.set_sentry_control(m.sentry_control);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 通用指令：指令类型和参数均按 uint32 透传。
        case MessageType::CommonCommand: {
            // 取得通用指令对象。
            const auto &m = static_cast<const CommonCommand &>(message);
            // 创建 protobuf 通用指令。
            ::CommonCommand pb;
            // cmd_type -> 同名 proto 字段，具体语义由协议定义。
            pb.set_cmd_type(m.cmd_type);
            // param -> 同名 proto 字段，不在 SDK 内解释。
            pb.set_param(m.param);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 能量机关激活指令。
        case MessageType::RuneActivateCommand: {
            // 取得能量机关消息。
            const auto &m = static_cast<const RuneActivateCommand &>(message);
            // 创建 protobuf 激活指令。
            ::RuneActivateCommand pb;
            // activate 保持 uint32，而非转换成 bool，以保留协议取值。
            pb.set_activate(m.activate);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 飞镖控制：目标 ID 与两个布尔控制量。
        case MessageType::DartCommand: {
            // 取得飞镖指令对象。
            const auto &m = static_cast<const DartCommand &>(message);
            // 创建 protobuf 飞镖指令。
            ::DartCommand pb;
            // target_id -> 同名 proto 字段。
            pb.set_target_id(m.target_id);
            // open -> 闸门开关。
            pb.set_open(m.open);
            // launch_confirm -> 是否确认发射。
            pb.set_launch_confirm(m.launch_confirm);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 哨兵控制：只有一个指令编号。
        case MessageType::SentryCtrlCommand: {
            // 取得哨兵指令对象。
            const auto &m = static_cast<const SentryCtrlCommand &>(message);
            // 创建 protobuf 哨兵指令。
            ::SentryCtrlCommand pb;
            // command_id -> 同名 proto 字段，0 的业务含义由协议约定。
            pb.set_command_id(m.command_id);
            // 序列化并返回。
            return pb.SerializeToString(&payload);
        }
        // 未支持的消息类型返回空。
        default:
            // 下行或未知类型不在上行编码白名单内，跳出 switch 统一报错。
            break;
    }
    // 走到这里是下行类型或未登记类型：本函数只负责上行，交由调用方按"不支持"处理。
    error = "该消息类型不支持上行编码";
    // 明确返回失败；payload 已在函数入口清空。
    return false;
}


}  // namespace rm2027::internal
