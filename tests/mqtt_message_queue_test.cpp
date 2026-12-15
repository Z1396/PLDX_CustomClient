// mqtt_message_queue_test.cpp：有界 MQTT 队列的合并、顺序、背压、停止与索引回归测试。
//
// 不依赖网络、protobuf 或测试框架；直接编译 src/io/mqtt_message_queue.cpp 即可运行。
#include <chrono>
#include <cstdio>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "io/mqtt_message_queue.hpp"

namespace {

using RoboGo::io::MqttMessageQueue;
using Message = MqttMessageQueue::Message;
using namespace std::chrono_literals;

int checks = 0;
int failures = 0;

// 布尔断言：失败只打印不中断，一次运行看全所有回归点。
void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

// 数值断言：测试计数均远小于 long long 范围，显式转换避免无符号计数的隐式符号转换。
template <typename Actual, typename Expected>
void CheckEq(Actual actual, Expected expected, const char *what) {
    const auto actual_value = static_cast<long long>(actual);
    const auto expected_value = static_cast<long long>(expected);
    ++checks;
    if (actual_value != expected_value) {
        ++failures;
        std::printf("FAIL %s expected=%lld actual=%lld\n", what, expected_value, actual_value);
    }
}

// 轮询带锁快照，只用于并发测试中确认生产者已经进入等待。
template <typename Predicate>
bool WaitUntil(Predicate predicate, const std::chrono::milliseconds timeout = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

// 同 topic 状态在出队前反复合并，必须保留首次入队的位置和最新 payload。
void TestCoalescingOrderAndDepth() {
    MqttMessageQueue queue(8);
    CheckEq(queue.capacity(), 8, "capacity accessor");

    Check(queue.Enqueue({"RobotStatus", "old-status"}, true), "enqueue first status");
    Check(queue.Enqueue({"RobotPosition", "old-position"}, true), "enqueue other topic");
    Check(queue.Enqueue({"RobotStatus", "new-status"}, true), "merge same topic");

    auto stats = queue.stats();
    CheckEq(stats.depth, 2, "merge keeps depth");
    CheckEq(stats.peak, 2, "merge does not raise peak");
    CheckEq(stats.merged, 1, "merge counter increments");
    CheckEq(stats.enqueued, 3, "accepted calls include merge");
    CheckEq(stats.appended, 2, "append count excludes merge");

    Message message;
    Check(queue.TryDequeue(message), "dequeue merged status");
    Check(message.first == "RobotStatus" && message.second == "new-status",
          "latest payload retains original topic position");
    Check(queue.TryDequeue(message), "dequeue following position");
    Check(message.first == "RobotPosition" && message.second == "old-position",
          "other topic is not overwritten");
    Check(!queue.TryDequeue(message), "queue empty after drain");

    // 出队后索引必须清除；重新入队应创建节点而不是合并到已销毁的迭代器。
    Check(queue.Enqueue({"RobotStatus", "after-drain"}, true), "enqueue after drain");
    stats = queue.stats();
    CheckEq(stats.depth, 1, "re-enqueue after drain grows depth");
    CheckEq(stats.merged, 1, "removed topic index does not merge new generation");
}

// 普通消息永远不能被覆盖；不同 topic 的可合并状态也不能互相替换。
void TestReliableAndTopicIsolation() {
    MqttMessageQueue queue(8);
    Check(queue.Enqueue({"Event", "event-0"}, false), "first reliable event");
    Check(queue.Enqueue({"Event", "event-1"}, false), "second reliable event");
    Check(queue.Enqueue({"RobotStatus", "status-0"}, true), "status topic a");
    Check(queue.Enqueue({"RobotPosition", "position-0"}, true), "status topic b");
    Check(queue.Enqueue({"RobotStatus", "status-1"}, true), "update status topic a");
    Check(queue.Enqueue({"RobotPosition", "position-1"}, true), "update status topic b");

    auto stats = queue.stats();
    CheckEq(stats.depth, 4, "reliable messages and distinct topics remain distinct");
    CheckEq(stats.merged, 2, "only matching coalescible topics merge");

    std::vector<Message> expected{
        {"Event", "event-0"},
        {"Event", "event-1"},
        {"RobotStatus", "status-1"},
        {"RobotPosition", "position-1"},
    };
    const auto actual = queue.Drain(10);
    Check(actual == expected, "FIFO order and payloads after isolated merges");

    // 普通消息是同 topic 的顺序屏障：后来的状态不能越过它合并到更早的状态节点。
    Check(queue.Enqueue({"RobotStatus", "state-before"}, true), "state before reliable barrier");
    Check(queue.Enqueue({"RobotStatus", "reliable-barrier"}, false), "reliable same-topic barrier");
    Check(queue.Enqueue({"RobotStatus", "state-after"}, true), "state after barrier");
    Check(queue.Enqueue({"RobotStatus", "state-after-2"}, true), "merge only state after barrier");
    const auto barrier_messages = queue.Drain(10);
    CheckEq(barrier_messages.size(), 3, "barrier prevents merge across reliable message");
    if (barrier_messages.size() == 3) {
        Check(barrier_messages[0].second == "state-before", "old state stays before barrier");
        Check(barrier_messages[1].second == "reliable-barrier", "reliable payload not overwritten");
        Check(barrier_messages[2].second == "state-after-2", "new state stays after barrier");
    }
}

// 容量为 1 时，第二条可靠消息必须阻塞；消费腾出空间后生产者继续且消息不丢。
void TestReliableBackpressure() {
    MqttMessageQueue queue(1);
    Check(queue.Enqueue({"Event", "first"}, false), "fill capacity one");

    std::promise<bool> enqueue_promise;
    auto enqueue_future = enqueue_promise.get_future();
    std::thread producer([&queue, &enqueue_promise] {
        enqueue_promise.set_value(queue.Enqueue({"Event", "second"}, false));
    });

    Check(WaitUntil([&queue] { return queue.stats().backpressure_waits == 1; }),
          "producer enters full-queue wait");
    Check(enqueue_future.wait_for(20ms) == std::future_status::timeout,
          "reliable producer blocks before space is released");
    CheckEq(queue.stats().depth, 1, "blocked producer does not exceed capacity");

    Message message;
    Check(queue.TryDequeue(message), "consumer frees one slot");
    Check(message.second == "first", "first reliable message delivered");
    Check(enqueue_future.wait_for(1s) == std::future_status::ready,
          "producer resumes after consumer dequeue");
    producer.join();
    Check(enqueue_future.get(), "blocked reliable enqueue succeeds after resume");

    Check(queue.TryDequeue(message), "second reliable message delivered");
    Check(message.second == "second", "blocked reliable payload is not lost");
    CheckEq(queue.stats().backpressure_waits, 1, "one blocked call counted once");
    CheckEq(queue.stats().peak, 1, "capacity bound reflected in peak");
}

// Stop 必须唤醒满队列上的生产者并返回 false；已入队消息仍允许消费者排空。
void TestStopWakesProducerAndDrainsRemainder() {
    MqttMessageQueue queue(1);
    Check(queue.Enqueue({"Event", "remaining"}, false), "fill queue before stop");

    std::promise<bool> enqueue_promise;
    auto enqueue_future = enqueue_promise.get_future();
    std::thread producer([&queue, &enqueue_promise] {
        enqueue_promise.set_value(queue.Enqueue({"Event", "blocked"}, false));
    });

    Check(WaitUntil([&queue] { return queue.stats().backpressure_waits == 1; }),
          "second producer is waiting before stop");
    queue.Stop();
    Check(enqueue_future.wait_for(1s) == std::future_status::ready,
          "stop wakes blocked producer");
    producer.join();
    Check(!enqueue_future.get(), "stopped blocked enqueue returns false");
    Check(queue.stopped(), "stopped accessor reflects stop");

    const auto stopped_before = queue.stats().stopped_enqueue;
    CheckEq(stopped_before, 1, "woken waiter counted as stopped rejection");
    Check(!queue.Enqueue({"Event", "later"}, false), "enqueue rejected after stop");
    CheckEq(queue.stats().stopped_enqueue, 2, "post-stop rejection counted");

    queue.Stop();
    queue.Stop();
    Check(queue.stopped(), "repeated stop is idempotent");
    CheckEq(queue.stats().stopped_enqueue, 2, "repeated stop alone adds no rejection");

    Message message;
    Check(queue.TryDequeue(message), "remaining message can be dequeued after stop");
    Check(message.second == "remaining", "stop preserves already queued payload");
    Check(!queue.TryDequeue(message), "stopped queue becomes empty after drain");
}

// Drain 必须遵守 max_messages，peak 记录历史最大深度，0 表示不取消息。
void TestDrainLimitAndPeak() {
    MqttMessageQueue queue(8);
    for (int i = 0; i < 5; ++i) {
        Check(queue.Enqueue({"topic/" + std::to_string(i), std::to_string(i)}, i % 2 == 0),
              "enqueue drain fixture");
    }
    Check(queue.Enqueue({"topic/0", "latest"}, true), "merge in drain fixture");

    auto stats = queue.stats();
    CheckEq(stats.depth, 5, "drain fixture depth");
    CheckEq(stats.peak, 5, "peak equals maximum pre-drain depth");
    Check(queue.Drain(0).empty(), "drain zero returns no messages");
    CheckEq(queue.stats().depth, 5, "drain zero preserves depth");

    auto first = queue.Drain(2);
    CheckEq(first.size(), 2, "drain respects max messages");
    if (first.size() == 2) {
        Check(first[0].second == "latest" && first[1].second == "1",
              "drain preserves FIFO and merged payload");
    }
    stats = queue.stats();
    CheckEq(stats.depth, 3, "depth decreases by drained count");
    CheckEq(stats.peak, 5, "drain does not lower historical peak");
    CheckEq(stats.dequeued, 2, "dequeued counter tracks drain");

    auto rest = queue.Drain(100);
    CheckEq(rest.size(), 3, "drain returns all remaining up to max");
    Check(queue.Drain(1).empty(), "empty drain returns empty vector");
    CheckEq(queue.stats().depth, 0, "queue empty after full drain");
    CheckEq(queue.stats().peak, 5, "peak remains after queue empties");
}

// 多 topic、可靠屏障和部分批量消费交错后，所有 map/list 索引都必须指向有效节点。
void TestMixedOperationsLeaveNoStaleIndex() {
    constexpr int kTopicCount = 12;
    constexpr int kRounds = 100;
    MqttMessageQueue queue(64);
    bool enqueues_ok = true;

    for (int round = 0; round < kRounds; ++round) {
        for (int i = 0; i < kTopicCount; ++i) {
            const std::string topic = "mixed/" + std::to_string(i);
            enqueues_ok = queue.Enqueue({topic, "old"}, true) && enqueues_ok;
            enqueues_ok = queue.Enqueue({topic, "new"}, true) && enqueues_ok;
            if (i % 3 == 0) {
                enqueues_ok = queue.Enqueue({topic, "reliable"}, false) && enqueues_ok;
            }
            if (i % 4 == 0) {
                // 故意只取一部分，让节点在不同深度和不同 map 代际中出队。
                (void)queue.Drain(2);
            }
        }
        (void)queue.Drain(1000);
    }
    Check(enqueues_ok, "mixed loops accept all messages within capacity");
    CheckEq(queue.stats().depth, 0, "mixed loops drain to empty");

    // 若旧迭代器残留，这一轮可能合并到已释放节点、深度不增长或触发内存错误。
    for (int i = 0; i < kTopicCount; ++i) {
        const std::string topic = "fresh/" + std::to_string(i);
        Check(queue.Enqueue({topic, "fresh-old"}, true), "fresh generation first payload");
        Check(queue.Enqueue({topic, "fresh-new"}, true), "fresh generation merge");
    }
    const auto stats = queue.stats();
    CheckEq(stats.depth, kTopicCount, "no stale index suppresses fresh appends");
    CheckEq(stats.merged, kRounds * kTopicCount + kTopicCount,
            "merged count covers every repeated state update");

    const auto messages = queue.Drain(kTopicCount);
    CheckEq(messages.size(), kTopicCount, "fresh generation drains all topics");
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const std::string expected_topic = "fresh/" + std::to_string(i);
        Check(messages[i].first == expected_topic && messages[i].second == "fresh-new",
              "fresh topic maps to its own latest payload");
    }
}

}  // namespace

// 依次执行全部用例；返回 0 表示无失败。
int main() {
    TestCoalescingOrderAndDepth();
    TestReliableAndTopicIsolation();
    TestReliableBackpressure();
    TestStopWakesProducerAndDrainsRemainder();
    TestDrainLimitAndPeak();
    TestMixedOperationsLeaveNoStaleIndex();
    std::printf("mqtt_message_queue: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
