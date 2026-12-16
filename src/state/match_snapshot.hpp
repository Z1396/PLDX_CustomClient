// match_snapshot.hpp：裁判系统下行的比赛快照（只读数据源）。
// 从原 State 中拆出：所有协议消息快照、由快照派生的本地展示数据、数据时效表。
// 规则/UI/指令模块可以只依赖本头，不必再依赖日志、Toast 等纯界面状态。
// 线程与不变量：快照本身不做内部同步，约定由主线程消息处理与 UI 读写；optional 表示本运行期是否收到过对应消息。
// 时效字段 timed 独立记录各 topic 的更新时间、来源和 Lost 状态，不改变协议快照字段的内容。

#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <messages.pb.h>
// [/pch-split]
#include "state/timed_state.hpp"

namespace RoboGo::state {

// 单个机器人的血量/弹量状态（UI 展示用）。
struct RobotStatus {
    // 当前血量。
    uint32_t health = 0;
    // 历史最大血量（用于计算血条比例，仅在刷新时向上更新）。
    uint32_t max_health = 0;
    // 允许发弹量（剩余弹药兑换额度）。
    int32_t bullets = 0;
};

// 带更新时间戳的 Buff，用于计算剩余有效时间并自动过期清理。
struct BuffWithTimestamp {
    // 协议下发的增益本体（类型、增益值、剩余时间等）
    Buff buff;
    // 收到该 Buff 的本地时刻。
    std::chrono::steady_clock::time_point update_time;
};

// 全局比赛快照：聚合所有裁判系统 MQTT 话题解析后的最新值。
struct MatchSnapshot {
    // 【2.2.3 比赛全局状态 · 5Hz】当前局号/总局数、红蓝双方比分、比赛阶段、剩余时间等。
    std::optional<GameStatus> game_status;

    // 【2.2.4 全局单位状态 · 1Hz】基地/前哨血量、双方机器人血量、控制度等。
    std::optional<GlobalUnitStatus> global_unit_status;

    // 【2.2.5 全局后勤信息 · 1Hz】经济、科技等级、加密等级。
    std::optional<GlobalLogisticsStatus> global_logistics_status;

    // 【2.2.6 全局特殊机制 · 1Hz】堡垒占领等特殊机制计时。
    std::optional<GlobalSpecialMechanism> global_special_mechanism;

    // 【2.2.8 机器人受伤统计 · 1Hz】本次存活期间的累计受伤明细。
    std::optional<RobotInjuryStat> robot_injury_stat;

    // 【2.2.9 复活状态 · 1Hz】待复活、读条进度、金币复活条件。
    std::optional<RobotRespawnStatus> robot_respawn_status;

    // 【2.2.10 机器人静态属性 · 1Hz】robot_id、兵种、等级、最大血量/热量等。
    std::optional<RobotStaticStatus> robot_static_status;

    // 【2.2.11 机器人实时数据 · 10Hz】血量、热量、弹量、缓冲能量等 HUD 实时值。
    std::optional<RobotDynamicStatus> robot_dynamic_status;

    // 【2.2.12 模块运行状态 · 1Hz】电源、RFID、图传、42mm 安装权限等模块在线状态。
    std::optional<RobotModuleStatus> robot_module_status;

    // 【2.2.13 机器人坐标与朝向 · 1Hz】世界坐标与 yaw。
    std::optional<RobotPosition> robot_position;

    // 【2.2.14 Buff 增益 · 触发 + 1Hz 续期】当前生效的全部增益。
    std::vector<BuffWithTimestamp> active_buffs;

    // 【2.2.15 判罚信息 · 触发式】最近一次判罚类型与持续秒数。
    std::optional<PenaltyInfo> penalty_info;

    // 收到 PenaltyInfo 的本地时刻，用于换算判罚倒计时。
    std::chrono::steady_clock::time_point penalty_received_time;

    // 【2.2.16 哨兵轨迹规划 · 触发式】哨兵意图与相对位移序列。
    std::optional<RobotPathPlanInfo> robot_path_plan_info;

    // 【2.2.17 地图点击标记 · 触发式】打点同步信息。
    std::optional<MapClickInfo> map_click_info;

    // 【2.2.19 雷达目标信息 · 触发式】对方/己方机器人坐标。
    std::optional<RadarInfoToClient> radar_info_to_client;

    // 【2.2.20 自定义数据流 · 50Hz】机器人经图传链路上报的 ≤300B 数据。
    std::optional<CustomByteBlock> custom_byte_block;

    // 【2.2.22 科技核心运动状态 · 1Hz】装配难度、核心状态、能量单元步骤。
    std::optional<TechCoreMotionStateSync> tech_core_motion_state_sync;

    // 【2.2.24 性能体系同步 · 1Hz】发射机构/底盘/哨兵控制方式。
    std::optional<RobotPerformanceSelectionSync> robot_performance_selection_sync;

    // 收到上一帧性能体系同步的本地时刻，用于避免回弹覆盖用户手动选型。
    std::chrono::steady_clock::time_point last_received_robot_performance_selection_sync;

    // 【2.2.27 能量机关状态 · 1Hz】状态、灯臂数、平均环数。
    std::optional<RuneStatusSync> rune_status_sync;

    // 【2.2.28 哨兵姿态 · 1Hz】姿态、弱化、强化状态。
    std::optional<SentryStatusSync> sentry_status_sync;

    // 【2.2.30 飞镖目标选择 · 1Hz】目标 ID 与闸门状态。
    std::optional<DartSelectTargetStatusSync> dart_select_target_status_sync;

    // 【2.2.32 哨兵控制指令结果 · 触发式】command_id 与执行结果。
    std::optional<SentryCtrlResult> sentry_ctrl_result;

    // 上一次下发 CustomControl 的本地时刻；从未发送时为空。
    std::optional<std::chrono::steady_clock::time_point> last_custom_control_publish_time;

    // 双方 9 台机器人的血量/弹量快照，索引与协议兵种顺序一致。
    RobotStatus red_robots[9];
    // 蓝方 9 个兵种槽位的血量/弹量；具体哪些下标有效由 robot_registry 的映射表决定。
    RobotStatus blue_robots[9];

    // 下行 topic 的时效表：解析成功后自动刷新；断链时标记 Lost。
    TimedState timed;
};

}  // namespace RoboGo::state
