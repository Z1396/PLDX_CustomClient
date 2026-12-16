// mqtt_message_queue_test.cpp：有界 MQTT 队列的合并、顺序、背压、停止与索引回归测试。
//
// 测试策略：不依赖网络、broker、protobuf 或测试框架，直接编译队列实现。
// 单线程用例验证 FIFO、topic 隔离、可靠消息屏障、批量上限和统计口径；
// 并发用例用条件变量计数与短超时确认生产者确实阻塞，再验证消费唤醒和 Stop 唤醒，
// 最后通过多轮混合操作覆盖 map/list 索引失效后的重新入队。
#include <chrono>   // 生产者等待超时与轮询间隔。
#include <cstdio>   // 断言失败和测试汇总输出。
#include <future>   // promise/future：接收工作线程的 Enqueue 结果并判断是否超时。
#include <string>   // topic、payload 和动态测试名称。
#include <thread>   // 启动阻塞生产者并 join 回收。
#include <vector>   // 期望/实际批量消息数组。

#include "io/mqtt_message_queue.hpp"  // 被测有界合并队列。

namespace {

using RoboGo::io::MqttMessageQueue;  // 队列类型。
using Message = MqttMessageQueue::Message;  // topic/payload 消息对。
using namespace std::chrono_literals;  // 支持 2s、20ms、1s 字面量。

int checks = 0;    // 本独立可执行文件的断言数。
int failures = 0;  // 失败数。

// 布尔断言：失败只打印不中断，一次运行看全所有回归点。
void Check(bool condition, const char *what) {
    ++checks;  // 累计检查。
    // 条件不成立时累计失败。
    if (!condition) {
        ++failures;                     // 记录失败。
        std::printf("FAIL %s\n", what);  // 输出失败检查点。
    }
}

// 数值断言：测试计数均远小于 long long 范围，显式转换避免无符号计数的隐式符号转换。
template <typename Actual, typename Expected>
// 数值断言：转为 long long 后比较，失败时输出期望与实际。
void CheckEq(Actual actual, Expected expected, const char *what) {
    const auto actual_value = static_cast<long long>(actual);    // 统一实际值类型。
    const auto expected_value = static_cast<long long>(expected);  // 统一期望值类型。
    ++checks;  // 累计检查。
    // 值不相等时累计失败并打印差异。
    if (actual_value != expected_value) {
        ++failures;  // 记录失败。
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected_value, actual_value);  // 同时打印期望和实际。
    }
}

// 轮询带锁快照，只用于并发测试中确认生产者已经进入等待。
// predicate 通常读取 stats().backpressure_waits；超时后再求值一次，避免边界竞争。
template <typename Predicate>
// 轮询等待谓词成立，超时返回 false。
bool WaitUntil(Predicate predicate, const std::chrono::milliseconds timeout = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;  // 计算等待截止时间。
    // 在 deadline 之前重复检查谓词。
    while (std::chrono::steady_clock::now() < deadline) {
        // 条件满足立即返回 true。
        if (predicate()) {
            return true;  // 条件已满足，通常表示生产者已开始等待。
        }
        std::this_thread::sleep_for(1ms);  // 短暂休眠，避免忙等占满 CPU。
    }
    return predicate();  // 超时后做最后一次无休眠检查并返回结果。
}

// 同 topic 状态在出队前反复合并，必须保留首次入队的位置和最新 payload。
void TestCoalescingOrderAndDepth() {
    MqttMessageQueue queue(8);              // 容量足够大，本用例不会触发背压。
    CheckEq(queue.capacity(), 8, "capacity accessor");  // 构造容量应可通过访问器读回。

    Check(queue.Enqueue({"RobotStatus", "old-status"}, true), "enqueue first status");  // 建立状态 topic 的首个节点。
    Check(queue.Enqueue({"RobotPosition", "old-position"}, true), "enqueue other topic");  // 插入不同 topic，验证不会误合并。
    Check(queue.Enqueue({"RobotStatus", "new-status"}, true), "merge same topic");  // 同 topic 新 payload 覆盖旧值。

    auto stats = queue.stats();  // 获取锁内统计快照。
    CheckEq(stats.depth, 2, "merge keeps depth");  // 合并只替换 payload，不新增深度。
    CheckEq(stats.peak, 2, "merge does not raise peak");  // 峰值仍为两个节点。
    CheckEq(stats.merged, 1, "merge counter increments");  // 恰好发生一次覆盖。
    CheckEq(stats.enqueued, 3, "accepted calls include merge");  // 三次成功 Enqueue 都计入，包括合并。
    CheckEq(stats.appended, 2, "append count excludes merge");  // 实际新节点只有两个。

    Message message;  // 复用出队载体。
    Check(queue.TryDequeue(message), "dequeue merged status");  // 队首应是最初插入的 RobotStatus。
    // 断言合并后 payload 为最新值且位置不变。
    Check(message.first == "RobotStatus" && message.second == "new-status",
          "latest payload retains original topic position");  // 位置不变但 payload 必须最新。
    Check(queue.TryDequeue(message), "dequeue following position");  // 再取第二个 topic。
    // 断言不同 topic 消息未被覆盖。
    Check(message.first == "RobotPosition" && message.second == "old-position",
          "other topic is not overwritten");  // 不同 topic 的消息不能被覆盖。
    Check(!queue.TryDequeue(message), "queue empty after drain");  // 两个节点取完后应返回 false。

    // 出队后索引必须清除；重新入队应创建节点而不是合并到已销毁的迭代器。
    Check(queue.Enqueue({"RobotStatus", "after-drain"}, true), "enqueue after drain");  // 清空后重新建立同 topic。
    stats = queue.stats();  // 刷新统计。
    CheckEq(stats.depth, 1, "re-enqueue after drain grows depth");  // 必须新增节点而非消失到旧索引。
    CheckEq(stats.merged, 1, "removed topic index does not merge new generation");  // 累计合并数不应因新入队增加。
}

// 普通消息永远不能被覆盖；不同 topic 的可合并状态也不能互相替换。
void TestReliableAndTopicIsolation() {
    MqttMessageQueue queue(8);  // 容量 8 足以容纳本用例所有节点。
    Check(queue.Enqueue({"Event", "event-0"}, false), "first reliable event");  // 普通消息 0。
    Check(queue.Enqueue({"Event", "event-1"}, false), "second reliable event");  // 同 topic 普通消息 1 仍须独立排队。
    Check(queue.Enqueue({"RobotStatus", "status-0"}, true), "status topic a");  // 状态 topic A 首帧。
    Check(queue.Enqueue({"RobotPosition", "position-0"}, true), "status topic b");  // 状态 topic B 首帧。
    Check(queue.Enqueue({"RobotStatus", "status-1"}, true), "update status topic a");  // 只更新 A。
    Check(queue.Enqueue({"RobotPosition", "position-1"}, true), "update status topic b");  // 只更新 B。

    auto stats = queue.stats();  // 获取深度和合并计数。
    CheckEq(stats.depth, 4, "reliable messages and distinct topics remain distinct");  // 两条可靠消息加两个状态节点。
    CheckEq(stats.merged, 2, "only matching coalescible topics merge");  // 每个状态 topic 各合并一次。

    // 期望队列按首次入队位置排列。
    std::vector<Message> expected{
        // 第一条为 event-0。
        {"Event", "event-0"},
        // 消息项：Event 主题。
        {"Event", "event-1"},
        // 消息项：RobotStatus 主题。
        {"RobotStatus", "status-1"},
        // 消息项：RobotPosition 主题。
        {"RobotPosition", "position-1"},
    };  // 按首次入队位置排列的期望队列。
    const auto actual = queue.Drain(10);  // 一次取空，上限大于当前深度。
    Check(actual == expected, "FIFO order and payloads after isolated merges");  // 验证顺序、topic 和最终 payload。

    // 普通消息是同 topic 的顺序屏障：后来的状态不能越过它合并到更早的状态节点。
    Check(queue.Enqueue({"RobotStatus", "state-before"}, true), "state before reliable barrier");  // 屏障前旧状态。
    Check(queue.Enqueue({"RobotStatus", "reliable-barrier"}, false), "reliable same-topic barrier");  // 插入可靠屏障。
    Check(queue.Enqueue({"RobotStatus", "state-after"}, true), "state after barrier");  // 屏障后新状态节点。
    Check(queue.Enqueue({"RobotStatus", "state-after-2"}, true), "merge only state after barrier");  // 只能合并屏障后的节点。
    const auto barrier_messages = queue.Drain(10);  // 取空三条消息。
    CheckEq(barrier_messages.size(), 3, "barrier prevents merge across reliable message");  // 若跨越屏障合并，节点数会少于 3。
    // 节点数为 3 时逐条校验内容与顺序。
    if (barrier_messages.size() == 3) {
        Check(barrier_messages[0].second == "state-before", "old state stays before barrier");  // 旧状态仍在屏障前。
        Check(barrier_messages[1].second == "reliable-barrier", "reliable payload not overwritten");  // 可靠消息不能被状态覆盖。
        Check(barrier_messages[2].second == "state-after-2", "new state stays after barrier");  // 新状态位于屏障后且保留最新值。
    }
}

// 容量为 1 时，第二条可靠消息必须阻塞；消费腾出空间后生产者继续且消息不丢。
void TestReliableBackpressure() {
    MqttMessageQueue queue(1);  // 最小容量，便于确定性制造满队列。
    Check(queue.Enqueue({"Event", "first"}, false), "fill capacity one");  // 第一条立即入队。

    std::promise<bool> enqueue_promise;       // 工作线程用它回传 Enqueue 返回值。
    auto enqueue_future = enqueue_promise.get_future();  // 主线程等待该 future。
    // 启动生产者线程：第二条可靠消息在满队列上阻塞。
    std::thread producer([&queue, &enqueue_promise] {
        enqueue_promise.set_value(queue.Enqueue({"Event", "second"}, false));  // 第二条在满队列上阻塞，完成后写回结果。
    // 生产者线程结束。
    });

    // 等待统计显示生产者已进入背压等待。
    Check(WaitUntil([&queue] { return queue.stats().backpressure_waits == 1; }),
          "producer enters full-queue wait");  // 先确认生产者已进入背压等待，避免与后续短超时竞争。
    // 未释放空间前入队 future 应超时。
    Check(enqueue_future.wait_for(20ms) == std::future_status::timeout,
          "reliable producer blocks before space is released");  // 未腾位前 20ms 内不得完成。
    CheckEq(queue.stats().depth, 1, "blocked producer does not exceed capacity");  // 阻塞期间深度不能越界。

    Message message;  // 消费者出队载体。
    Check(queue.TryDequeue(message), "consumer frees one slot");  // 取走队首并唤醒生产者。
    Check(message.second == "first", "first reliable message delivered");  // 先消费第一条。
    // 消费者腾出空位后，生产者应在 1 秒内完成。
    Check(enqueue_future.wait_for(1s) == std::future_status::ready,
          "producer resumes after consumer dequeue");  // 生产者应在 1 秒内被唤醒并完成。
    producer.join();  // 回收工作线程；此时 future 已 ready。
    Check(enqueue_future.get(), "blocked reliable enqueue succeeds after resume");  // 空位出现后入队必须成功。

    Check(queue.TryDequeue(message), "second reliable message delivered");  // 再取阻塞期间保存的第二条。
    Check(message.second == "second", "blocked reliable payload is not lost");  // 被唤醒后不能丢消息或写错 payload。
    CheckEq(queue.stats().backpressure_waits, 1, "one blocked call counted once");  // 同一次等待即使多次唤醒也只计一次。
    CheckEq(queue.stats().peak, 1, "capacity bound reflected in peak");  // 峰值受容量限制始终为 1。
}

// Stop 必须唤醒满队列上的生产者并返回 false；已入队消息仍允许消费者排空。
void TestStopWakesProducerAndDrainsRemainder() {
    MqttMessageQueue queue(1);  // 容量 1 制造阻塞。
    Check(queue.Enqueue({"Event", "remaining"}, false), "fill queue before stop");  // 预置一条停止后仍应保留的消息。

    std::promise<bool> enqueue_promise;       // 回传被 Stop 唤醒后的 Enqueue 结果。
    auto enqueue_future = enqueue_promise.get_future();  // 主线程持有结果 future。
    // 启动生产者线程：第二条消息阻塞等待 Stop 唤醒。
    std::thread producer([&queue, &enqueue_promise] {
        enqueue_promise.set_value(queue.Enqueue({"Event", "blocked"}, false));  // 第二条可靠消息先阻塞，Stop 后应失败。
    // 生产者线程结束。
    });

    // 等待统计显示生产者处于背压等待。
    Check(WaitUntil([&queue] { return queue.stats().backpressure_waits == 1; }),
          "second producer is waiting before stop");  // 确保 Stop 前确实存在等待者。
    queue.Stop();  // 停止队列并广播唤醒全部生产者。
    // Stop 必须在 1 秒内唤醒阻塞生产者。
    Check(enqueue_future.wait_for(1s) == std::future_status::ready,
          "stop wakes blocked producer");  // 停止必须在 1 秒内解除阻塞。
    producer.join();  // 回收生产者线程。
    Check(!enqueue_future.get(), "stopped blocked enqueue returns false");  // 被唤醒的入队应被拒绝。
    Check(queue.stopped(), "stopped accessor reflects stop");  // stopped 状态应对调用方可见。

    const auto stopped_before = queue.stats().stopped_enqueue;  // 读取当前停止拒绝计数。
    CheckEq(stopped_before, 1, "woken waiter counted as stopped rejection");  // 仅被唤醒的一个等待者计一次。
    Check(!queue.Enqueue({"Event", "later"}, false), "enqueue rejected after stop");  // 停止后的新调用立即失败。
    CheckEq(queue.stats().stopped_enqueue, 2, "post-stop rejection counted");  // 新拒绝再累加一次。

    queue.Stop();  // 重复 Stop 验证幂等。
    queue.Stop();  // 再次重复调用。
    Check(queue.stopped(), "repeated stop is idempotent");  // 停止状态保持 true。
    CheckEq(queue.stats().stopped_enqueue, 2, "repeated stop alone adds no rejection");  // Stop 本身不算入队拒绝。

    Message message;  // 出队载体。
    Check(queue.TryDequeue(message), "remaining message can be dequeued after stop");  // Stop 不清空已入队消息。
    Check(message.second == "remaining", "stop preserves already queued payload");  // 原 payload 必须保留。
    Check(!queue.TryDequeue(message), "stopped queue becomes empty after drain");  // 排空后返回 false。
}

// Drain 必须遵守 max_messages，peak 记录历史最大深度，0 表示不取消息。
void TestDrainLimitAndPeak() {
    MqttMessageQueue queue(8);  // 容量足够一次放入 5 个测试节点。
    // 连续入队 5 个不同 topic（偶数可合并、奇数不可合并）。
    for (int i = 0; i < 5; ++i) {
        // 断言每次入队成功。
        Check(queue.Enqueue({"topic/" + std::to_string(i), std::to_string(i)}, i % 2 == 0),
              "enqueue drain fixture");  // 偶数 topic 可合并、奇数不可合并，构造混合队列。
    }
    Check(queue.Enqueue({"topic/0", "latest"}, true), "merge in drain fixture");  // 合并 topic/0，不增加深度。

    auto stats = queue.stats();  // 入队后的统计快照。
    CheckEq(stats.depth, 5, "drain fixture depth");  // 5 个不同 topic 各占一个节点。
    CheckEq(stats.peak, 5, "peak equals maximum pre-drain depth");  // 历史峰值为 5。
    Check(queue.Drain(0).empty(), "drain zero returns no messages");  // 上限 0 必须返回空数组。
    CheckEq(queue.stats().depth, 5, "drain zero preserves depth");  // 0 条出队不能改变队列。

    auto first = queue.Drain(2);  // 最多取两条。
    CheckEq(first.size(), 2, "drain respects max messages");  // 返回数量严格等于上限与深度的较小值。
    // 取到两条时校验顺序与合并后的 payload。
    if (first.size() == 2) {
        // 首条为合并后的 topic/0，次条为 topic/1。
        Check(first[0].second == "latest" && first[1].second == "1",
              "drain preserves FIFO and merged payload");  // 首条是合并后的 topic/0，次条是 topic/1。
    }
    stats = queue.stats();  // 刷新统计。
    CheckEq(stats.depth, 3, "depth decreases by drained count");  // 剩余 3 个节点。
    CheckEq(stats.peak, 5, "drain does not lower historical peak");  // 峰值只增不减。
    CheckEq(stats.dequeued, 2, "dequeued counter tracks drain");  // Drain 每条都累计出队数。

    auto rest = queue.Drain(100);  // 上限大于剩余深度，应取空。
    CheckEq(rest.size(), 3, "drain returns all remaining up to max");  // 只返回实际剩余的 3 条。
    Check(queue.Drain(1).empty(), "empty drain returns empty vector");  // 空队列即使上限为 1 也返回空。
    CheckEq(queue.stats().depth, 0, "queue empty after full drain");  // 深度归零。
    CheckEq(queue.stats().peak, 5, "peak remains after queue empties");  // 清空后峰值仍是历史最大值。
}

// 多 topic、可靠屏障和部分批量消费交错后，所有 map/list 索引都必须指向有效节点。
void TestMixedOperationsLeaveNoStaleIndex() {
    constexpr int kTopicCount = 12;  // 每轮覆盖的 topic 数。
    constexpr int kRounds = 100;     // 重复轮数，放大迭代器失效问题。
    MqttMessageQueue queue(64);      // 容量大于单轮节点数，避免本用例意外阻塞。
    bool enqueues_ok = true;         // 汇总所有 Enqueue 结果，避免每轮打印大量断言。

    // 多轮混合操作，放大索引失效问题。
    for (int round = 0; round < kRounds; ++round) {
        // 每轮覆盖 12 个 topic。
        for (int i = 0; i < kTopicCount; ++i) {
            const std::string topic = "mixed/" + std::to_string(i);  // 每个 topic 独立。
            enqueues_ok = queue.Enqueue({topic, "old"}, true) && enqueues_ok;  // 建立可合并节点。
            enqueues_ok = queue.Enqueue({topic, "new"}, true) && enqueues_ok;  // 立即合并，验证索引命中。
            // 每 3 个 topic 插入一次可靠屏障并删除合并索引。
            if (i % 3 == 0) {
                enqueues_ok = queue.Enqueue({topic, "reliable"}, false) && enqueues_ok;  // 周期性插入同 topic 可靠屏障并删除合并索引。
            }
            // 每 4 个 topic 制造一次部分消费。
            if (i % 4 == 0) {
                // 故意只取一部分，让节点在不同深度和不同 map 代际中出队。
                (void)queue.Drain(2);  // 忽略返回消息，只制造部分消费和索引删除。
            }
        }
        (void)queue.Drain(1000);  // 每轮结束取空，进入下一轮全新索引代际。
    }
    Check(enqueues_ok, "mixed loops accept all messages within capacity");  // 所有入队都应成功，无停止或异常拒绝。
    CheckEq(queue.stats().depth, 0, "mixed loops drain to empty");  // 每轮清空后最终深度为 0。

    // 若旧迭代器残留，这一轮可能合并到已释放节点、深度不增长或触发内存错误。
    for (int i = 0; i < kTopicCount; ++i) {
        const std::string topic = "fresh/" + std::to_string(i);  // 使用全新 topic 前缀。
        Check(queue.Enqueue({topic, "fresh-old"}, true), "fresh generation first payload");  // 首次入队应创建节点。
        Check(queue.Enqueue({topic, "fresh-new"}, true), "fresh generation merge");  // 第二次应合并到本代节点。
    }
    const auto stats = queue.stats();  // 获取最终深度和累计合并次数。
    CheckEq(stats.depth, kTopicCount, "no stale index suppresses fresh appends");  // 12 个 topic 必须对应 12 个新节点。
    // 断言累计合并次数覆盖全部重复更新。
    CheckEq(stats.merged, kRounds * kTopicCount + kTopicCount,
            "merged count covers every repeated state update");  // 每轮每 topic 合并一次，全新代际再合并一次。

    const auto messages = queue.Drain(kTopicCount);  // 取出全部新节点。
    CheckEq(messages.size(), kTopicCount, "fresh generation drains all topics");  // 数量必须为 12。
    // 遍历最终消息，按追加顺序校验 topic 与 payload。
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const std::string expected_topic = "fresh/" + std::to_string(i);  // 按追加顺序构造期望 topic。
        // 断言每个 topic 映射到自己的最新 payload。
        Check(messages[i].first == expected_topic && messages[i].second == "fresh-new",
              "fresh topic maps to its own latest payload");  // 每个 topic 的索引必须指向自己的最新 payload。
    }
}

}  // namespace

// 依次执行全部用例；返回 0 表示无失败。
int main() {
    TestCoalescingOrderAndDepth();              // 合并、顺序与统计。
    TestReliableAndTopicIsolation();            // 可靠屏障与 topic 隔离。
    TestReliableBackpressure();                 // 满队列阻塞和消费唤醒。
    TestStopWakesProducerAndDrainsRemainder();  // Stop 唤醒、拒绝和停止后排空。
    TestDrainLimitAndPeak();                    // 批量上限、0 上限和峰值语义。
    TestMixedOperationsLeaveNoStaleIndex();     // 多轮混合操作压力。
    std::printf("mqtt_message_queue: %d checks, %d failed\n", checks, failures);  // 输出汇总。
    return failures == 0 ? 0 : 1;  // 任一失败返回非 0。
}
