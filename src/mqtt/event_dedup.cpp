// event_dedup.cpp：EventDeduplicator 实现。
//
// 上游：HandleEvent 在 protobuf 解析成功后、写日志和 Toast 前调用 ShouldProcess。
// 下游：返回 false 时业务直接丢弃本次重投；返回 true 时才产生日志、事件流与提示副作用。
// 关键约束：只按完整 payload 和 1 秒稳态时钟窗口判断；不解析 event_id，也不跨线程共享实例。
// 换局或重新登录时由拥有者调用 Reset，避免上一会话的相同事件被误判为重投。
#include "mqtt/event_dedup.hpp"
// MQTT 消息处理与事件去重均属于该命名空间。
namespace RoboGo::mqtt {

/**
 * @brief 判断一条 Event payload 是否应作为新事件处理，并在接受时记录它。
 * @param payload 已成功解析的原始 protobuf 字节串；按完整内容比较，而非只比较事件编号。
 * @param now 本次到达的稳态时钟时刻，由调用方注入以便测试窗口边界。
 * @return true=首次出现或已超过去重窗口，应继续业务处理；false=窗口内完全相同的重投。
 * @note 命中旧记录不会刷新时间；接受新事件会覆盖环形游标处的旧槽位。
 */
bool EventDeduplicator::ShouldProcess(const std::string_view payload, const TimePoint now) {
    // 1) 线性检查全部槽位：容量只有 16，无需额外哈希索引。
    for (const auto &entry : entries_) {
        // 三个条件分别排除空槽、要求完整字节相同，并限制在 1 秒窗口内。
        // now 早于 at 时差值为负，也会满足 <=；调用方应传入单调且非回退的时刻。
        if (entry.used && entry.payload == payload && now - entry.at <= kWindow) {
            // 命中重投：不刷新 at，也不新增记录，业务层必须跳过日志与 Toast。
            return false;
        }
    }
    // 2) 未命中则允许处理，并复制 payload 到当前环形槽；旧条目被覆盖即淘汰。
    entries_[next_] = Entry{std::string(payload), now, true};
    // 游标循环前进；kCapacity 为编译期非零常量，取模安全。
    next_ = (next_ + 1) % kCapacity;
    // 首次出现或已超出窗口的相同内容都作为新事件处理。
    return true;
}

/**
 * @brief 清空全部去重记录并把环形游标复位到首个槽位。
 * @note 不释放固定数组容量；重置后所有 used=false，旧 payload 不再参与比较。
 */
void EventDeduplicator::Reset() {
    // 逐个值初始化：清空 payload 字符串、时刻归零并把 used 置为 false。
    for (auto &entry : entries_) {
        // 用默认 Entry 覆盖当前槽位，确保字符串内容和时间戳都不残留。
        entry = Entry{};
    }
    // 下次从数组头部开始写入，保持重置后的确定状态。
    next_ = 0;
}

}  // namespace RoboGo::mqtt
