// message_metadata.cpp：32 条消息元数据的唯一静态定义。
//
// 下游：protocol_stats（运行期统计快照）、timed_state（超时窗口推导）、协议调试页都从这里
// 取同一份表，避免方向/频率出现两份定义。
// 关键约束：顺序必须与 proto/messages.proto 的 message 声明顺序一致（先 9 上行、后 23 下行），
// 条数由 static_assert 在编译期守护；本表不是 MQTT 订阅表，订阅仍以 mqtt_router.cpp 为准。
#include "protocol/message_metadata.hpp"
#include <array>

// 协议元数据所属命名空间。
namespace RoboGo::protocol {
// 匿名命名空间：静态表与索引别名只在本编译单元内可见。
namespace {

// 表项的局部别名：用得比枚举全名短，让每行元数据仍能保持单行可读。
// 上行方向别名，供前 9 条客户端发送消息使用。
constexpr MessageDirection kUp = MessageDirection::Upstream;
// 下行方向别名，供后 23 条服务器推送消息使用。
constexpr MessageDirection kDown = MessageDirection::Downstream;
// 客户端已实现发送入口的集成状态。
constexpr ClientUsage kSend = ClientUsage::SendEntry;
// 客户端已订阅并接收的下行集成状态。
constexpr ClientUsage kRecv = ClientUsage::DownlinkReceive;

// 顺序与 proto/messages.proto 的 message 声明顺序一致：先 9 条上行，再 23 条下行。
// 每个表项按 MessageMetadata 的声明顺序聚合初始化：
// topic / direction / hz / max_hz / triggered / field_summary / client_usage。
// triggered 为 true 的项没有固定周期，hz 与 max_hz 都写 0（timed_state 据此不判自然过期）。
constexpr std::array<MessageMetadata, kMessageMetadataCount> kMessageMetadata{{
        // ---------- 上行（Client -> Server） ----------
        // 键鼠控制：周期 75Hz，字段摘要只描述本客户端使用的位宽。
        {"KeyboardMouseControl", kUp, 75.0, 75.0, false, "鼠标位移/按键位掩码 bit0-15", kSend},
        // 自定义控制：周期 75Hz，发送长度另由 outgoing_validator 校验。
        {"CustomControl", kUp, 75.0, 75.0, false, "最大 60 字节自定义数据", kSend},
        // 地图点击指令：触发式；两个频率字段均为 0，表示本表未登记固定周期和频率上限。
        {"MapClickCmd", kUp, 0.0, 0.0, true, "地图标记范围/机器人ID/类型/坐标", kSend},
        // 装配指令：触发式发送，发送侧限频上限 10Hz。
        {"AssemblyCommand", kUp, 0.0, 10.0, true, "装配操作类型与难度", kSend},
        // 机器人性能选型指令：触发式发送，限频上限 10Hz。
        {"RobotPerformanceSelectionCommand", kUp, 0.0, 10.0, true,
         // 发射机构选型元数据项结束。
         "发射机构/底盘/哨兵选型", kSend},
        // 通用指令：触发式发送，具体指令语义需结合字段值与协议确认。
        {"CommonCommand", kUp, 0.0, 10.0, true, "指令类型与参数", kSend},
        // 能量机关激活指令：触发式发送，activate 固定值来自现有协议摘要。
        {"RuneActivateCommand", kUp, 0.0, 10.0, true, "activate 固定为 1", kSend},
        // 飞镖控制指令：目标选择、闸门和发射确认共用该消息。
        {"DartCommand", kUp, 0.0, 10.0, true, "飞镖目标/闸门/确认发射", kSend},
        // 哨兵控制指令：触发式发送，结果由 SentryCtrlResult 异步回执。
        {"SentryCtrlCommand", kUp, 0.0, 10.0, true, "哨兵指令编号", kSend},

        // ---------- 下行（Server -> Client） ----------
        // 比赛全局状态：5Hz 周期推送。
        {"GameStatus", kDown, 5.0, 5.0, false, "阶段/比分/倒计时/结束原因", kRecv},
        // 全局单位状态：1Hz，包含建筑与机器人血量及阵地控制。
        {"GlobalUnitStatus", kDown, 1.0, 1.0, false, "基地/前哨/机器人血量与阵地控制", kRecv},
        // 全局后勤状态：1Hz，包含经济与科技/加密等级。
        {"GlobalLogisticsStatus", kDown, 1.0, 1.0, false, "经济/科技等级/加密等级", kRecv},
        // 全局特殊机制：1Hz，机制 ID 与时间数组的逐项对应需以协议为准。
        {"GlobalSpecialMechanism", kDown, 1.0, 1.0, false, "生效机制 ID 与剩余时间", kRecv},
        // 比赛事件：触发式，无固定周期，接收侧需处理 QoS1 重投。
        {"Event", kDown, 0.0, 0.0, true, "事件编号与字符串参数", kRecv},
        // 机器人受伤统计：1Hz，按单次存活累计。
        {"RobotInjuryStat", kDown, 1.0, 1.0, false, "单次存活受伤明细与击杀者", kRecv},
        // 复活状态：1Hz，包含读条和复活方式相关字段。
        {"RobotRespawnStatus", kDown, 1.0, 1.0, false, "复活读条/免费复活/金币复活", kRecv},
        // 机器人静态状态：1Hz，提供兵种、阵营判断与基础属性。
        {"RobotStaticStatus", kDown, 1.0, 1.0, false, "机器人静态属性与性能体系", kRecv},
        // 机器人动态状态：10Hz，是 HUD 实时数值的主要来源。
        {"RobotDynamicStatus", kDown, 10.0, 10.0, false, "血量/热量/经验/发弹量", kRecv},
        // 模块状态：1Hz；末位 modular_42mm 是安装权限而非在线状态。
        {"RobotModuleStatus", kDown, 1.0, 1.0, false, "各模块在线状态", kRecv},
        // 机器人位置：1Hz；yaw 已注明正北为 0 度，X/Y/Z 单位和原点需作者确认。
        {"RobotPosition", kDown, 1.0, 1.0, false, "世界坐标与朝向", kRecv},
        // 增益状态：获得时触发并周期续期，因此标记为触发式。
        {"Buff", kDown, 1.0, 1.0, true, "增益类型/等级/剩余时间", kRecv},
        // 判罚信息：触发式，无固定周期。
        {"PenaltyInfo", kDown, 0.0, 0.0, true, "判罚类型与受罚时长", kRecv},
        // 哨兵路径规划：触发式，路径点数量与编码方式由 handler 原样保存。
        {"RobotPathPlanInfo", kDown, 0.0, 0.0, true, "哨兵意图与 49 点路径增量", kRecv},
        // 地图点击同步：触发式，回传操作手标记。
        {"MapClickInfo", kDown, 0.0, 0.0, true, "地图标记范围/类型/坐标", kRecv},
        // 雷达目标：触发式；nested/flat 线上格式存在歧义，实机格式需抓包确认。
        {"RadarInfoToClient", kDown, 0.0, 0.0, true, "8 目标位置与特殊标识", kRecv},
        // 自定义字节块：50Hz；300 字节上限对应 2.4kbit 的协议口径。
        {"CustomByteBlock", kDown, 50.0, 50.0, false, "2.4 kbit 自定义数据流", kRecv},
        // 科技核心运动状态：1Hz，包含装配与运动阶段信息。
        {"TechCoreMotionStateSync", kDown, 1.0, 1.0, false, "核心状态/装配难度/剩余时长", kRecv},
        // 性能选型同步：1Hz，作为服务器权威回显。
        {"RobotPerformanceSelectionSync", kDown, 1.0, 1.0, false, "性能体系与哨兵控制方式", kRecv},
        // 能量机关状态：1Hz，包含灯臂数和平均环数。
        {"RuneStatusSync", kDown, 1.0, 1.0, false, "能量机关状态/灯臂/平均环数", kRecv},
        // 哨兵状态同步：1Hz，包含姿态与强化标志。
        {"SentryStatusSync", kDown, 1.0, 1.0, false, "哨兵姿态/弱化/强化", kRecv},
        // 飞镖目标选择同步：1Hz，包含目标和闸门状态。
        {"DartSelectTargetStatusSync", kDown, 1.0, 1.0, false, "飞镖目标与闸门状态", kRecv},
        // 哨兵指令结果：触发式，与已提交指令通过 command_id 关联。
        {"SentryCtrlResult", kDown, 0.0, 0.0, true, "指令编号与结果码", kRecv},
// 元数据表结束。
}};

// 编译期契约：增删 proto 消息时这里必须同步，否则直接编译失败而不是运行期错位。
static_assert(kMessageMetadata.size() == kMessageMetadataCount,
              // 参数续行：元数据表数量契约说明。
              "消息元数据必须恰好 32 条（9 上行 + 23 下行）");

}  // namespace

/**
 * @brief 返回整张元数据表。
 * @return 指向静态存储的只读视图，生命周期与程序等长，调用方无需释放。
 * @note 表本身是 constexpr，索引即“协议序号”，protocol_stats 与 timed_state 用同一索引对齐。
 */
std::span<const MessageMetadata> AllMessageMetadata() {
    // 由静态数组隐式构造只读 span，不复制表项。
    return kMessageMetadata;
}

/**
 * @brief 按 topic 名查找元数据。
 * @param topic 线上协议名。
 * @return 命中返回指向静态表项的指针；未命中返回 nullptr。
 * @note 线性扫描 32 项，调用频率在主线程/低频路径，无需建哈希表。
 */
const MessageMetadata *FindMessageMetadata(const std::string_view topic) {
    // 按协议声明顺序遍历全部表项，使用 string_view 避免构造临时 std::string。
    for (const MessageMetadata &metadata : kMessageMetadata) {
        // topic 必须逐字节精确匹配；大小写和命名空间差异都不会被忽略。
        if (metadata.topic == topic) {
            // 取静态表项地址返回，调用方不得释放或通过 const 指针修改。
            return &metadata;
        }
    }
    // 遍历结束仍未命中：返回空指针，由调用方区分未知消息。
    return nullptr;
}

/**
 * @brief 返回消息方向的中文短文本。
 * @param direction 元数据中的方向枚举。
 * @return Upstream 返回“上行”，其余值沿用“下行”兜底。
 * @note 返回字符串字面量视图，调用方不需要管理内存。
 */
std::string_view ToString(const MessageDirection direction) {
    // 仅 Upstream 映射为上行，其余枚举值沿用既有下行显示兜底。
    return direction == MessageDirection::Upstream ? "上行" : "下行";
}

/**
 * @brief 返回客户端集成状态的中文短文本。
 * @param usage 发送、接收或有意未订阅状态。
 * @return 指向静态字符串字面量的视图；未登记枚举值返回“未知”。
 */
std::string_view ToString(const ClientUsage usage) {
    // 按集成状态逐项返回固定中文文本。
    switch (usage) {
        // 已实现上行发送入口的消息。
        case ClientUsage::SendEntry:
            // 发送入口类型返回对应文案。
            return "已实现发送入口";
        // 已实现下行接收与处理的消息。
        case ClientUsage::DownlinkReceive:
            // 仅下行接收类型返回对应文案。
            return "仅下行接收";
        // 已知但客户端有意不订阅的下行消息。
        case ClientUsage::NotSubscribed:
            // 未订阅类型返回对应文案。
            return "下行未订阅";
    }
    // 兜底：新增枚举值但忘记补文案时显示“未知”，不触发 UB（函数末尾统一 return）。
    return "未知";
}

}  // namespace RoboGo::protocol
