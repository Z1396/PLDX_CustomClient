// mqtt_message_queue.cpp：有界合并队列实现。
#include "io/mqtt_message_queue.hpp"

#include <algorithm>
#include <stdexcept>

namespace RoboGo::io {

MqttMessageQueue::MqttMessageQueue(const std::size_t capacity) : capacity_(capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("MqttMessageQueue capacity must be greater than zero");
    }
}

MqttMessageQueue::~MqttMessageQueue() {
    Stop();
}

bool MqttMessageQueue::Enqueue(Message message, const bool coalescible) {
    std::unique_lock lock(mutex_);
    bool counted_wait = false;

    while (true) {
        if (stopped_) {
            ++stopped_enqueue_;
            return false;
        }

        if (coalescible) {
            const auto found = coalescible_index_.find(message.first);
            if (found != coalescible_index_.end()) {
                // 只替换 payload，topic、FIFO 位置和队列深度均保持不变。
                found->second->message.second = std::move(message.second);
                ++enqueued_;
                ++merged_;
                return true;
            }
        }

        if (queue_.size() < capacity_) {
            break;
        }

        if (!counted_wait) {
            ++backpressure_waits_;
            counted_wait = true;
        }
        // 等待期间可能由消费者腾出空间，也可能由其他生产者完成同 topic 合并；
        // 唤醒后回到循环开头重新检查停止状态与合并索引。
        producers_cv_.wait(lock);
    }

    Entry entry{std::move(message), coalescible};
    const auto iterator = queue_.insert(queue_.end(), std::move(entry));

    if (coalescible) {
        try {
            coalescible_index_.emplace(iterator->message.first, iterator);
        } catch (...) {
            // 索引分配失败时回滚刚插入的节点，避免队列与索引状态不一致。
            queue_.erase(iterator);
            throw;
        }
    } else {
        // 普通消息是同 topic 的顺序屏障：此后的状态消息应排在它后面，
        // 不能再合并到屏障之前的旧状态节点。
        coalescible_index_.erase(iterator->message.first);
    }

    const std::size_t depth = queue_.size();
    peak_ = std::max(peak_, depth);
    ++enqueued_;
    ++appended_;
    return true;
}

bool MqttMessageQueue::TryDequeue(Message &message) {
    std::unique_lock lock(mutex_);
    if (queue_.empty()) {
        return false;
    }

    const auto iterator = queue_.begin();
    RemoveCoalescibleIndexLocked(iterator);
    message = std::move(iterator->message);
    queue_.erase(iterator);
    ++dequeued_;
    lock.unlock();

    // 一次出队只腾出一个位置；广播可避免多个等待者中无人继续交接空间。
    producers_cv_.notify_all();
    return true;
}

std::vector<MqttMessageQueue::Message> MqttMessageQueue::Drain(const std::size_t max_messages) {
    std::vector<Message> result;
    std::unique_lock lock(mutex_);
    if (max_messages == 0 || queue_.empty()) {
        return result;
    }

    const std::size_t count = std::min(max_messages, queue_.size());
    result.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto iterator = queue_.begin();
        RemoveCoalescibleIndexLocked(iterator);
        result.push_back(std::move(iterator->message));
        queue_.erase(iterator);
        ++dequeued_;
    }

    lock.unlock();
    // Drain 可能腾出多个空位，必须唤醒全部生产者，避免只补入一条后其余等待者沉睡。
    producers_cv_.notify_all();
    return result;
}

void MqttMessageQueue::Stop() {
    {
        std::lock_guard lock(mutex_);
        if (stopped_) {
            return;
        }
        stopped_ = true;
    }
    producers_cv_.notify_all();
}

std::size_t MqttMessageQueue::capacity() const noexcept {
    return capacity_;
}

bool MqttMessageQueue::stopped() const {
    std::lock_guard lock(mutex_);
    return stopped_;
}

MqttMessageQueue::Stats MqttMessageQueue::stats() const {
    std::lock_guard lock(mutex_);
    Stats snapshot;
    snapshot.depth = queue_.size();
    snapshot.peak = peak_;
    snapshot.enqueued = enqueued_;
    snapshot.appended = appended_;
    snapshot.merged = merged_;
    snapshot.backpressure_waits = backpressure_waits_;
    snapshot.stopped_enqueue = stopped_enqueue_;
    snapshot.dequeued = dequeued_;
    return snapshot;
}

void MqttMessageQueue::RemoveCoalescibleIndexLocked(const EntryIterator iterator) {
    if (!iterator->coalescible) {
        return;
    }
    const auto found = coalescible_index_.find(iterator->message.first);
    if (found != coalescible_index_.end() && found->second == iterator) {
        coalescible_index_.erase(found);
    }
}

}  // namespace RoboGo::io
