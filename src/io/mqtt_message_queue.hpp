// mqtt_message_queue.hpp：有界、线程安全的 MQTT 下行消息队列。
//
// 只有调用方明确标记为 coalescible 的消息才能按 topic 合并，且合并目标也必须是
// coalescible。可靠消息以及排在可靠消息之后的同 topic 状态消息不会被覆盖。
// 队列满时新节点 Enqueue 阻塞等待空间，Stop 唤醒全部等待者并返回 false。
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RoboGo::io {

class MqttMessageQueue {
public:
    using Message = std::pair<std::string, std::string>;
    using Counter = std::uint64_t;

    struct Stats {
        std::size_t depth = 0;
        std::size_t peak = 0;
        // enqueued 统计成功返回 true 的 Enqueue 调用，包含合并替换。
        Counter enqueued = 0;
        // appended 只统计实际创建新队列节点的调用，满足 appended = enqueued - merged。
        Counter appended = 0;
        Counter merged = 0;
        // backpressure_waits 统计首次遇到满队列并进入等待的 Enqueue 调用次数。
        Counter backpressure_waits = 0;
        // stopped_enqueue 统计停止后被拒绝的调用，包括被 Stop 唤醒的等待者。
        Counter stopped_enqueue = 0;
        Counter dequeued = 0;
    };

    // capacity 必须大于 0；非法容量抛出 std::invalid_argument。
    explicit MqttMessageQueue(std::size_t capacity);

    // 析构等价于 Stop。调用方仍须先 join 可能正在使用本对象的生产者线程。
    ~MqttMessageQueue();

    MqttMessageQueue(const MqttMessageQueue &) = delete;
    MqttMessageQueue &operator=(const MqttMessageQueue &) = delete;
    MqttMessageQueue(MqttMessageQueue &&) = delete;
    MqttMessageQueue &operator=(MqttMessageQueue &&) = delete;

    // 入队一条消息；coalescible 由调用方依据显式 topic 白名单决定。
    // 若同 topic 的可合并节点仍在队列中，则只替换 payload 并保持原 FIFO 位置。
    // 队列满且不能合并时阻塞；停止后返回 false，不丢弃已在队列中的消息。
    bool Enqueue(Message message, bool coalescible);

    // 取出队首消息；队列为空时返回 false，不阻塞消费者。
    bool TryDequeue(Message &message);

    // 按 FIFO 最多取出 max_messages 条；max_messages 为 0 时立即返回空数组。
    // 批量结果在锁内生成，锁释放后才交给调用方处理。
    std::vector<Message> Drain(std::size_t max_messages);

    // 幂等停止：拒绝后续及等待中的 Enqueue，唤醒全部生产者。
    // 已入队消息不清空，Stop 后仍可通过 TryDequeue/Drain 排空。
    void Stop();

    [[nodiscard]] std::size_t capacity() const noexcept;
    [[nodiscard]] bool stopped() const;
    [[nodiscard]] Stats stats() const;

private:
    struct Entry {
        Message message;
        bool coalescible = false;
    };

    using EntryList = std::list<Entry>;
    using EntryIterator = EntryList::iterator;

    // 移除出队节点对应的 topic 索引；迭代器必须指向队首或即将删除的节点。
    void RemoveCoalescibleIndexLocked(EntryIterator iterator);

    mutable std::mutex mutex_;
    std::condition_variable producers_cv_;
    EntryList queue_;
    // list 迭代器在节点删除前保持有效；每个 topic 至多一个可合并节点。
    std::unordered_map<std::string, EntryIterator> coalescible_index_;
    const std::size_t capacity_;
    bool stopped_ = false;
    std::size_t peak_ = 0;
    Counter enqueued_ = 0;
    Counter appended_ = 0;
    Counter merged_ = 0;
    Counter backpressure_waits_ = 0;
    Counter stopped_enqueue_ = 0;
    Counter dequeued_ = 0;
};

}  // namespace RoboGo::io
