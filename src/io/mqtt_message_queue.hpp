// mqtt_message_queue.hpp：有界、线程安全的 MQTT 下行消息队列。
//
// 只有调用方明确标记为 coalescible 的消息才能按 topic 合并，且合并目标也必须是
// coalescible。可靠消息以及排在可靠消息之后的同 topic 状态消息不会被覆盖。
// 队列满时新节点 Enqueue 阻塞等待空间，Stop 唤醒全部等待者并返回 false。
// 当前生产回调仅对 RobotPosition 传 coalescible=true；其余 topic（包括触发式、
// 路径和可靠事件）传 false。普通消息会清除同 topic 的旧合并索引，形成顺序屏障。
// Stop 不清空存量消息；析构等价于 Stop，但调用方仍须先退出可能使用队列的线程。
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

class MqttMessageQueue {  // 有界 FIFO 与按 topic 最新状态合并；不可拷贝/移动，锁和索引迭代器均绑定本对象。
public:  // 公共类型、构造、入队/出队与统计接口。
    using Message = std::pair<std::string, std::string>;  // topic 与 payload 的拥有型字符串对。
    using Counter = std::uint64_t;  // 累计统计字段使用的 64 位无符号计数器。

    struct Stats {  // 深度、峰值和累计计数的一致快照；由 stats() 在锁内填充。
        // depth 统计当前队列深度，包含合并替换。
        std::size_t depth = 0;
        // peak 统计队列最大深度，包含合并替换。
        std::size_t peak = 0;
        // enqueued 统计成功返回 true 的 Enqueue 调用，包含合并替换。
        Counter enqueued = 0;
        // appended 只统计实际创建新队列节点的调用，满足 appended = enqueued - merged。
        Counter appended = 0;
        // merged 统计合并替换的调用次数。
        Counter merged = 0;
        // backpressure_waits 统计首次遇到满队列并进入等待的 Enqueue 调用次数。
        Counter backpressure_waits = 0;
        // stopped_enqueue 统计停止后被拒绝的调用，包括被 Stop 唤醒的等待者。
        Counter stopped_enqueue = 0;
        // dequeued 统计成功取出消息的调用次数。
        Counter dequeued = 0;
    };

    // capacity 必须大于 0；非法容量抛出 std::invalid_argument。
    explicit MqttMessageQueue(std::size_t capacity);

    // 析构等价于 Stop。调用方仍须先 join 可能正在使用本对象的生产者线程。
    ~MqttMessageQueue();

    MqttMessageQueue(const MqttMessageQueue &) = delete;  // 删除拷贝构造，避免复制互斥锁和跨对象索引迭代器。
    MqttMessageQueue &operator=(const MqttMessageQueue &) = delete;  // 删除拷贝赋值，原因同拷贝构造。
    MqttMessageQueue(MqttMessageQueue &&) = delete;  // 删除移动构造，避免等待者、锁及节点所有权被默认转移。
    MqttMessageQueue &operator=(MqttMessageQueue &&) = delete;  // 删除移动赋值，保持队列对象地址和索引关系稳定。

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

    // 获取队列容量
    [[nodiscard]] std::size_t capacity() const noexcept;
    // 是否已停止
    [[nodiscard]] bool stopped() const;
    // 获取队列统计信息
    [[nodiscard]] Stats stats() const;

private:  // 内部节点、索引、锁和统计状态；外部只能通过公共接口访问。
    // 队列节点
    struct Entry {
        // 消息内容
        Message message;
        // 是否可合并
        bool coalescible = false;
    };

    using EntryList = std::list<Entry>;  // FIFO 链表类型，节点追加尾部并从头部删除。
    using EntryIterator = EntryList::iterator;  // 链表节点迭代器类型，用作 topic 索引的值。

    // 移除出队节点对应的 topic 索引；迭代器必须指向队首或即将删除的节点。
    void RemoveCoalescibleIndexLocked(EntryIterator iterator);
    // 互斥锁
    mutable std::mutex mutex_;
    // 生产者条件变量
    std::condition_variable producers_cv_;
    // 队列
    EntryList queue_;
    // list 迭代器在节点删除前保持有效；每个 topic 至多一个可合并节点。
    std::unordered_map<std::string, EntryIterator> coalescible_index_;
    const std::size_t capacity_;  // 固定容量；构造后只读，因此 capacity() 无需加锁。
    bool stopped_ = false;  // 停止标志，受 mutex_ 保护；置 true 后不会复位。
    std::size_t peak_ = 0;  // 历史峰值深度，受 mutex_ 保护。
    Counter enqueued_ = 0;  // 成功 Enqueue 总数（含合并），受 mutex_ 保护。
    Counter appended_ = 0;  // 实际新建节点总数，受 mutex_ 保护。
    Counter merged_ = 0;  // 合并替换总次数，受 mutex_ 保护。
    Counter backpressure_waits_ = 0;  // 首次因满队列进入等待的 Enqueue 数，受 mutex_ 保护。
    Counter stopped_enqueue_ = 0;  // 停止后被拒绝的 Enqueue 数，受 mutex_ 保护。
    Counter dequeued_ = 0;  // 成功出队节点总数，受 mutex_ 保护。
};

}  // namespace RoboGo::io
