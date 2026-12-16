// 比赛全局类 MQTT 消息处理（协议 2.2.3 ~ 2.2.7）：比赛状态、全局单位、后勤、特殊机制、事件。
//
// 上游：mqtt_router 的 topic 分发表在主线程回调本文件各 Handle* 函数。
// 下游：解析成功后更新 State 中的比赛/全局/事件快照和 F3 最近摘要；
//       全局单位还派生红蓝双方血量、最大血量与弹量，Event 额外写系统日志和顶部 Toast。
// 关键约束：解析失败必须保留旧快照；GlobalUnitStatus 赋值后仍读取原消息，不能提前 move；
//           机器人血量/弹量数组按阵营、每方长度和兵种槽位映射，不能按 UI 数组长度简单二分。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/handlers.hpp"
// kRobotTypeToSlot：兵种 -> 本地槽位映射
#include "app/robot_registry.hpp"
// IsRedRobotId：robot_id 阵营判定单一来源
#include "app/team_util.hpp"
// SPDLOG_*
#include "logging/logging.hpp"
// Event 文案翻译与顶部提示入队
#include "mqtt/event_formatter.hpp"
// QoS1 重投去重
#include "mqtt/event_dedup.hpp"
// F3 页最近字段摘要
#include "mqtt/protocol_stats.hpp"
namespace RoboGo::mqtt {

// 2.2.3 比赛全局状态（5Hz，见协议表 2-1）：局号、比分、阶段、阶段剩余秒数、胜负。
/**
 * @brief 解析并覆盖比赛全局状态快照，供顶部胶囊与阶段提示读取。
 * @param state 全局状态，写入 game_status。
 * @param topic 话题名，仅用于 ParseInto 的解析日志；值恒为 "GameStatus"。
 * @param payload protobuf 序列化的 GameStatus 原始字节。
 * @note 由分发表 DispatchMqttMessage 在主线程回调，5Hz 到达；解析失败保留上一次快照，界面不闪回初始值。
 * @note 2027 移除空中支援后，原「进入比赛阶段重置反制次数」的上升沿逻辑已一并删除。
 */
void HandleGameStatus(State &state, std::string_view topic, const std::string &payload) {
    GameStatus game_status;  // 在栈上构造待解析消息，失败时不触碰 State。
    if (!ParseInto(topic, payload, game_status)) {  // 字段 1~10 按 protobuf 解析；失败已计数并记录日志。
        return;  // 解析失败：保留上一帧 GameStatus，避免比分/阶段闪回。
    }
    // 【2027 变更】空中支援已移除，原「进入比赛中即重置空中支援反制次数」的上升沿处理一并删除。
    char summary[160];  // 固定缓冲区生成 F3 摘要，避免高频路径分配格式化对象。
    std::snprintf(summary, sizeof(summary), "round=%u stage=%u red=%u blue=%u countdown=%ds",  // 摘要对应字段 1 局号、5 阶段、3/4 比分和 6 阶段剩余秒数。
                  game_status.current_round(), game_status.current_stage(),  // 局号从 1 开始；阶段 0~5 的含义见 proto，不在此重新枚举。
                  game_status.red_score(), game_status.blue_score(),  // 红蓝双方得分，单位为分。
                  game_status.stage_countdown_sec());  // 字段 6 为当前阶段剩余时间，单位秒，可为负值的 int32 原样展示。
    RecordTopicSummary(topic, summary);  // 保存最近一条摘要，供协议调试页查看。
    state.game_status = std::move(game_status);  // 解析成功后整体替换快照；optional 由此变为有值。
}

// 2.2.4 全局单位状态（1Hz）：双方基地/前哨站血量、每方 4 台机器人血量 + 己方发弹量、总伤害与控制度。
// 注意：本函数在赋值后仍要读 robot_health()/robot_bullets()，因此不能把消息 move 进 State。
void HandleGlobalUnitStatus(State &state, std::string_view topic, const std::string &payload) {
    GlobalUnitStatus global_unit_status;  // 构造基地、前哨与机器人血量消息。
    if (!ParseInto(topic, payload, global_unit_status)) {  // 解析失败直接返回，旧血量与阵地状态保持不变。
        return;  // Event 解析失败：不执行去重、日志或 Toast。
    }
    // 不能 move：后面还要从这份消息里读 robot_health() / robot_bullets() 派生双方面板数据。
    char summary[160];  // 固定缓冲区生成 F3 摘要，避免高频路径分配格式化对象。
    std::snprintf(summary, sizeof(summary), "base=%u/%u enemy_base=%u/%u robots=%d",  // 依次摘要己方/对方基地当前血量与阵地控制字段；这里的 slash 不是血量/护盾。
                  global_unit_status.base_health(), global_unit_status.base_shield(),  // 字段 1 为己方基地血量；字段 3 在 2027 是基地控制状态而非护盾值。
                  global_unit_status.enemy_base_health(), global_unit_status.enemy_base_shield(),  // 字段 6/8 对应对方基地血量与控制状态。
                  global_unit_status.robot_health_size());  // 字段 11 的 repeated 元素数，用于发现数组口径异常。
    RecordTopicSummary(topic, summary);  // 保存最近一条摘要，供协议调试页查看。
    state.global_unit_status = global_unit_status;  // 先复制完整消息，因为后面还要读取其中的 repeated 数组。

    // 同一份数据驱动左右双方血量面板（弹量只有己方），也是 CustomControl 敌方血量透传的数据源。
    const auto &robot_health = global_unit_status.robot_health();  // 引用字段 11，避免复制机器人血量数组。
    const auto update_robot_health = [](RobotStatus &robot, uint32_t health, uint32_t base_max) {  // 把一个协议血量值写入本地面板，并维护最大血量。
        // 血量会因受伤下降，也会因补血上升
        robot.health = health;  // 当前血量单位为 HP，0 表示机器人战亡（基地则为摧毁）。
        // GlobalUnitStatus 只给当前血量：用「规则基础最大血量」兜底，避免客户端中途接入时
        // 把 306/600 画成满血；同时保留观测到的最大值，兼容敌方科技核心升级后的 450/500/600。
        robot.max_health = std::max(robot.max_health, std::max(health, base_max));  // 最大值只增不减；取历史值、当前血量和基础上限三者最大，兼容中途接入与科技升级。
    };
    // 注意：缺静态状态时这里按蓝方处理（与 WeAreRed 的「缺数据按红方」不同），故用 IsRedRobotId 而非 WeAreRed。
    const bool is_red_team = state.robot_static_status.has_value()  // 只有收到静态状态后才能确定本机阵营。
                             && RoboGo::app::team_util::IsRedRobotId(state.robot_static_status->robot_id());  // 按 robot_id 编号区间判红；缺少静态消息时整体按蓝方映射。
    const auto robot_health_size = robot_health.size();  // 读取数组元素数，2027 标准为双方共 8 项。
    const auto half_robot_health_size = robot_health_size / 2;  // 按前半己方、后半对方计算每方项数；奇数长度时末项不参与映射。

    // 【2027 规范】robot_health 顺序：己方 1,3,4,7 + 对方 1,3,4,7（每方 4 台；2 号是保留位）。
    // 本地血量数组（State::red_robots / blue_robots）共 9 格，布局固定为：
    //   0=重装1 / 1=保留 / 2=步兵3 / 3=步兵4 / 4=步兵5（雷达不上报） / 5=空中6 / 6=哨兵7 / 7=飞镖8 / 8=雷达9。
    // kRobotTypeToSlot[兵种编号] 给出该兵种落在哪一格；2 号保留位不在血量数组里，映射值为 -1（不能直接拿来下标）。
    // 旧协议是每方 5 台（1,2,3,4,7 → 槽位 0,1,2,3,6），这里按一半长度自适应兼容两种口径。
    // 用 kRobotTypeToSlot 把「兵种编号」翻到本地数组槽位，两种长度都能兼容。
    const int client_indices_2027[] = {  // 2027 己方/对方顺序 1、3、4、7 对应的本地槽位。
            RoboGo::app::robot_registry::kRobotTypeToSlot[1],  // 重装 1 映射到槽位 0。
            RoboGo::app::robot_registry::kRobotTypeToSlot[3],  // 步兵 3 映射到槽位 2。
            RoboGo::app::robot_registry::kRobotTypeToSlot[4],  // 步兵 4 映射到槽位 3。
            RoboGo::app::robot_registry::kRobotTypeToSlot[7]};  // 哨兵 7 映射到槽位 6。
    const int client_indices_legacy[] = {0, 1, 2, 3, 6};  // 旧口径 1、2、3、4、7 的兼容槽位表。
    const int *client_indices = half_robot_health_size == 4 ? client_indices_2027 : client_indices_legacy;  // 仅每方 4 项走 2027 映射，其余长度沿用旧表。
    const int robot_types_2027[] = {1, 3, 4, 7};  // 与 client_indices_2027 对齐的兵种编号，用于查基础最大 HP。
    const int robot_types_legacy[] = {1, 2, 3, 4, 7};  // 旧口径兵种编号，数组下标与协议顺序一致。
    const int *robot_types = half_robot_health_size == 4 ? robot_types_2027 : robot_types_legacy;  // 选择与当前数组长度匹配的兵种表。
    // 己方重装的最大血量随科技核心等级提升；敌方科技等级在当前协议里不可见，
    // 只能用基础值兜底并依赖观测到的最大值向上修正。
    const uint32_t own_heavy_max_hp = state.global_logistics_status.has_value()  // 己方重装上限依赖后勤科技等级，缺消息时回退基础值。
            ? RoboGo::app::robot_registry::HeavyMaxHpForTechLevel(  // 按全局后勤字段 3 tech_level 推导重装最大 HP。
                      state.global_logistics_status->tech_level())  // 科技等级是工程机器人曾完成装配的最高难度。
            : RoboGo::app::robot_registry::kRobotTypeBaseMaxHp[1];  // 未知科技等级时使用 1 号重装的基础最大 HP。
    const int health_count = std::min<int>(half_robot_health_size, half_robot_health_size == 4 ? 4 : 5);  // 每方最多处理 4（2027）或 5（旧协议）项，防止越界。
    const int enemy_offset = half_robot_health_size;  // 对方数据从数组后半段的起点开始。

    // 协议约定：数组前半段己方、后半段对方；同一份数据同时驱动左右两侧血量块。
    for (int i = 0; i < health_count; i++) {  // 逐项处理同序的己方与对方血量。
        // 协议约定：前半段为己方，后半段为对方。
        const int self_index = i;  // 己方位于前半段，直接使用 i。
        const int enemy_index = i + enemy_offset;  // 对方位于后半段，加每方长度得到其下标。
        const int client_index = client_indices[i];  // 取得该协议项在 9 格本地机器人数组中的位置。
        const uint32_t base_max_hp =  // 查当前兵种的规则基础最大 HP。
                RoboGo::app::robot_registry::kRobotTypeBaseMaxHp[robot_types[i]];  // robot_types[i] 必须是表内有效兵种编号。
        const uint32_t own_max_hp = robot_types[i] == 1 ? own_heavy_max_hp : base_max_hp;  // 只有己方重装使用科技等级修正，其他兵种仍用基础上限。
        if (is_red_team) {  // 红方本机时前半段为红队。
            update_robot_health(state.red_robots[client_index], robot_health[self_index], own_max_hp);  // 红方前半段是己方，应用己方科技上限。
            update_robot_health(state.blue_robots[client_index], robot_health[enemy_index], base_max_hp);  // 蓝方后半段是敌方，科技等级不可见，使用基础上限与观测最大值。
        } else {  // 蓝方本机时前半段为蓝队。
            update_robot_health(state.blue_robots[client_index], robot_health[self_index], own_max_hp);  // 蓝方前半段是己方。
            update_robot_health(state.red_robots[client_index], robot_health[enemy_index], base_max_hp);  // 红方后半段是敌方。
        }
    }

    // 处理弹量
    // 协议 2.2.4 原文：robot_bullets 是「己方机器人剩余累计发弹量」，顺序与 robot_health 前半段
    // 一致（1/3/4/7），共 4 项。所以**不能**简单地按 size/2 当双方各一半——那样只会写进前两台，
    // 步兵 3/4 和哨兵的弹量永远显示 0。部分模拟器会按双方各 4 项（共 8 项）发，两种都兼容。
    const auto &robot_bullets = global_unit_status.robot_bullets();  // 引用字段 12；其语义是剩余累计发弹量/允许发弹量，不是已发射总数。
    const auto robot_bullets_size = robot_bullets.size();  // 读取实际元素数，兼容仅己方与双方数组两种实现。
    // 协议标准口径：只有己方
    const bool bullets_own_side_only = (robot_bullets_size == 4);  // 标准 2027 为己方 1/3/4/7 共 4 项；不能按双方长度除以 2。
    const auto half_robot_bullets_size =  // 双方口径时取一半，仅己方口径直接保留 4。
            bullets_own_side_only ? robot_bullets_size : robot_bullets_size / 2;  // 据此得到每侧需要遍历的项数。
    for (int i = 0; i < static_cast<int>(half_robot_bullets_size); i++) {  // 按每侧项数遍历，避免把仅己方 4 项误当双方各 2 项。
        // 默认认为协议顺序与本地数组一一对应
        int index = i;  // 默认下标一一对应，下面按长度修正历史协议的空洞。
        // 每方长度决定兵种编号 -> 槽位的映射；4 项就是 2027 的 1/3/4/7。
        if (half_robot_bullets_size == 4) {  // 2027 四项顺序为 1、3、4、7。
            // 2027：1,3,4,7 -> 槽位 0,2,3,6
            index = client_indices_2027[i];  // 映射到本地槽位 0、2、3、6。
        } else if (half_robot_bullets_size == 6) {  // 兼容每侧 6 项的历史扩展顺序。
            // 1 2 3 4 6 7：第 5 项起是 6 号和 7 号，跳过本地 5 号（步兵，雷达不上报）槽位
            if (i >= 4) {  // 第 5 项起对应 6 号空中与 7 号哨兵。
                index = i + 1;  // 下标后移一位。
            }
        } else if (half_robot_bullets_size == 5) {  // 兼容每侧 5 项的历史顺序。
            // 1 3 4 6 7：第 4、5 项后移两位（跳过 2 号保留位与 5 号），第 2、3 项后移一位
            if (i >= 3) {  // 第 4、5 项需要跳过保留位与废弃槽位。
                index = i + 2;  // 下标后移两位。
            } else if (i >= 1) {  // 第 2、3 项只需越过 2 号保留位。
                index = i + 1;  // 下标后移一位。
            }
        }

        if (bullets_own_side_only) {  // 标准仅己方数组：没有对方弹量可更新。
            // 只有己方 4 项：全部写到己方数组，对方保持未同步（0），面板会显示未知而不是假的 0。
            if (is_red_team) {  // 红方本机时前半段为红队。
                state.red_robots[index].bullets = robot_bullets[i];  // 直接保存协议 int32 值；未同步的对方保持原默认值。
            } else {  // 蓝方本机时前半段为蓝队。
                state.blue_robots[index].bullets = robot_bullets[i];  // 写入己方对应机器人的剩余发弹额度。
            }
            continue;  // 己方单项处理完毕，跳过下面的双方索引计算。
        }

        int red_index;  // 红队在双方数组中的下标。
        int blue_index;  // 蓝队在双方数组中的下标。
        if (is_red_team) {  // 红方本机时前半段为红队。
            red_index = i;  // 红队取前半段。
            blue_index = i + static_cast<int>(half_robot_bullets_size);  // 蓝队取后半段。
        } else {  // 蓝方本机时前半段为蓝队。
            red_index = i + static_cast<int>(half_robot_bullets_size);  // 红队取后半段。
            blue_index = i;  // 蓝队取前半段。
        }
        if (red_index < static_cast<int>(robot_bullets_size)) {  // 写入前再次检查实际数组长度。
            state.red_robots[index].bullets = robot_bullets[red_index];  // 更新红队该槽位的弹量。
        }
        if (blue_index < static_cast<int>(robot_bullets_size)) {  // 防止部分模拟器只发送单侧数组。
            state.blue_robots[index].bullets = robot_bullets[blue_index];  // 更新蓝队该槽位的弹量。
        }
    }
}

// 2.2.5 全局后勤信息（1Hz）：剩余经济、累计经济、科技等级、加密等级。
/**
 * @brief 解析并覆盖全局后勤快照，供开局面板显示经济、科技与加密等级。
 * @param state 全局状态，写入 global_logistics_status。
 * @param topic 话题名，仅用于解析日志；值恒为 "GlobalLogisticsStatus"。
 * @param payload protobuf 序列化的 GlobalLogisticsStatus 原始字节。
 * @note 该消息只有经济/科技/加密三类字段，**不含「是否在补给区」**；兑换允许发弹量按钮的
 *       唯一解锁依据是 Buff type=6，不能从这里推断。
 * @note 1Hz 推送；ParseInto 失败直接返回并保留旧值，避免按钮状态抖动。
 */
void HandleGlobalLogisticsStatus(State &state, std::string_view topic, const std::string &payload) {
    GlobalLogisticsStatus global_logistics_status;  // 构造经济、科技与加密等级消息。
    if (ParseInto(topic, payload, global_logistics_status)) {  // 只有解析成功才生成摘要并覆盖快照。
        char summary[160];  // 固定缓冲区生成 F3 摘要，避免高频路径分配格式化对象。
        std::snprintf(summary, sizeof(summary), "economy=%u total_economy=%llu tech=%u enc=%u",  // 摘要依次对应剩余经济、累计经济、科技等级与加密等级。
                      global_logistics_status.remaining_economy(),  // 字段 1，当前剩余经济。
                      static_cast<unsigned long long>(global_logistics_status.total_economy_obtained()),  // 字段 2 为 uint64，转成 printf 需要的 unsigned long long。
                      global_logistics_status.tech_level(),  // 字段 3，己方科技等级。
                      global_logistics_status.encryption_level());  // 字段 4，己方加密等级。
        RecordTopicSummary(topic, summary);  // 保存最近一条摘要，供协议调试页查看。
        state.global_logistics_status = std::move(global_logistics_status);  // 移动覆盖最新后勤快照，同时供重装最大 HP 推导。
    }
}

// 2.2.6 全局特殊机制（1Hz）：堡垒占领计时等机制 ID 与时间参数。
void HandleGlobalSpecialMechanism(State &state, std::string_view topic, const std::string &payload) {
    GlobalSpecialMechanism global_special_mechanism;  // 构造特殊机制 ID 与时间数组消息。
    // 解析成功后才更新机制列表并刷新该 topic 时效。
    if (ParseInto(topic, payload, global_special_mechanism)) {
        char summary[160];  // 固定缓冲区生成 F3 摘要，避免高频路径分配格式化对象。
        std::snprintf(summary, sizeof(summary), "mechanisms=%d", global_special_mechanism.mechanism_id_size());  // 字段 1 的 ID 个数；字段 2 的对应秒数不在摘要展开。
        RecordTopicSummary(topic, summary);  // 保存最近一条摘要，供协议调试页查看。
        state.global_special_mechanism = std::move(global_special_mechanism);  // 整体保存机制列表；ID 1/2 与秒数的对应由 UI 解释。
    }
}

// 2.2.7 比赛事件（触发式，event_id 1~16）：击杀、前哨站被毁、能量机关、阵地控制、装配结果等。
// 事件既要写进系统日志，重要事件还要推一条顶部提示（2027 的致盲等窗口只有几秒，日志来不及看）。
void HandleEvent(State &state, std::string_view topic, const std::string &payload) {
    Event event;  // 构造 event_id 与 param 两字段事件。
    if (!ParseInto(topic, payload, event)) {  // 解析失败由 ParseInto 记录，且不能进入去重或文案格式化。
        return;  // 命中 1 秒内相同 payload：作为 QoS1 重投丢弃。
    }
    // QoS1 重投去重：必须在写日志/Toast 之前判断，保证同一事件只产生一次业务副作用。
    static EventDeduplicator deduplicator;  // 函数内静态实例跨消息保留，仅主线程访问。
    if (!deduplicator.ShouldProcess(payload, EventDeduplicator::Clock::now())) {  // 以完整原始 payload 和当前单调时间判断 1 秒内重投。
        SPDLOG_DEBUG("忽略 QoS1 重投的 Event event_id={}", event.event_id());  // 重投只记 DEBUG，避免正常赛场刷屏。
        return;  // 命中 1 秒内相同 payload：作为 QoS1 重投丢弃。
    }
    //FormatEventText表示格式化事件文本，用于系统日志和顶部提示
    const std::string text = FormatEventText(event);  // 按 event_id 1~16 和字符串 param 生成中文文案。
    char summary[160];  // 固定缓冲区生成 F3 摘要，避免高频路径分配格式化对象。
    std::snprintf(summary, sizeof(summary), "event_id=%d param=%s",  // 保留原始事件编号和参数，便于排查未识别扩展。
                  static_cast<int>(event.event_id()), event.param().c_str());  // event_id 是 int32；param 可能含逗号，按原样放入摘要。
    RecordTopicSummary(topic, summary);  // 保存最近一条摘要，供协议调试页查看。
    // 按事件级别着色：摧毁/飞镖/攻击红，控制权/装配琥珀
    AppendSystemLog(state, EventLogLevel(event.event_id()), text);  // 所有去重后的有效事件都写系统日志，级别由编号映射。
    // 按事件号决定是否弹提示
    PushEventToast(state, event.event_id(), text);  // 仅重要事件进入顶部提示，其余编号在函数内直接忽略。
}

}  // namespace RoboGo::mqtt


