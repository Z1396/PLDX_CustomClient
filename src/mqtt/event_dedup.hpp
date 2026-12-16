// event_dedup.hpp：触发式下行消息的短期去重。
//
// QoS1 是「至少一次」：断线重连或 PUBACK 丢失时 broker 会重投同一条 PUBLISH。
// 状态快照消息（GameStatus 等）重复覆盖无害，但 Event 会重复写日志、弹 Toast，
// 所以这里按「完整 payload + 到达时间窗口」去重，而不是只看 event_id。
//
// 只保留最近几个事件，窗口 1 秒：同一事件内容在 1 秒内重复到达几乎只可能是重投；
// 超过窗口后允许再次处理，避免把合法的连续同值事件永久吞掉。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>

namespace RoboGo::mqtt {

// 固定容量环形去重器；非线程安全，约定仅由主线程的 Event handler 调用。
class EventDeduplicator {
// 公共接口：去重查询与状态维护。
public:
    // 以下类型与常量定义去重时钟、容量和窗口，接口均不依赖具体系统墙钟。
    // 使用单调时钟，避免系统时间跳变影响 1 秒去重窗口。
    using Clock = std::chrono::steady_clock;
    // 与 Clock 配套的时间点类型，测试可注入任意时刻。
    using TimePoint = Clock::time_point;

    // 最多保存 16 个最近处理的 payload；写满后覆盖最旧槽位。
    static constexpr std::size_t kCapacity = 16;
    // 相同 payload 的去重窗口为 1 秒，窗口边界（<=）仍视为重复。
    static constexpr auto kWindow = std::chrono::seconds(1);

    // 返回 true 表示应当处理并记录本次 payload；false 表示窗口内完全相同的重投。
    bool ShouldProcess(std::string_view payload, TimePoint now);

    // 清空全部槽位与环形游标；换局或重新登录时可用来避免跨会话误判。
    void Reset();

// 内部状态：最近一次事件 key 与时间戳。
private:
    // 单个环形槽位；used=false 时 payload/at 不参与比较。
    struct Entry {
        // 已处理事件的完整 protobuf 原始字节，而非仅 event_id。
        std::string payload;
        // 首次允许处理（写入）该 payload 的单调时钟时刻。
        TimePoint at{};
        // 槽位是否已写入有效记录。
        bool used = false;
    };
    // 固定数组不动态扩容；过期项不会主动清理，只在比较时按时间窗口忽略。
    std::array<Entry, kCapacity> entries_{};
    // 下一次写入的槽位下标，取值始终在 [0, kCapacity)。
    std::size_t next_ = 0;
};

}  // namespace RoboGo::mqtt
