// 界面侧机制与指令回执类 MQTT 消息处理（协议 2.2.14 起，按消息分列）：
// Buff、判罚、地图打点、雷达目标、科技核心、性能选型同步、能量机关、哨兵姿态、飞镖目标、哨兵指令回执。
//
// 上游：mqtt_router 在主线程按 topic 回调；nested 消息走 ParseInto，flat 雷达走手写解码器。
// 下游：更新 State 快照、Buff 活动列表、判罚接收时刻和性能同步时间；
//       哨兵回执还驱动 CommandService 审计与系统日志，自定义字节块供业务/UI 消费。
// 关键约束：解析或长度校验失败不得覆盖上一帧有效数据；Buff 以 robot_id+type 原地续期；
//           flat 雷达成功后必须手动刷新时效，失败必须累计解析失败；协议未知值在摘要/日志中保留原文。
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
    Buff buff;  // 构造机器人增益消息。
    if (!ParseInto(topic, payload, buff)) {  // 解析失败不续期、不新增 Buff。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    // 补给区 Buff（type=6）是「兑换允许发弹量」按钮的唯一解锁依据。
    // 单独打一条不受限流的日志：现场按钮一直灰时，先看这里有没有到。
    if (buff.buff_type() == 6) {  // 字段 2 为 6 表示“可兑换允许发弹量”，不是补给区位置本身。
        SPDLOG_INFO("补给区Buff到达 robot_id={} left_time={}", buff.robot_id(), buff.buff_left_time());  // 记录字段 1 机器人 ID 与字段 5 剩余秒数，便于排查兑换按钮解锁。
    }
    // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
    std::snprintf(summary, sizeof(summary), "id=%u type=%u level=%d left=%us/%us",  // 摘要字段 1/2/3/5/4；left/max 均按协议秒数显示。
                  buff.robot_id(), buff.buff_type(), buff.buff_level(),  // type 1~7；level 为 int32，类型 1/2/4/5 是百分比，类型 3 是每秒冷却增加值。
                  buff.buff_left_time(), buff.buff_max_time());  // 字段 5 剩余时间、字段 4 最大剩余时间，单位秒。
    RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
    BuffWithTimestamp buff_entry;  // 组装协议本体和本地接收时刻。
    buff_entry.buff = buff;  // 复制 Buff，随后用于查找匹配后的插入或覆盖。
    // 本地接收时刻，供 UpdateState 做过期判定
    buff_entry.update_time = std::chrono::steady_clock::now();  // 本地单调时钟用于判断多久未续期，不使用 buff_left_time 推算接收延迟。

    auto it = std::ranges::find_if(state.active_buffs, [&buff](const BuffWithTimestamp &existing) {  // 在当前生效列表中查找同一机器人、同一类型。
        // 同一机器人 + 同一 Buff 类型视为「同一条」，应原地刷新而不是新增。
        return existing.buff.robot_id() == buff.robot_id() && existing.buff.buff_type() == buff.buff_type();  // 复合键避免不同机器人或不同增益互相覆盖。
    // lambda 结束。
    });
    if (it != state.active_buffs.end()) {  // 命中已有条目：这是 1Hz 续期或属性更新。
        it->buff = buff;  // 用最新协议值替换等级、最大/剩余时间等字段。
        // 重置过期倒计时
        it->update_time = buff_entry.update_time;  // 刷新本地过期计时起点。
        SPDLOG_INFO("更新Buff robot_id={} buff_type={} left_time={}",  // 更新路径逐条记 INFO；新增路径另有每秒限流。
                    buff.robot_id(), buff.buff_type(), buff.buff_left_time());  // 日志携带复合键与剩余秒数。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }

    state.active_buffs.push_back(buff_entry);  // 未找到同键项才新增；过期清理由 UI 状态更新流程负责。
    // Buff 会被反复「过期-重新获得」，实测 35 秒 756 条。这里限流到每秒最多一条，
    // 并带上期间被省略的条数——既不丢「有新 Buff」这个事实，也不刷屏。
    static std::chrono::steady_clock::time_point last_buff_log_time{};  // 新增 Buff 日志的上次输出时刻，静态变量跨消息保留。
    static uint32_t buff_log_skips = 0;  // 自上次输出以来被省略的新增日志条数。
    const auto now_time = std::chrono::steady_clock::now();  // 新增路径单独取时，用于一秒限流。
    // 每秒最多一条日志，超过部分省略
    const bool should_log = last_buff_log_time.time_since_epoch().count() == 0  // 首次时刻为 epoch，允许输出。
                            || now_time - last_buff_log_time >= std::chrono::seconds(1);                          // 距上次输出至少 1 秒才再次记录。
    if (should_log) {  // 到达日志输出窗口。
        SPDLOG_INFO("新增Buff robot_id={} buff_type={} left_time={} 省略={}",  // 输出本秒首条新增及此前累计省略数。
                    buff.robot_id(), buff.buff_type(), buff.buff_left_time(), buff_log_skips);  // 省略计数自上次输出后累计，可能包含不同 Buff。
        last_buff_log_time = now_time;  // 推进限流窗口起点。
        buff_log_skips = 0;  // 已报告省略数，重新计数。
    } else {  // 时长为 0：无实际受罚效果。
        ++buff_log_skips;  // 只累计省略数量，不逐条写日志。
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
    PenaltyInfo penalty_info;  // 构造判罚类型、时长和数量消息。
    if (!ParseInto(topic, payload, penalty_info)) {  // 解析失败不更新判罚横幅与接收时刻。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    const uint32_t penalty_type = penalty_info.penalty_type();  // 字段 1：1 黄牌、2 双方黄牌、3 红牌、4 超功率、5 超热量、6 超射速。
    const uint32_t penalty_effect_sec = penalty_info.penalty_effect_sec();  // 字段 2 为受罚效果时长，单位秒；0 表示无实际效果。
    // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
    std::snprintf(summary, sizeof(summary), "type=%u sec=%u count=%u",  // 摘要字段 1/2/3。
                  penalty_type, penalty_effect_sec, penalty_info.total_penalty_num());  // total_penalty_num 为当前判罚数量，不是剩余倒计时。
    RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。

    std::string penalty_name;  // 准备中文类型名。
    switch (penalty_type) {  // 按协议字段 1 的 1~6 映射，未知值走兜底。
        case 1: penalty_name = "黄牌"; break;  // 编号 1：黄牌。
        case 2: penalty_name = "双方黄牌"; break;  // 编号 2：双方黄牌。
        case 3: penalty_name = "红牌"; break;  // 编号 3：红牌。
        case 4: penalty_name = "超功率"; break;  // 编号 4：超功率。
        case 5: penalty_name = "超热量"; break;  // 编号 5：超热量。
        case 6: penalty_name = "超射速"; break;  // 编号 6：超射速。
        default: penalty_name = "未知判罚类型(" + std::to_string(penalty_type) + ")"; break;  // 保留未知编号，便于发现协议扩展。
    }
    const std::string text = penalty_name + ", 受罚效果时长" + std::to_string(penalty_effect_sec) + "秒";  // 拼接类型和协议秒数；不在此计算剩余时间。

    if (penalty_effect_sec > 0) {  // 只有实际效果时长大于 0 才写系统警告。
        // 判罚日志标记为 WARNING 级
        AppendSystemLog(state, 1, text);  // 级别 1=WARNING。
    } else {  // 时长为 0：无实际受罚效果。
        // 时长为 0 表示「没有实际受罚效果」，常见于发送端整轮广播默认值：不占操作手视线，只留终端记录。
        SPDLOG_DEBUG("收到无实际效果的判罚消息，已忽略: {}", text);  // 仅终端 DEBUG 留痕，不占 UI 系统日志。
    }
    state.penalty_info = std::move(penalty_info);  // 即使时长为 0 也保存最新消息，保持协议快照完整。
    state.penalty_received_time = std::chrono::steady_clock::now();  // 记录本地接收时刻，供横幅从 penalty_effect_sec 开始倒数。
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
    MapClickInfo message;  // 构造地图/机器人打点同步消息。
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
        std::snprintf(summary, sizeof(summary), "mode=%u type=%u enemy=%u",  // 摘要字段 3 标记类型、字段 6 标记模式、字段 4 对方 ID。
                      message.mode(), message.type(), message.enemy_id());  // mode 1 攻击/2 防御/3 警戒/4 自定义；type 1 地图/2 对方机器人。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
        state.map_click_info = std::move(message);  // 保留发送范围、固定 7 字节 robot_id、ASCII 和地图坐标等完整字段。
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
    RadarInfoToClient message;  // 构造雷达目标列表；nested 与 flat 都填入这一规范模型。
    // 线上格式由进程级配置决定：nested 走标准 protobuf；flat 走手写 packed uint32 解析。
    // 失败时记录 ERROR 并保留旧快照，界面不会因坏包闪回初始值。
    if (protocol::GetRadarWireFormat() == protocol::RadarWireFormat::Flat) {  // 按启动配置选择线上格式，不根据首字节自动探测。
        const auto decode_result = protocol::DecodeFlatRadarPayload(payload, message);  // flat 仅接受字段 1 的 packed/varint uint32 三元组。
        if (!decode_result.has_value()) {  // 字段号、线类型、截断、溢出或数量不合法。
            SPDLOG_ERROR("雷达 flat 解析失败 topic={} bytes={} reason={}",  // 记录 topic、原始负载长度与具体失败原因。
                         topic, payload.size(), decode_result.error().message);  // 错误对象只含中文原因，不抛异常。
            RecordParseFailure(topic);  // flat 失败没有经过 ParseInto，需要在此单独累计。
            return;  // flat 分发结束，避免再走 nested protobuf 解析。
        }
        state.radar_info_to_client = std::move(message);  // 保存最多 8 个目标的规范模型；此处不额外校验目标数。
        RecordTopicSummary(topic, "flat targets=" +  // 摘要标记 flat 来源及实际目标数。
                                      std::to_string(state.radar_info_to_client->robots_info_size()));  // 此时 optional 必有值，读取字段 1 的 repeated 数量。
        state.timed.MarkUpdated(topic);  // flat 成功路径绕过 ParseInto，必须手动刷新该 topic 时效。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        const std::string summary = "nested targets=" + std::to_string(message.robots_info_size());  // 摘要记录 nested 目标数，便于区分线上格式。
        state.radar_info_to_client = std::move(message);  // 保存最多 8 个目标的规范模型；此处不额外校验目标数。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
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
    CustomByteBlock message;  // 构造图传自定义数据流消息。
    if (!ParseInto(topic, payload, message)) {  // 解析失败无法关联 command_id，直接返回。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    const std::size_t size = message.data().size();  // 字段 1 bytes 的实际字节数；官方上限 300B。
    char summary[96];  // 小缓冲区只容纳字节数和超限标记。
    std::snprintf(summary, sizeof(summary), "bytes=%zu%s", size, size > 300 ? " (超限)" : "");  // 超过 300 字节只在 F3 摘要标记，不按 50Hz 打警告。
    RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
    if (size <= 300) {  // 仅官方长度范围内的数据允许覆盖 UI/业务快照。
        state.custom_byte_block = std::move(message);  // 保存合法数据包；超限包被丢弃但不算 protobuf 解析失败。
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
    TechCoreMotionStateSync message;  // 构造科技核心运动与能量单元状态。
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
        std::snprintf(summary, sizeof(summary), "max_diff=%u basic=%u putin=%u",  // 摘要字段 1 最高难度、字段 2 基础状态、字段 3 放入状态。
                      message.maximum_difficulty_level(), message.basic_state(),  // basic_state：1 初始位置、2 运动中、3 已到达位姿。
                      message.putin_state());  // putin_state：0 未放入、1 已放入；平移/旋转字段未在摘要展开。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
        state.tech_core_motion_state_sync = std::move(message);  // 保存双方核心状态及总剩余/步骤剩余秒数等字段。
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
    RobotPerformanceSelectionSync message;  // 构造服务器权威性能选型同步。
    if (!ParseInto(topic, payload, message)) {  // 解析失败无法关联 command_id，直接返回。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
    std::snprintf(summary, sizeof(summary), "shooter=%u chassis=%u sentry=%u",  // 摘要字段 1/2/3。
                  message.shooter(), message.chassis(), message.sentry_control());  // 前两者为性能体系编号；sentry_control：0 自动、1 半自动。
    RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
    state.robot_performance_selection_sync = std::move(message);  // 覆盖服务器回显的选型。
    // 记录收到同步的本地时刻，供开局面板判断「服务器刚推新值」，避免手动改选型时被旧值回弹覆盖。
    state.last_received_robot_performance_selection_sync = std::chrono::steady_clock::now();  // 记录本地接收时刻，供开局面板避免旧同步覆盖用户刚做的选择。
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
    RuneStatusSync message;  // 构造能量机关状态消息。
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
        std::snprintf(summary, sizeof(summary), "status=%u arms=%u rings=%.1f",  // 摘要字段 1/2/3。
                      message.rune_status(), message.activated_arms(), message.average_rings());  // status：1 未激活、2 正在激活、3 已激活；平均环数仅大能量机关激活中有效。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
        state.rune_status_sync = std::move(message);  // 保存灯臂数和平均环数；其他状态下 rings 按协议为 0。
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
    SentryStatusSync message;  // 构造哨兵姿态与强化状态。
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
        std::snprintf(summary, sizeof(summary), "posture=%u weakened=%d powered=%d",  // 摘要字段 1/2/3。
                      message.posture_id(), message.is_weakened() ? 1 : 0,  // posture_id：1 进攻、2 防御、3 移动；weakened 为 bool。
                      message.is_powered() ? 1 : 0);  // powered 为是否强化的 bool，转 0/1 输出。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
        state.sentry_status_sync = std::move(message);  // 保存姿态、弱化与强化标志。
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
    DartSelectTargetStatusSync message;  // 构造飞镖目标与闸门状态。
    if (ParseInto(topic, payload, message)) {  // 成功解析后覆盖飞镖选择状态。
        // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
        std::snprintf(summary, sizeof(summary), "target=%u open=%u",  // 摘要字段 1 目标 ID、字段 2 闸门状态。
                      message.target_id(), message.open());  // open：0 关闭、1 开启中、2 已开启；target_id 的具体目标含义由 UI 映射。
        RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
        state.dart_select_target_status_sync = std::move(message);  // 保存最新目标与闸门状态。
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
    SentryCtrlResult message;  // 构造哨兵指令回执消息。
    if (!ParseInto(topic, payload, message)) {  // 解析失败无法关联 command_id，直接返回。
        return;  // flat 分发结束，避免再走 nested protobuf 解析。
    }
    // 准备固定容量的 F3 摘要缓冲区，避免每条消息都构造临时格式化字符串。
    char summary[160];
    std::snprintf(summary, sizeof(summary), "cmd=%u result=%u",  // 摘要字段 1 指令编号、字段 2 结果码。
                  message.command_id(), message.result_code());  // result_code=0 成功，其他值均为失败，协议不提供失败原因文本。
    RecordTopicSummary(topic, summary);  // 无论是否超限都记录最近一次实际大小。
    state.sentry_ctrl_result = message;  // 复制而非移动，因为下面还要读取两个字段生成回执文案。
    const std::string result_text = "哨兵指令 " + std::to_string(message.command_id())  // 以指令编号关联审计记录。
                                    + (message.result_code() == 0  // 仅结果码 0 视为成功。
                                               ? " 执行成功"  // 成功文案。
                                               : " 执行失败，结果码 " + std::to_string(message.result_code()));  // 失败时保留原始非零结果码，不臆造原因。
    // 把回执关联到 CommandService 的审计记录：UI 可显示“已提交→已回执/失败”。
    RoboGo::io::CommandService::Default().Acknowledge(  // 把回执交给进程级指令服务，按指令名与编号完成审计。
            "SentryCtrlCommand", message.command_id(), message.result_code() == 0, result_text);  // 关联上行 topic 同名指令、command_id、成功标志和详情。
    AppendSystemLog(state, message.result_code() == 0 ? 0 : 1, result_text);  // 成功记 INFO(0)，失败记 WARNING(1)。
}

}  // namespace RoboGo::mqtt

