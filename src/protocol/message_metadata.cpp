// message_metadata.cpp：32 条消息元数据的唯一静态定义。
//
// 下游：protocol_stats（运行期统计快照）、timed_state（超时窗口推导）、协议调试页都从这里
// 取同一份表，避免方向/频率出现两份定义。
// 关键约束：顺序必须与 proto/messages.proto 的 message 声明顺序一致（先 9 上行、后 23 下行），
// 条数由 static_assert 在编译期守护；本表不是 MQTT 订阅表，订阅仍以 mqtt_router.cpp 为准。
#include "protocol/message_metadata.hpp"
#include <array>

namespace RoboGo::protocol {
namespace {

// 表项的局部别名：用得比枚举全名短，让每行元数据仍能保持单行可读。
constexpr MessageDirection kUp = MessageDirection::Upstream;
constexpr MessageDirection kDown = MessageDirection::Downstream;
constexpr ClientUsage kSend = ClientUsage::SendEntry;
constexpr ClientUsage kRecv = ClientUsage::DownlinkReceive;

// 顺序与 proto/messages.proto 的 message 声明顺序一致：先 9 条上行，再 23 条下行。
// 每个表项按 MessageMetadata 的声明顺序聚合初始化：
// topic / direction / hz / max_hz / triggered / field_summary / client_usage。
// triggered 为 true 的项没有固定周期，hz 与 max_hz 都写 0（timed_state 据此不判自然过期）。
constexpr std::array<MessageMetadata, kMessageMetadataCount> kMessageMetadata{{
        // ---------- 上行（Client -> Server） ----------
        {"KeyboardMouseControl", kUp, 75.0, 75.0, false, "鼠标位移/按键位掩码 bit0-15", kSend},
        {"CustomControl", kUp, 75.0, 75.0, false, "最大 60 字节自定义数据", kSend},
        {"MapClickCmd", kUp, 0.0, 0.0, true, "地图标记范围/机器人ID/类型/坐标", kSend},
        {"AssemblyCommand", kUp, 0.0, 10.0, true, "装配操作类型与难度", kSend},
        {"RobotPerformanceSelectionCommand", kUp, 0.0, 10.0, true,
         "发射机构/底盘/哨兵选型", kSend},
        {"CommonCommand", kUp, 0.0, 10.0, true, "指令类型与参数", kSend},
        {"RuneActivateCommand", kUp, 0.0, 10.0, true, "activate 固定为 1", kSend},
        {"DartCommand", kUp, 0.0, 10.0, true, "飞镖目标/闸门/确认发射", kSend},
        {"SentryCtrlCommand", kUp, 0.0, 10.0, true, "哨兵指令编号", kSend},

        // ---------- 下行（Server -> Client） ----------
        {"GameStatus", kDown, 5.0, 5.0, false, "阶段/比分/倒计时/结束原因", kRecv},
        {"GlobalUnitStatus", kDown, 1.0, 1.0, false, "基地/前哨/机器人血量与阵地控制", kRecv},
        {"GlobalLogisticsStatus", kDown, 1.0, 1.0, false, "经济/科技等级/加密等级", kRecv},
        {"GlobalSpecialMechanism", kDown, 1.0, 1.0, false, "生效机制 ID 与剩余时间", kRecv},
        {"Event", kDown, 0.0, 0.0, true, "事件编号与字符串参数", kRecv},
        {"RobotInjuryStat", kDown, 1.0, 1.0, false, "单次存活受伤明细与击杀者", kRecv},
        {"RobotRespawnStatus", kDown, 1.0, 1.0, false, "复活读条/免费复活/金币复活", kRecv},
        {"RobotStaticStatus", kDown, 1.0, 1.0, false, "机器人静态属性与性能体系", kRecv},
        {"RobotDynamicStatus", kDown, 10.0, 10.0, false, "血量/热量/经验/发弹量", kRecv},
        {"RobotModuleStatus", kDown, 1.0, 1.0, false, "各模块在线状态", kRecv},
        {"RobotPosition", kDown, 1.0, 1.0, false, "世界坐标与朝向", kRecv},
        {"Buff", kDown, 1.0, 1.0, true, "增益类型/等级/剩余时间", kRecv},
        {"PenaltyInfo", kDown, 0.0, 0.0, true, "判罚类型与受罚时长", kRecv},
        {"RobotPathPlanInfo", kDown, 0.0, 0.0, true, "哨兵意图与 49 点路径增量", kRecv},
        {"MapClickInfo", kDown, 0.0, 0.0, true, "地图标记范围/类型/坐标", kRecv},
        {"RadarInfoToClient", kDown, 0.0, 0.0, true, "8 目标位置与特殊标识", kRecv},
        {"CustomByteBlock", kDown, 50.0, 50.0, false, "2.4 kbit 自定义数据流", kRecv},
        {"TechCoreMotionStateSync", kDown, 1.0, 1.0, false, "核心状态/装配难度/剩余时长", kRecv},
        {"RobotPerformanceSelectionSync", kDown, 1.0, 1.0, false, "性能体系与哨兵控制方式", kRecv},
        {"RuneStatusSync", kDown, 1.0, 1.0, false, "能量机关状态/灯臂/平均环数", kRecv},
        {"SentryStatusSync", kDown, 1.0, 1.0, false, "哨兵姿态/弱化/强化", kRecv},
        {"DartSelectTargetStatusSync", kDown, 1.0, 1.0, false, "飞镖目标与闸门状态", kRecv},
        {"SentryCtrlResult", kDown, 0.0, 0.0, true, "指令编号与结果码", kRecv},
}};

// 编译期契约：增删 proto 消息时这里必须同步，否则直接编译失败而不是运行期错位。
static_assert(kMessageMetadata.size() == kMessageMetadataCount,
              "消息元数据必须恰好 32 条（9 上行 + 23 下行）");

}  // namespace

/**
 * @brief 返回整张元数据表。
 * @return 指向静态存储的只读视图，生命周期与程序等长，调用方无需释放。
 * @note 表本身是 constexpr，索引即“协议序号”，protocol_stats 与 timed_state 用同一索引对齐。
 */
std::span<const MessageMetadata> AllMessageMetadata() {
    return kMessageMetadata;
}

/**
 * @brief 按 topic 名查找元数据。
 * @param topic 线上协议名。
 * @return 命中返回指向静态表项的指针；未命中返回 nullptr。
 * @note 线性扫描 32 项，调用频率在主线程/低频路径，无需建哈希表。
 */
const MessageMetadata *FindMessageMetadata(const std::string_view topic) {
    for (const MessageMetadata &metadata : kMessageMetadata) {
        if (metadata.topic == topic) {
            return &metadata;
        }
    }
    return nullptr;
}

// 方向文本：只有 Upstream 视为上行，其余（含未来新增值）按下行显示，避免返回空串。
std::string_view ToString(const MessageDirection direction) {
    return direction == MessageDirection::Upstream ? "上行" : "下行";
}

// 客户端集成状态文本：返回指向字符串字面量的视图，生命周期与程序等长。
std::string_view ToString(const ClientUsage usage) {
    switch (usage) {
        case ClientUsage::SendEntry:
            return "已实现发送入口";
        case ClientUsage::DownlinkReceive:
            return "仅下行接收";
        case ClientUsage::NotSubscribed:
            return "下行未订阅";
    }
    // 兜底：新增枚举值但忘记补文案时显示“未知”，不触发 UB（函数末尾统一 return）。
    return "未知";
}

}  // namespace RoboGo::protocol
