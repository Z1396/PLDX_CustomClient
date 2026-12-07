// 本机与友军状态类 MQTT 消息处理（协议 2.2.8 ~ 2.2.13、2.2.16）。
// 这些消息都是「解析成功即覆盖 State 快照」，没有额外副作用。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/handlers.hpp"
#include "mqtt/protocol_stats.hpp"  // F3 页最近字段摘要
namespace RoboGo::mqtt {

/**
 * @brief 2.2.8 机器人受伤统计（1Hz）：各类扣血明细与击杀者。；解析成功后写入 State::robot_injury_stat 快照
 * @param state 全局状态，写入 robot_injury_stat。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotInjuryStat(State &state, std::string_view topic, const std::string &payload) {
    RobotInjuryStat message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "total_damage=%u killer=%u",
                      message.total_damage(), message.killer_id());
        RecordTopicSummary(topic, summary);
        state.robot_injury_stat = std::move(message);
    }
}

/**
 * @brief 2.2.9 复活状态（1Hz）：是否待复活、读条进度、金币复活条件。；解析成功后写入 State::robot_respawn_status 快照
 * @param state 全局状态，写入 robot_respawn_status。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotRespawnStatus(State &state, std::string_view topic, const std::string &payload) {
    RobotRespawnStatus message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "pending=%d progress=%u/%u",
                      message.is_pending_respawn() ? 1 : 0,
                      message.current_respawn_progress(),
                      message.total_respawn_progress());
        RecordTopicSummary(topic, summary);
        state.robot_respawn_status = std::move(message);
    }
}

/**
 * @brief 2.2.10 机器人静态属性（1Hz）：robot_id / 兵种 / 等级 / 最大血量热量等。 robot_id 决定本机红蓝阵营，是判断敌我的依据。；解析成功后写入 State::robot_static_status
 *        快照
 * @param state 全局状态，写入 robot_static_status。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotStaticStatus(State &state, std::string_view topic, const std::string &payload) {
    RobotStaticStatus message;
    if (ParseInto(topic, payload, message)) {
        // robot_id 决定本机红蓝阵营，是判断敌我与敌方血量映射的前提。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "id=%u type=%u alive=%u field=%u conn=%u",
                      message.robot_id(), message.robot_type(), message.alive_state(),
                      message.field_state(), message.connection_state());
        RecordTopicSummary(topic, summary);
        state.robot_static_status = std::move(message);
    }
}

/**
 * @brief 2.2.11 机器人实时数据（10Hz）：血量 / 热量 / 缓冲能量 / 弹量等，是 HUD 实时数值的直接来源。；解析成功后写入 State::robot_dynamic_status 快照
 * @param state 全局状态，写入 robot_dynamic_status。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotDynamicStatus(State &state, std::string_view topic, const std::string &payload) {
    RobotDynamicStatus message;
    if (ParseInto(topic, payload, message)) {
        // 10Hz 推送，是准星热量环、本车卡血量/弹量的直接数据源。
        char summary[128];
        std::snprintf(summary, sizeof(summary), "hp=%u heat=%.1f ammo=%u",
                      message.current_health(), message.current_heat(),
                      message.remaining_ammo());
        RecordTopicSummary(topic, summary);
        state.robot_dynamic_status = std::move(message);
    }
}

/**
 * @brief 2.2.12 模块运行状态（1Hz）：11 个模块状态字段（电源管理/射频/灯条/.../主控；末位 modular_42mm 是「是否拥有模块化 42mm 安装权限」不是在线状态）。；解析成功后写入 State::robot_module_status 快照
 * @param state 全局状态，写入 robot_module_status。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotModuleStatus(State &state, std::string_view topic, const std::string &payload) {
    RobotModuleStatus message;
    if (ParseInto(topic, payload, message)) {
        // 统计在线模块数（状态值为 1 视为在线；2 表示安装不规范按离线计）。
        const std::uint32_t module_states[] = {
                message.power_manager(), message.rfid(),        message.light_strip(),
                message.small_shooter(), message.big_shooter(), message.uwb(),
                message.armor(),         message.video_transmission(),
                message.capacitor(),     message.main_controller()};
        int online_modules = 0;
        for (std::uint32_t module_state : module_states) {
            if (module_state == 1) {
                ++online_modules;
            }
        }
        char summary[160];
        std::snprintf(summary, sizeof(summary), "online_modules=%d/10 modular_42mm=%u",
                      online_modules, message.modular_42mm());
        RecordTopicSummary(topic, summary);
        state.robot_module_status = std::move(message);
    }
}

/**
 * @brief 2.2.13 机器人坐标与朝向（1Hz）：世界坐标 X/Y/Z + yaw。协议只写明 yaw 单位为度、正北为 0 度（取自测速模块），
 *        X/Y/Z 的单位和原点没写，与雷达站是否同一坐标系也没说明——打点换算前必须真机实测。；解析成功后写入
 *        State::robot_position 快照
 * @param state 全局状态，写入 robot_position。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotPosition(State &state, std::string_view topic, const std::string &payload) {
    // TODO 文档没有把坐标系说清楚，需要实际测试。猜测也许与雷达站是一样的？
    RobotPosition message;
    if (ParseInto(topic, payload, message)) {
        // 解析成功才覆盖快照；失败时 ParseInto 已打 ERROR，State 保留上一次值。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "x=%.1f y=%.1f z=%.1f yaw=%.0f",
                      message.x(), message.y(), message.z(), message.yaw());
        RecordTopicSummary(topic, summary);
        state.robot_position = std::move(message);
    }
}

/**
 * @brief 2.2.16 哨兵轨迹规划（触发式）：意图 + 49 点相对位移。；解析成功后写入 State::robot_path_plan_info 快照
 * @param state 全局状态，写入 robot_path_plan_info。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotPathPlanInfo(State &state, std::string_view topic, const std::string &payload) {
    RobotPathPlanInfo message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "intention=%u points=%d sender=%u",
                      message.intention(), message.offset_x_size(), message.sender_id());
        RecordTopicSummary(topic, summary);
        state.robot_path_plan_info = std::move(message);
    }
}

}  // namespace RoboGo::mqtt



