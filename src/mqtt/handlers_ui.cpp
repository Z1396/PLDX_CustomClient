// 界面侧机制与指令回执类 MQTT 消息处理（协议 2.2.14 起，按消息分列）：
// Buff、判罚、地图打点、雷达目标、科技核心、性能选型同步、能量机关、哨兵姿态、飞镖目标、哨兵指令回执。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/handlers.hpp"
// F3 页最近字段摘要
#include "mqtt/protocol_stats.hpp"
// 哨兵指令回执关联
#include "io/command_service.hpp"
// std::ranges::find_if（Buff 原地续期查找）
#include <ranges>

#include "logging/logging.hpp"
// 雷达 flat 手写解析（nested 仍走 ParseInto）
#include "protocol/radar_wire.hpp"
namespace RoboGo::mqtt {

/**
 * @brief 2.2.14 Buff 增益（获得时触发，此后 1Hz）：同一时刻可存在多个，按 robot_id + buff_type 原地续期。；解析成功后写入 State::active_buffs
 *        快照
 * @param state 全局状态，写入 active_buffs。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleBuff(State &state, std::string_view topic, const std::string &payload) {
    Buff buff;
    if (!ParseInto(topic, payload, buff)) {
        return;
    }
    // 补给区 Buff（type=6）是「兑换允许发弹量」按钮的唯一解锁依据。
    // 单独打一条不受限流的日志：现场按钮一直灰时，先看这里有没有到。
    if (buff.buff_type() == 6) {
        SPDLOG_INFO("补给区Buff到达 robot_id={} left_time={}", buff.robot_id(), buff.buff_left_time());
    }
    char summary[160];
    std::snprintf(summary, sizeof(summary), "id=%u type=%u level=%d left=%us/%us",
                  buff.robot_id(), buff.buff_type(), buff.buff_level(),
                  buff.buff_left_time(), buff.buff_max_time());
    RecordTopicSummary(topic, summary);
    BuffWithTimestamp buff_entry;
    buff_entry.buff = buff;
    // 本地接收时刻，供 UpdateState 做过期判定
    buff_entry.update_time = std::chrono::steady_clock::now();

    auto it = std::ranges::find_if(state.active_buffs, [&buff](const BuffWithTimestamp &existing) {
        // 同一机器人 + 同一 Buff 类型视为「同一条」，应原地刷新而不是新增。
        return existing.buff.robot_id() == buff.robot_id() && existing.buff.buff_type() == buff.buff_type();
    });
    if (it != state.active_buffs.end()) {
        it->buff = buff;
        // 重置过期倒计时
        it->update_time = buff_entry.update_time;
        SPDLOG_INFO("更新Buff robot_id={} buff_type={} left_time={}",
                    buff.robot_id(), buff.buff_type(), buff.buff_left_time());
        return;
    }

    state.active_buffs.push_back(buff_entry);
    // Buff 会被反复「过期-重新获得」，实测 35 秒 756 条。这里限流到每秒最多一条，
    // 并带上期间被省略的条数——既不丢「有新 Buff」这个事实，也不刷屏。
    static std::chrono::steady_clock::time_point last_buff_log_time{};
    static uint32_t buff_log_skips = 0;
    const auto now_time = std::chrono::steady_clock::now();
    // 每秒最多一条日志，超过部分省略
    const bool should_log = last_buff_log_time.time_since_epoch().count() == 0
                            || now_time - last_buff_log_time >= std::chrono::seconds(1);                        
    if (should_log) {
        SPDLOG_INFO("新增Buff robot_id={} buff_type={} left_time={} 省略={}",
                    buff.robot_id(), buff.buff_type(), buff.buff_left_time(), buff_log_skips);
        last_buff_log_time = now_time;
        buff_log_skips = 0;
    } else {
        ++buff_log_skips;
    }
}

/**
 * @brief 2.2.15 判罚信息（触发式）：黄牌 / 红牌 / 超功率 / 超热量 / 超射速。 协议只推「罚了什么、罚多久」，不推剩余时间，因此记录本地接收时刻，由顶部横幅自行倒数。；解析成功后写入
 *        State::penalty_info 快照
 * @param state 全局状态，写入 penalty_info。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandlePenaltyInfo(State &state, std::string_view topic, const std::string &payload) {
    PenaltyInfo penalty_info;
    if (!ParseInto(topic, payload, penalty_info)) {
        return;
    }
    const uint32_t penalty_type = penalty_info.penalty_type();
    const uint32_t penalty_effect_sec = penalty_info.penalty_effect_sec();
    char summary[160];
    std::snprintf(summary, sizeof(summary), "type=%u sec=%u count=%u",
                  penalty_type, penalty_effect_sec, penalty_info.total_penalty_num());
    RecordTopicSummary(topic, summary);

    std::string penalty_name;
    switch (penalty_type) {
        case 1: penalty_name = "黄牌"; break;
        case 2: penalty_name = "双方黄牌"; break;
        case 3: penalty_name = "红牌"; break;
        case 4: penalty_name = "超功率"; break;
        case 5: penalty_name = "超热量"; break;
        case 6: penalty_name = "超射速"; break;
        default: penalty_name = "未知判罚类型(" + std::to_string(penalty_type) + ")"; break;
    }
    const std::string text = penalty_name + ", 受罚效果时长" + std::to_string(penalty_effect_sec) + "秒";

    if (penalty_effect_sec > 0) {
        // 判罚日志标记为 WARNING 级
        AppendSystemLog(state, 1, text);
    } else {
        // 时长为 0 表示「没有实际受罚效果」，常见于发送端整轮广播默认值：不占操作手视线，只留终端记录。
        SPDLOG_DEBUG("收到无实际效果的判罚消息，已忽略: {}", text);
    }
    state.penalty_info = std::move(penalty_info);
    state.penalty_received_time = std::chrono::steady_clock::now();
}

/**
 * @brief 2.2.17 地图点击标记（触发式）：操作手打点后裁判系统回传的同步信息。；解析成功后写入 State::map_click_info 快照
 * @param state 全局状态，写入 map_click_info。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleMapClickInfo(State &state, std::string_view topic, const std::string &payload) {
    MapClickInfo message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "mode=%u type=%u enemy=%u",
                      message.mode(), message.type(), message.enemy_id());
        RecordTopicSummary(topic, summary);
        state.map_click_info = std::move(message);
    }
}

/**
 * @brief 2.2.19 雷达目标信息（触发式）：8 台机器人位置（对方 1/3/4/7 + 己方 1/3/4/7）。；解析成功后写入 State::radar_info_to_client 快照
 * @param state 全局状态，写入 radar_info_to_client。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRadarInfoToClient(State &state, std::string_view topic, const std::string &payload) {
    RadarInfoToClient message;
    // 线上格式由进程级配置决定：nested 走标准 protobuf；flat 走手写 packed uint32 解析。
    // 失败时记录 ERROR 并保留旧快照，界面不会因坏包闪回初始值。
    if (protocol::GetRadarWireFormat() == protocol::RadarWireFormat::Flat) {
        const auto decode_result = protocol::DecodeFlatRadarPayload(payload, message);
        if (!decode_result.has_value()) {
            SPDLOG_ERROR("雷达 flat 解析失败 topic={} bytes={} reason={}",
                         topic, payload.size(), decode_result.error().message);
            RecordParseFailure(topic);
            return;
        }
        state.radar_info_to_client = std::move(message);
        RecordTopicSummary(topic, "flat targets=" +
                                      std::to_string(state.radar_info_to_client->robots_info_size()));
        state.timed.MarkUpdated(topic);
        return;
    }
    if (ParseInto(topic, payload, message)) {
        const std::string summary = "nested targets=" + std::to_string(message.robots_info_size());
        state.radar_info_to_client = std::move(message);
        RecordTopicSummary(topic, summary);
    }
}

/**
 * @brief 2.2.20 自定义数据流（50Hz）：机器人经图传链路 0x0310 上报的 ≤300B 自定义数据。
 * @param state 全局状态，写入 custom_byte_block。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 官方上限 2.4 kbit = 300 字节。超过上限时只在 F3 摘要标记「超限」，
 *       不覆盖上一条有效数据，也不按 50Hz 打 WARN 刷屏。
 */
void HandleCustomByteBlock(State &state, std::string_view topic, const std::string &payload) {
    CustomByteBlock message;
    if (!ParseInto(topic, payload, message)) {
        return;
    }
    const std::size_t size = message.data().size();
    char summary[96];
    std::snprintf(summary, sizeof(summary), "bytes=%zu%s", size, size > 300 ? " (超限)" : "");
    RecordTopicSummary(topic, summary);
    if (size <= 300) {
        state.custom_byte_block = std::move(message);
    }
}

/**
 * @brief 2.2.22 科技核心（能量机关）运动状态（1Hz）。；解析成功后写入 State::tech_core_motion_state_sync 快照
 * @param state 全局状态，写入 tech_core_motion_state_sync。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleTechCoreMotionStateSync(State &state, std::string_view topic, const std::string &payload) {
    TechCoreMotionStateSync message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "max_diff=%u basic=%u putin=%u",
                      message.maximum_difficulty_level(), message.basic_state(),
                      message.putin_state());
        RecordTopicSummary(topic, summary);
        state.tech_core_motion_state_sync = std::move(message);
    }
}

/**
 * @brief 2.2.24 性能体系同步（1Hz）：服务器权威的发射机构 / 底盘选型，开局面板据此回显。；解析成功后写入 State::robot_performance_selection_sync 快照
 * @param state 全局状态，写入 robot_performance_selection_sync。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRobotPerformanceSelectionSync(State &state, std::string_view topic, const std::string &payload) {
    RobotPerformanceSelectionSync message;
    if (!ParseInto(topic, payload, message)) {
        return;
    }
    char summary[160];
    std::snprintf(summary, sizeof(summary), "shooter=%u chassis=%u sentry=%u",
                  message.shooter(), message.chassis(), message.sentry_control());
    RecordTopicSummary(topic, summary);
    state.robot_performance_selection_sync = std::move(message);
    // 记录收到同步的本地时刻，供开局面板判断「服务器刚推新值」，避免手动改选型时被旧值回弹覆盖。
    state.last_received_robot_performance_selection_sync = std::chrono::steady_clock::now();
}

/**
 * @brief 2.2.27 能量机关状态（1Hz）：未激活 / 激活中 / 已激活 + 灯臂数 + 平均环数。；解析成功后写入 State::rune_status_sync 快照
 * @param state 全局状态，写入 rune_status_sync。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleRuneStatusSync(State &state, std::string_view topic, const std::string &payload) {
    RuneStatusSync message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "status=%u arms=%u rings=%.1f",
                      message.rune_status(), message.activated_arms(), message.average_rings());
        RecordTopicSummary(topic, summary);
        state.rune_status_sync = std::move(message);
    }
}

/**
 * @brief 2.2.28 哨兵姿态（1Hz）：进攻 / 防御 / 移动 + 弱化 / 强化标记。；解析成功后写入 State::sentry_status_sync 快照
 * @param state 全局状态，写入 sentry_status_sync。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleSentryStatusSync(State &state, std::string_view topic, const std::string &payload) {
    SentryStatusSync message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "posture=%u weakened=%d powered=%d",
                      message.posture_id(), message.is_weakened() ? 1 : 0,
                      message.is_powered() ? 1 : 0);
        RecordTopicSummary(topic, summary);
        state.sentry_status_sync = std::move(message);
    }
}

/**
 * @brief 2.2.30 飞镖目标选择（1Hz）：选定目标 + 闸门状态。；解析成功后写入 State::dart_select_target_status_sync 快照
 * @param state 全局状态，写入 dart_select_target_status_sync。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleDartSelectTargetStatusSync(State &state, std::string_view topic, const std::string &payload) {
    DartSelectTargetStatusSync message;
    if (ParseInto(topic, payload, message)) {
        char summary[160];
        std::snprintf(summary, sizeof(summary), "target=%u open=%u",
                      message.target_id(), message.open());
        RecordTopicSummary(topic, summary);
        state.dart_select_target_status_sync = std::move(message);
    }
}

/**
 * @brief 2.2.32 哨兵控制指令结果（触发式）：指令编号 + 执行结果码。 2027 协议只推「指令编号 + 结果码」不推失败原因，所以这里补一条日志：成功走 INFO、失败走 WARNING。；解析成功后写入
 *        State::sentry_ctrl_result 快照
 * @param state 全局状态，写入 sentry_ctrl_result。
 * @param topic 话题名，仅用于 ParseInto 的解析日志。
 * @param payload protobuf 序列化的原始字节串。
 * @note 由主线程经 DispatchMqttMessage 查表回调；IO 协程只负责入队，解析与写 State 都在主线程，State 无需加锁。
 * @note ParseInto 失败时直接返回并保留上一次快照，界面不会闪回初始值。
 */
void HandleSentryCtrlResult(State &state, std::string_view topic, const std::string &payload) {
    SentryCtrlResult message;
    if (!ParseInto(topic, payload, message)) {
        return;
    }
    char summary[160];
    std::snprintf(summary, sizeof(summary), "cmd=%u result=%u",
                  message.command_id(), message.result_code());
    RecordTopicSummary(topic, summary);
    state.sentry_ctrl_result = message;
    const std::string result_text = "哨兵指令 " + std::to_string(message.command_id())
                                    + (message.result_code() == 0
                                               ? " 执行成功"
                                               : " 执行失败，结果码 " + std::to_string(message.result_code()));
    // 把回执关联到 CommandService 的审计记录：UI 可显示“已提交→已回执/失败”。
    RoboGo::io::CommandService::Default().Acknowledge(
            "SentryCtrlCommand", message.command_id(), message.result_code() == 0, result_text);
    AppendSystemLog(state, message.result_code() == 0 ? 0 : 1, result_text);
}

}  // namespace RoboGo::mqtt

