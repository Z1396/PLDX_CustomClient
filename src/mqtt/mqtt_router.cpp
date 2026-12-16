// MQTT 下行消息分发实现：静态分发表 + 二分查找。
//
// 上游：主线程从 MqttMessageQueue 取出已到达的 topic/payload 后调用 DispatchMqttMessage。
// 下游：命中表项时进入 handlers_*.cpp，由具体 handler 解析 protobuf 并写 State；
//       未命中时只做“已知未订阅/未知 topic”分流、日志和统计。
// 关键约束：分发表必须按 topic 字典序排列，订阅集合与处理器集合共用该表；
//           解析成功后的时效更新由 TimedScope + ParseInto 统一收口，flat 雷达例外需手动 MarkUpdated。
//
// 为什么用表而不是 if-else 链：
//   1. 新增协议话题只需在表里加一行、在 handlers.hpp 加一个声明，不必在 500 多行的分支链里找位置；
//   2. 原来最坏要比较 22 次字符串、平均 11.5 次，二分后稳定 4~5 次，且 string_view 比较不做 strlen；
//   3. 「已支持哪些 topic」一眼可见，和协议文档能直接对照。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/mqtt_router.hpp"
#include "mqtt/handlers.hpp"
// 区分「协议未知 topic」与「有意不订阅」
#include "protocol/message_metadata.hpp"
namespace RoboGo::mqtt {
namespace {  // 匿名命名空间：分发表仅本编译单元可见。

    // 分发表：必须按 topic 字典序排列（ASCII 序），否则二分查找会漏 topic。
    // 下面的 static_assert 会在编译期拦住插错位置的改动。
    // 新增协议话题时必须同步把模板参数 23 改成新数量，否则编译期就会因元素个数不符而失败。
    constexpr std::array<TopicEntry, 23> kTopicEntries{{  // 23 个已实现下行 topic，数量与 handlers.hpp 声明一致。
            {"Buff", &HandleBuff},  // 2.2.14 增益。
            {"CustomByteBlock", &HandleCustomByteBlock},  // 2.2.20 自定义数据流。
            {"DartSelectTargetStatusSync", &HandleDartSelectTargetStatusSync},  // 2.2.30 飞镖目标与闸门。
            {"Event", &HandleEvent},  // 2.2.7 全局事件。
            {"GameStatus", &HandleGameStatus},  // 2.2.3 比赛全局状态。
            {"GlobalLogisticsStatus", &HandleGlobalLogisticsStatus},  // 2.2.5 全局后勤。
            {"GlobalSpecialMechanism", &HandleGlobalSpecialMechanism},  // 2.2.6 全局特殊机制。
            {"GlobalUnitStatus", &HandleGlobalUnitStatus},  // 2.2.4 基地、前哨与机器人状态。
            {"MapClickInfo", &HandleMapClickInfo},  // 2.2.17 地图打点同步。
            {"PenaltyInfo", &HandlePenaltyInfo},  // 2.2.15 判罚信息。
            {"RadarInfoToClient", &HandleRadarInfoToClient},  // 2.2.19 雷达目标，支持 nested/flat 两种线上格式。
            {"RobotDynamicStatus", &HandleRobotDynamicStatus},  // 2.2.11 机器人实时数据。
            {"RobotInjuryStat", &HandleRobotInjuryStat},  // 2.2.8 受伤统计。
            {"RobotModuleStatus", &HandleRobotModuleStatus},  // 2.2.12 模块状态。
            {"RobotPathPlanInfo", &HandleRobotPathPlanInfo},  // 2.2.16 哨兵轨迹。
            {"RobotPerformanceSelectionSync", &HandleRobotPerformanceSelectionSync},  // 2.2.24 性能选型同步。
            {"RobotPosition", &HandleRobotPosition},  // 2.2.13 坐标与朝向。
            {"RobotRespawnStatus", &HandleRobotRespawnStatus},  // 2.2.9 复活状态。
            {"RobotStaticStatus", &HandleRobotStaticStatus},  // 2.2.10 静态属性与阵营编号。
            {"RuneStatusSync", &HandleRuneStatusSync},  // 2.2.27 能量机关状态。
            {"SentryCtrlResult", &HandleSentryCtrlResult},  // 2.2.32 哨兵指令回执。
            {"SentryStatusSync", &HandleSentryStatusSync},  // 2.2.28 哨兵姿态。
            {"TechCoreMotionStateSync", &HandleTechCoreMotionStateSync},  // 2.2.22 科技核心运动状态。
    // 静态断言 lambda 结束。
    }};

        // 编译期护栏：表是 constexpr，编译器在编译阶段就逐项比较字典序；
    // 谁把新话题插错位置会直接编译失败，不会留到赛场上变成「界面不更新」。
    static_assert(std::is_sorted(kTopicEntries.begin(), kTopicEntries.end(),  // 编译期检查整个数组满足有序比较器。
                                 [](const TopicEntry &lhs, const TopicEntry &rhs) {  // 按 topic 的 string_view 字典序比较相邻项。
                                     return lhs.topic < rhs.topic;  // 严格小于；相同 topic 也会破坏严格有序并触发断言。
                                 // 日志参数续行：不满足排序约束的 topic 条目。
                                 }),
                  // 静态断言说明文本。
                  "kTopicEntries 必须按 topic 字典序排列，否则二分查找会漏 topic");

}  // namespace

namespace {  // 匿名命名空间：分发表仅本编译单元可见。
// handler 执行期间把全局时效表挂到 ParseInto；解析成功才刷新，解析失败保持旧时标。
struct TimedScope {  // RAII 绑定当前 State 的时效表。
    explicit TimedScope(state::TimedState &timed) : previous(detail::g_parse_timed_state) {  // 构造时先保存线程中上一层的指针。
        detail::g_parse_timed_state = &timed;  // 安装本次分发的时效表，供 ParseInto 成功后刷新。
    }
    ~TimedScope() { detail::g_parse_timed_state = previous; }  // 无论 handler 正常返回还是异常展开，都恢复旧上下文。
    TimedScope(const TimedScope &) = delete;  // 禁止拷贝，避免两个作用域互相覆盖恢复值。
    TimedScope &operator=(const TimedScope &) = delete;  // 禁止拷贝赋值，保持单一 RAII 所有者。
    state::TimedState *previous;  // 上一层线程局部上下文；可能为 nullptr。
};
}  // namespace

/**
 * @brief 返回整张分发表的只读视图，供 MQTT 客户端构造订阅包。
 * @return std::span<const TopicEntry>，指向静态 constexpr 数组，零拷贝且生命周期与程序等长。
 * @note 「订阅什么」与「能处理什么」共用这一份定义，新增话题只改表即可，不会出现表里有却漏订阅、
 *       消息永远收不到且界面不报错的情况。
 * @note 调用点在 mqtt_client.cpp 的 ConnectOnce() 订阅阶段，订阅 QoS0；上行发布另用 QoS1。
 */
std::span<const TopicEntry> AllTopics() {
    return kTopicEntries;  // span 指向静态 constexpr 数组，不复制表或字符串。
}

/**
 * @brief 按话题名把一条下行 protobuf 报文分发给对应的处理函数。
 * @param state 全局状态，由命中的 handler 写入；本函数自身不修改它。
 * @param topic 话题名 = 裁判系统消息类型（如 "GlobalUnitStatus"）。
 * @param payload 未解析的 protobuf 原始字节串。
 * @note 由主线程每帧 ProcessMessages() 取空消息队列后调用；IO 协程只负责入队，解析与写 State 全在主线程，
 *       因此 State 不需要加锁。
 * @note 未匹配时的 WARN 是发现「协议新增话题」的唯一线索，排查「界面不更新」时先搜这条日志。
 */
void DispatchMqttMessage(State &state, const std::string &topic, const std::string &payload) {
    // 在分发前集中累计到达统计（主线程，无需原子）；协议调试页据此显示到达率与计数。
    RecordTopicArrival(topic);
    // lower_bound 找「第一个不小于 topic」的表项：比较器只问 entry.topic < key，
    // 所以相等时走 else 分支、不会跳过目标；string_view 比较不做 strlen，23 项稳定 4~5 次比较。
    const auto it = std::lower_bound(kTopicEntries.begin(), kTopicEntries.end(), std::string_view(topic),  // 在有序表中二分查找首个 topic >= 输入的条目。
                                     [](const TopicEntry &entry, std::string_view key) {  // lower_bound 比较器只判断表项是否小于 key。
                                         return entry.topic < key;  // 不比较 payload，也不做大小写转换；topic 必须精确匹配。
                                     // 路由处理器 lambda 结束。
                                     });
    // 双条件缺一不可：前者拦「目标比所有表项都大」，后者拦「目标不存在但落在别的表项上」。
    if (it == kTopicEntries.end() || it->topic != topic) {  // end() 或落在其他 topic 上都表示没有处理器。
        // 已知但有意不订阅的下行（未来若新增此类 topic）：mock broker 会向所有
        // 已连接客户端广播，真实 broker 正常不会推送。用 DEBUG 降噪，且不计入
        // 「未知 topic」统计，避免高频告警刷屏掩盖真正的协议漂移。
        const protocol::MessageMetadata *metadata = protocol::FindMessageMetadata(topic);  // 再查 32 条静态协议元数据，区分有意忽略与真正未知。
        if (metadata != nullptr &&  // 只有已登记消息才可能判定为“有意不订阅”。
            metadata->client_usage == protocol::ClientUsage::NotSubscribed) {  // 当前表中暂无 NotSubscribed 项，此分支为未来扩展保留。
            SPDLOG_DEBUG("忽略有意不订阅的MQTT话题 topic={} bytes={}", topic, payload.size());  // 已知但不订阅的流量仅 DEBUG，不计未知 topic。
            return;  // 有意不订阅：不告警、不计数、不分发。
        }
        // 未匹配说明协议可能新增了话题：打出话题名与长度，是排查「界面不更新」的第一手线索。
        SPDLOG_WARN("收到未处理MQTT话题 topic={} bytes={}", topic, payload.size());  // 未知 topic 保留 WARN，用于发现协议新增或订阅配置错误。
        RecordUnknownTopic(topic);  // 只累计未知次数和最近名字，不按任意 topic 扩展内存表。
        return;  // 真正未知：记录后结束，不能调用 end() 迭代器。
    }
    // 函数指针跳转。第二实参传表里的 it->topic（静态字符串字面量）而不是本次收到的
    // 临时 std::string，handler 只用它打日志，不会留下悬空引用。
    TimedScope timed_scope(state.timed);  // 命中后安装时效上下文，生命周期覆盖整个 handler。
    it->handle(state, it->topic, payload);  // 函数指针调用；handler 边界在各领域文件，路由层不解析具体消息。
}

}  // namespace RoboGo::mqtt


