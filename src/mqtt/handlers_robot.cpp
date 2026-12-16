// 本机与友军状态类 MQTT 消息处理（协议 2.2.8 ~ 2.2.13、2.2.16）。
// 这些消息都是「解析成功即覆盖 State 快照」，没有额外副作用。
//
// 上游：mqtt_router 按 topic 在主线程回调；ParseInto 统一完成反序列化、失败统计和时效刷新。
// 下游：State 中对应 optional 快照供 HUD、血量/模块面板、小地图和哨兵路径显示；
//       每个成功分支还通过 RecordTopicSummary 更新 F3 最近字段摘要。
// 关键约束：解析失败不覆盖旧值；摘要格式化只读取字段，不修正协议单位或范围；
//           RobotPosition 的 X/Y/Z 原点和单位未在 proto 写明，不能自行做地图坐标换算。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/handlers.hpp"
// F3 页最近字段摘要
#include "mqtt/protocol_stats.hpp"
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
    RobotInjuryStat message;  // 构造本次存活累计受伤统计消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "total_damage=%u killer=%u",  // 摘要字段 1 总伤害与字段 10 击杀者 ID。
                      message.total_damage(), message.killer_id());  // killer_id=0 表示协议未检测到击杀者；伤害值单位为血量。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_injury_stat = std::move(message);  // 保存本次存活期间的累计受伤明细。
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
    RobotRespawnStatus message;  // 构造复活读条与金币复活条件消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "pending=%d progress=%u/%u",  // 摘要是否待复活及当前/总读条。
                      message.is_pending_respawn() ? 1 : 0,  // bool 转成 0/1 便于固定格式输出。
                      message.current_respawn_progress(),  // 字段 3 当前读条进度，与字段 2 总进度使用同一协议计数口径。
                      message.total_respawn_progress());  // 字段 2 复活所需总读条。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_respawn_status = std::move(message);  // 保存待复活、免费/金币复活等完整状态。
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
    RobotStaticStatus message;  // 构造本机固定属性与配置消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // robot_id 决定本机红蓝阵营，是判断敌我与敌方血量映射的前提。
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "id=%u type=%u alive=%u field=%u conn=%u",  // 摘要字段 4/5/3/2/1，顺序与字段编号不同。
                      message.robot_id(), message.robot_type(), message.alive_state(),  // robot_id 决定阵营；alive_state：0 未知、1 存活、2 战亡。
                      message.field_state(), message.connection_state());  // field_state：0 已上场、1 未上场；connection_state：0 未连接、1 已连接。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_static_status = std::move(message);  // 静态快照同时是阵营判断、血量上限和性能显示的依据。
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
    RobotDynamicStatus message;  // 构造 10Hz 机器人实时状态。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 10Hz 推送，是准星热量环、本车卡血量/弹量的直接数据源。
        // 实时状态字段较少，使用 128 字节固定缓冲区生成摘要。
        char summary[128];
        std::snprintf(summary, sizeof(summary), "hp=%u heat=%.1f ammo=%u",  // 摘要字段 1 当前 HP、字段 2 当前热量、字段 9 剩余允许发弹量。
                      message.current_health(), message.current_heat(),  // HP 为 uint32；当前热量为 float，协议未在 proto 中另标单位。
                      message.remaining_ammo());  // 剩余允许发弹量，单位按 17mm/42mm 对应发弹额度解释。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_dynamic_status = std::move(message);  // 实时值整体覆盖；字段 4 在 2027 为保留位，不能当底盘能量。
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
    RobotModuleStatus message;  // 构造 11 个模块字段的状态消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 统计在线模块数（状态值为 1 视为在线；2 表示安装不规范按离线计）。
        const std::uint32_t module_states[] = {  // 只统计字段 1~10；字段 11 的 modular_42mm 是安装权限，不计入在线数。
                message.power_manager(), message.rfid(),        message.light_strip(),  // 字段 1 电源、2 RFID、3 灯条。
                message.small_shooter(), message.big_shooter(), message.uwb(),  // 字段 4 17mm 测速、5 42mm 测速、6 定位。
                message.armor(),         message.video_transmission(),  // 字段 7 装甲、8 图传。
                message.capacitor(),     message.main_controller()};  // 字段 9 电容、10 主控。
        int online_modules = 0;  // 在线计数从 0 开始，最多 10。
        for (std::uint32_t module_state : module_states) {  // 逐模块检查状态值。
            if (module_state == 1) {  // 仅 1 为在线；0 离线、2 安装不规范按离线处理。
                ++online_modules;  // 在线模块数加 1。
            }
        }
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "online_modules=%d/10 modular_42mm=%u",  // 输出 10 个可在线模块及独立的 42mm 权限位。
                      online_modules, message.modular_42mm());  // 字段 11：0 未拥有、1 拥有模块化 42mm 安装权限。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_module_status = std::move(message);  // 保存全部原始模块状态，供 UI 区分 0、1、2。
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
    RobotPosition message;  // 构造世界坐标与朝向消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 解析成功才覆盖快照；失败时 ParseInto 已打 ERROR，State 保留上一次值。
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "x=%.1f y=%.1f z=%.1f yaw=%.0f",  // 摘要字段 1~4；浮点坐标只影响摘要精度，不修改原消息。
                      message.x(), message.y(), message.z(), message.yaw());  // X/Y/Z 的单位和原点协议未写明；yaw 单位为度，正北为 0。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_position = std::move(message);  // 保存坐标、yaw 及字段 5 可选 robot_id。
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
    RobotPathPlanInfo message;  // 构造哨兵意图与 49 点路径增量消息。
    if (ParseInto(topic, payload, message)) {  // 字段 1~10 解析成功后才更新状态；失败保留上次统计。
        // 准备固定容量的 F3 摘要缓冲区，避免每次格式化都动态分配。
        char summary[160];
        std::snprintf(summary, sizeof(summary), "intention=%u points=%d sender=%u",  // 摘要字段 1 意图、字段 4 offset_x 元素数和字段 6 发送者。
                      message.intention(), message.offset_x_size(), message.sender_id());  // 意图：1 攻击、2 防守、3 移动；起点字段 2/3 单位 dm，增量字段 4/5 范围 -128~127。
        // 将以 NUL 结尾的摘要复制到协议统计，供 F3 页面显示最近一帧字段值。
        RecordTopicSummary(topic, summary);
        state.robot_path_plan_info = std::move(message);  // 保存起点、两组 packed 增量和发送者；此处不校验点数必须为 49。
    }
}

}  // namespace RoboGo::mqtt



