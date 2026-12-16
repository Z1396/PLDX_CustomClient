// mqtt_message_queue.cpp：有界合并队列实现。
//
// 这个文件只做一件事：把 MQTT IO 线程收到的下行消息排队，交给主线程每帧批量消费。
// 三个关键语义：
//   1. 有界：队列满时，"不可合并"的可靠消息会阻塞生产者，直到主线程腾出位置；
//   2. 合并：同一 topic 的可合并状态消息（如机器人位置）只保留最新 payload，
//      但节点在链表中的位置不变，因此不会越过排在前面的可靠消息；
//   3. 停止：Stop() 唤醒所有阻塞中的生产者并让后续 Enqueue 失败，但已入队消息仍可排空。
//
// 所有共享状态（queue_、coalescible_index_、计数器、stopped_）都由 mutex_ 保护，
// 因此 Enqueue/TryDequeue/Drain/Stop/stats 可以从不同线程并发调用。

// 本文件对应的头文件：类声明、Entry 结构、Stats 字段与编译期接口都在这里。
#include "io/mqtt_message_queue.hpp"

// std::max / std::min：更新峰值深度、计算本次批量取出的条数。
#include <algorithm>
// std::invalid_argument：capacity 为 0 时构造函数抛出的异常类型。
#include <stdexcept>

// IO 层命名空间：MQTT 客户端与消息队列都属于这一层。
namespace RoboGo::io {

/**
 * @brief 构造一个容量固定的队列。
 * @param capacity 最多同时排队的节点数，必须大于 0。
 * @note capacity_ 是 const 成员，构造后不可改变；容量为 0 会让任何 Enqueue 都永久阻塞，
 *       因此这里直接抛异常，把配置错误暴露在启动阶段。
 */
MqttMessageQueue::MqttMessageQueue(const std::size_t capacity) : capacity_(capacity) {
    // 拒绝零容量：这是编程/配置错误，而不是运行期可恢复状态。
    if (capacity == 0) {
        // 异常文案使用英文，保持库级错误信息一致。
        throw std::invalid_argument("MqttMessageQueue capacity must be greater than zero");
    }
}

/**
 * @brief 析构时等价于调用 Stop()。
 * @note 只负责唤醒生产者，不清空队列；已入队消息随成员析构自然释放。
 *       调用方仍必须保证没有线程会在对象析构后继续使用它。
 */
MqttMessageQueue::~MqttMessageQueue() {
    // 幂等停止：若已经 Stop 过，这里会直接返回。
    Stop();
}

/**
 * @brief 入队一条消息；可合并消息可能只更新已有节点而不新增节点。
 * @param message topic + payload，按值传入，成功时移动进队列或已有节点。
 * @param coalescible 是否允许按 topic 合并；只有调用方依据白名单标记的状态消息才传 true。
 * @return true=已入队或已合并；false=队列已停止（包括被 Stop 唤醒的等待者）。
 * @note 队列满且无法合并时阻塞，直到消费者腾出空间或 Stop 被调用。
 */
bool MqttMessageQueue::Enqueue(Message message, const bool coalescible) {
    // 独占锁：覆盖整个"检查-合并-等待-插入"过程；wait 时会自动释放，唤醒后重新持有。
    std::unique_lock lock(mutex_);
    // 本次调用是否已经计入过 backpressure_waits_。
    // 放在 while 外：同一个生产者可能被唤醒多次（虚假唤醒/被其他生产者抢走空位），
    // 但一次 Enqueue 只应计为"发生过一次背压等待"。
    bool counted_wait = false;

    // 循环而不是单次判断：条件变量可能虚假唤醒，也可能醒来后发现空位被别人抢走，
    // 还可能在等待期间同 topic 节点已被其他生产者创建，需要重新尝试合并。
    while (true) {
        // 每轮先检查停止标志：Stop 后不再接收新消息，等待者也从这里退出。
        if (stopped_) {
            // 累计"因停止而被拒绝"的次数（含被 Stop 唤醒的阻塞者）。
            ++stopped_enqueue_;
            // 返回 false，调用方据此停止投递。
            return false;
        }

        // 只有声明为可合并的消息才尝试覆盖同 topic 的已有节点。
        if (coalescible) {
            // 在 topic -> 链表迭代器 的索引里查找该 topic。
            const auto found = coalescible_index_.find(message.first);
            // 找到说明队列里已有一个可合并的同 topic 节点。
            if (found != coalescible_index_.end()) {
                // 只替换 payload，topic、FIFO 位置和队列深度均保持不变。
                // found->second 是 list 迭代器，->message 指向节点内的 Entry。
                found->second->message.second = std::move(message.second);
                // enqueued_ 统计成功返回的 Enqueue 调用，包含合并替换。
                ++enqueued_;
                // merged_ 只统计真正发生覆盖的次数。
                ++merged_;
                // 合并立即完成，不需要检查容量，也不会阻塞。
                return true;
            }
        }

        // 不能合并（或没有可合并节点）：队列没满就跳出等待循环，准备插入新节点。
        if (queue_.size() < capacity_) {
            // 注意：此时仍持有锁，跳出循环后直接插入，空位不会被其他线程抢走。
            break;
        }

        // 队列已满：仅在本次调用第一次进入等待时计数。
        if (!counted_wait) {
            // 累计背压等待次数，供 F12/日志判断消费者是否跟不上生产者。
            ++backpressure_waits_;
            // 标记已计数，后续再次唤醒并等待时不再重复累加。
            counted_wait = true;
        }
        // 等待期间可能由消费者腾出空间，也可能由其他生产者完成同 topic 合并；
        // 唤醒后回到循环开头重新检查停止状态与合并索引。
        // wait(lock) 会原子地释放 mutex_ 并休眠，被 notify 后重新加锁再返回。
        producers_cv_.wait(lock);
    }

    // 构造待插入节点：message 整体移动进去，并记录它是否可合并。
    Entry entry{std::move(message), coalescible};
    // 追加到链表尾部，保持严格 FIFO；insert 返回新节点迭代器。
    const auto iterator = queue_.insert(queue_.end(), std::move(entry));

    // 可合并节点需要建立 topic -> 迭代器索引，供后续同 topic 消息覆盖。
    if (coalescible) {
        // 为可合并节点建立 topic 到链表迭代器的索引；该分配可能抛出异常。
        try {
            // emplace 可能因内存分配抛异常；此时节点已经插入链表。
            coalescible_index_.emplace(iterator->message.first, iterator);
        // 捕获索引建立期间的所有异常，执行链表回滚后继续抛出。
        } catch (...) {
            // 索引分配失败时回滚刚插入的节点，避免队列与索引状态不一致。
            // 此时 map 中没有该 topic 的新条目，无需 erase 索引。
            queue_.erase(iterator);
            // 继续向上抛出 bad_alloc 等异常；计数器与峰值尚未更新，状态保持自洽。
            throw;
        // 索引建立成功，结束可合并节点的插入后处理。
        }
    // 不可合并的可靠消息走顺序屏障分支。
    } else {
        // 非合并消息也要使该 topic 的旧合并索引失效，避免后续状态覆盖到屏障之前。
        // 普通消息是同 topic 的顺序屏障：此后的状态消息应排在它后面，
        // 不能再合并到屏障之前的旧状态节点。
        // 因此删除该 topic 的索引（若存在）；旧节点仍在链表里，只是不再作为合并目标。
        coalescible_index_.erase(iterator->message.first);
    }

    // 取插入后的当前深度，用于更新历史峰值。
    const std::size_t depth = queue_.size();
    // 峰值只增不减，记录队列曾经达到的最大深度（不超过 capacity_）。
    peak_ = std::max(peak_, depth);
    // 成功入队调用数 +1（与合并分支的计数口径一致）。
    ++enqueued_;
    // 实际新建节点数 +1；恒有 appended_ = enqueued_ - merged_。
    ++appended_;
    // 新节点已入队，返回成功。
    return true;
}

/**
 * @brief 取出队首一条消息，不阻塞。
 * @param message 出参，接收被移动出来的 topic/payload。
 * @return true=取到消息；false=队列为空。
 * @note 出队后会唤醒全部生产者：一次只腾出一个位置，广播可避免多个等待者中无人继续交接空间。
 */
bool MqttMessageQueue::TryDequeue(Message &message) {
    // 独占锁保护链表、索引与计数器。
    std::unique_lock lock(mutex_);
    // 空队列直接失败，不等待。
    if (queue_.empty()) {
        // 此时 lock 随函数返回自动释放。
        return false;
    }

    // 队首迭代器：所有出队都严格从头部取，保证 FIFO。
    const auto iterator = queue_.begin();
    // 如果队首是可合并节点，同步删除它在 coalescible_index_ 中的条目；
    // 否则什么也不做。必须在 erase 节点之前做，因为还要读它的 topic。
    RemoveCoalescibleIndexLocked(iterator);
    // 把节点内的消息移动到调用方参数，避免字符串拷贝。
    message = std::move(iterator->message);
    // 从链表删除节点；list 删除迭代器不会使其他节点的迭代器失效。
    queue_.erase(iterator);
    // 累计出队次数。
    ++dequeued_;
    // 显式提前解锁：notify 前释放锁，被唤醒的生产者可以立即拿到锁，
    // 不必等函数返回时的析构解锁。
    lock.unlock();

    // 一次出队只腾出一个位置；广播可避免多个等待者中无人继续交接空间。
    // （notify_all 会唤醒全部生产者，它们重新竞争锁，未满者插入，其余继续等待。）
    producers_cv_.notify_all();
    // 成功取到一条。
    return true;
}

/**
 * @brief 按 FIFO 批量取出最多 max_messages 条消息。
 * @param max_messages 本次最多取多少条；0 表示不取。
 * @return 实际取出的消息数组，顺序与入队顺序一致；队列为空时返回空数组。
 * @note 批量结果在锁内移动构造，锁释放后才交给调用方处理（解析 protobuf 等耗时工作不占锁）。
 */
std::vector<MqttMessageQueue::Message> MqttMessageQueue::Drain(const std::size_t max_messages) {
    // 返回值：收集本次取出的消息。
    std::vector<Message> result;
    // 整个批量删除过程持有同一把锁，保证与 Enqueue/TryDequeue 串行。
    std::unique_lock lock(mutex_);
    // max_messages=0 或队列为空：直接返回空数组。
    if (max_messages == 0 || queue_.empty()) {
        // 锁随返回自动释放。
        return result;
    }

    // 实际条数取"上限"和"当前深度"的较小值，避免越过 end()。
    const std::size_t count = std::min(max_messages, queue_.size());
    // 预分配容量，避免循环中多次扩容和移动字符串。
    result.reserve(count);
    // 逐条从队首取出，共 count 条。
    for (std::size_t i = 0; i < count; ++i) {
        // 每次重新取 begin()：上一条已经被 erase，不能继续使用旧迭代器。
        const auto iterator = queue_.begin();
        // 先清理该节点可能拥有的 topic 合并索引（必须在 erase 前）。
        RemoveCoalescibleIndexLocked(iterator);
        // 把消息移动到结果数组尾部。
        result.push_back(std::move(iterator->message));
        // 删除已搬空的节点。
        queue_.erase(iterator);
        // 每删一条，出队计数 +1。
        ++dequeued_;
    }

    // 同 TryDequeue：先解锁再通知，减少被唤醒线程的锁竞争。
    lock.unlock();
    // Drain 可能腾出多个空位，必须唤醒全部生产者，避免只补入一条后其余等待者沉睡。
    producers_cv_.notify_all();
    // 返回批量消息（NRVO 或移动，不会深拷贝整个 vector）。
    return result;
}

/**
 * @brief 幂等停止：拒绝后续及等待中的 Enqueue，并唤醒全部生产者。
 * @note 已入队消息不清空，Stop 后仍可通过 TryDequeue/Drain 排空。
 *       重复调用 Stop 不会重复广播，也不会增加 stopped_enqueue_。
 */
void MqttMessageQueue::Stop() {
    // 单独作用域限定 lock_guard 的生命周期，出作用域即解锁。
    {
        // 保护 stopped_ 的读写。
        std::lock_guard lock(mutex_);
        // 已经停止过：直接返回，保证幂等。
        if (stopped_) {
            // 返回时 lock 自动释放。
            return;
        }
        // 置停止标志；等待中的生产者醒来后会在循环开头看到它。
        stopped_ = true;
    }
    // 锁已释放，广播唤醒所有阻塞在 producers_cv_ 上的 Enqueue。
    // 它们会重新加锁、看到 stopped_=true、累加 stopped_enqueue_ 后返回 false。
    producers_cv_.notify_all();
}

/**
 * @brief 返回队列容量（构造时固定，不再改变）。
 * @note capacity_ 是 const，读取无需加锁。
 */
std::size_t MqttMessageQueue::capacity() const noexcept {
    // 直接返回 const 成员。
    return capacity_;
}

/**
 * @brief 查询是否已停止。
 * @return true=Stop 已调用；此后 Enqueue 都会失败。
 */
bool MqttMessageQueue::stopped() const {
    // stopped_ 受 mutex_ 保护，读取也要加锁，避免数据竞争。
    std::lock_guard lock(mutex_);
    // 返回当前停止标志。
    return stopped_;
}

/**
 * @brief 获取某一时刻的统计快照。
 * @return 包含当前深度、历史峰值与各累计计数器的 Stats 副本。
 * @note 快照在锁内一次性复制，字段之间保持一致；调用方可以在锁外安全使用。
 */
MqttMessageQueue::Stats MqttMessageQueue::stats() const {
    // 与入队/出队互斥，保证读到的 depth 和计数器不会处于某次修改的中间状态。
    std::lock_guard lock(mutex_);
    // 先得到全零/默认值的 Stats，再逐字段填充。
    Stats snapshot;
    // 当前排队节点数。
    snapshot.depth = queue_.size();
    // 历史最大深度（不清零）。
    snapshot.peak = peak_;
    // 成功 Enqueue 调用数（含合并）。
    snapshot.enqueued = enqueued_;
    // 实际新建节点数。
    snapshot.appended = appended_;
    // 合并覆盖次数。
    snapshot.merged = merged_;
    // 发生过满队列等待的 Enqueue 调用数。
    snapshot.backpressure_waits = backpressure_waits_;
    // 因停止被拒绝的 Enqueue 数（含被唤醒的等待者）。
    snapshot.stopped_enqueue = stopped_enqueue_;
    // 已出队节点数（TryDequeue 与 Drain 都计入）。
    snapshot.dequeued = dequeued_;
    // 返回副本；锁在函数返回时释放。
    return snapshot;
}

/**
 * @brief 删除指定节点对应的合并索引（如果它是该 topic 当前的合并目标）。
 * @param iterator 即将被删除的队列节点，调用方必须持有 mutex_。
 * @note 名字带 Locked 表示"调用时已持锁"，函数内部不再加锁。
 *       只在迭代器与索引中保存的完全一致时才 erase，避免误删属于更新节点的索引。
 */
void MqttMessageQueue::RemoveCoalescibleIndexLocked(const EntryIterator iterator) {
    // 普通消息根本没有建立过索引，直接返回。
    if (!iterator->coalescible) {
        // 普通消息没有索引项，无需查找或删除。
        return;
    }
    // 按 topic 查找索引项。
    const auto found = coalescible_index_.find(iterator->message.first);
    // 同时满足"索引里存在该 topic"和"指向的正是即将删除的节点"才删除。
    // 第二个条件是防御性检查：正常情况下每个 topic 至多一个可合并节点，
    // 但可靠消息屏障或历史状态可能让索引已指向别处，此时绝不能误删新索引。
    if (found != coalescible_index_.end() && found->second == iterator) {
        // 只删 map 条目，不删链表节点；链表由调用方随后 erase。
        coalescible_index_.erase(found);
    }
}

}  // namespace RoboGo::io
