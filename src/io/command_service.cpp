// command_service.cpp：指令预检、限频、幂等、审计与回执状态机实现。
//
// 上游：UI/面板（经 CommandActions）与 command_sender 提交离散赛事指令；
// 下游：通过 Bind 注入的 publish 回调交给 MQTT，不直接依赖 MqttClient，便于单测。
// 关键约束：所有状态（records_ / last_sent_ / idempotency_）只在持 mutex_ 时读写；
// 注意：publish_ 在持锁状态下调用，回调实现里不可再次进入 CommandService，否则自死锁。
// 时间语义：限频与幂等只在发布成功后更新；回执超时按记录 updated_at 计算；
//           Tick 发现断链时会把未确认指令立即置为 Failed，而不是等待回执超时。

// 本文件实现的服务接口、选项、记录与策略声明。
#include "io/command_service.hpp"
// 统一协议校验与序列化门禁。
#include "protocol/outgoing_validator.hpp"
// SPDLOG_DEBUG/WARN/INFO：记录拒绝、校验失败和成功提交。
#include <spdlog/spdlog.h>

// std::move：转移回调、详情字符串等资源。
#include <algorithm>
// std::functional：std::hash<std::string>，用于内容幂等键。
#include <functional>
// std::utility：std::move 与完整的工具声明。
#include <utility>

// IO 层命名空间。
namespace RoboGo::io {

// 匿名命名空间：仅本翻译单元使用的审计容量常量。
namespace {
// 审计环形上限：面板只展示最近指令，超出后丢最旧，保证长时间运行内存有界。
constexpr std::size_t kMaxRecords = 256;
}  // namespace

/**
 * @brief 构造服务。
 * @param clock 时间源；默认取 steady_clock，测试可注入手动推进的时钟。
 * @note 构造后处于未绑定状态，Submit 会直接拒绝，直到 Bind 成功。
 */
CommandService::CommandService(ClockFn clock) : clock_(std::move(clock)) {}

/**
 * @brief 进程默认实例。
 * @return 首次调用时构造的单例；Application 启动时 Bind、退出时 Unbind。
 * @note 函数内静态变量保证初始化线程安全（C++11 起），但 Bind/Unbind 的顺序仍由主线程负责。
 */
CommandService &CommandService::Default() {
    // 静态局部实例在首次调用时初始化，后续所有调用共享同一服务。
    static CommandService service;
    // 返回引用，避免拷贝含 mutex 的不可复制对象。
    return service;
}

/**
 * @brief 绑定连接状态查询与发布出口。
 * @param connected 返回当前 MQTT 是否可用；Submit/Tick 每次都会重新询问，缓存状态会误判。
 * @param publish 实际发布函数，须同步返回；异常由 Submit 捕获并转为拒绝。
 * @note 与 Unbind 一样持有 mutex_，需在主线程调用，且不要与 Submit 相互递归。
 */
void CommandService::Bind(ConnectedFn connected, PublishFn publish) {
    // 独占锁保护两个 std::function 的赋值，避免与并发 Submit/Tick 竞争。
    std::lock_guard<std::mutex> lock(mutex_);
    // 保存实时连接查询回调。
    connected_ = std::move(connected);
    // 保存序列化消息发布回调。
    publish_ = std::move(publish);
}

/**
 * @brief 解绑连接查询与发布回调。
 * @note 解绑后 Submit 走“未绑定”拒绝分支；历史审计记录保留，便于排障。
 */
void CommandService::Unbind() {
    // 与提交、回执和 Tick 串行化。
    std::lock_guard<std::mutex> lock(mutex_);
    // 清空连接查询，释放其可能捕获的外部资源。
    connected_ = {};
    // 清空发布回调，确保退出后不再向 MQTT 提交。
    publish_ = {};
}

/**
 * @brief 查询服务是否具备完整发布能力。
 * @return connected_ 与 publish_ 均非空时返回 true。
 */
bool CommandService::IsBound() const {
    // mutable mutex 允许 const 查询加锁。
    std::lock_guard<std::mutex> lock(mutex_);
    // 两个回调缺一不可；这里不调用 connected_，因此不代表网络此刻已连接。
    return static_cast<bool>(connected_) && static_cast<bool>(publish_);
}

/**
 * @brief 取某条 topic 的限频/幂等/回执超时策略。
 * @param topic 线上协议名，部分 topic 有专属规则。
 * @param command_class 指令类别，未命中专属 topic 时按类别取默认值。
 * @return Policy 值对象（间隔/幂等窗口/回执超时/是否启用幂等）。
 * @note 纯函数、不读状态，Submit 与 Tick 都调用它，保证“发送时的策略”与“超时判定”一致。
 */
CommandService::Policy CommandService::PolicyFor(const std::string_view topic,
                                                 // 参数续行：指令类别。
                                                 const CommandClass command_class) {
    // 地图点击协议限制 3s 一次；重复窗口交给 min_interval，不再额外做 payload 去重。
    if (topic == "MapClickCmd") {
        // 构造地图点击专属策略：3s 限频、不做内容去重、1.5s 回执超时。
        // 返回 3s 限频、0 幂等窗口、1.5s 回执策略，并禁用内容幂等。
        return Policy{std::chrono::milliseconds(3000), std::chrono::milliseconds(0),
                      // 策略项续行：超时时间与重试开关。
                      std::chrono::milliseconds(1500), false};
    }
    // 能量机关保留原有 100ms 限频器，这里只做审计与校验，避免双重限频误拒。
    if (topic == "RuneActivateCommand") {
        // 返回零限频、零幂等窗口和 1.5s 回执策略，避免与能量机关独立限频叠加。
        // 服务层不限频、不幂等；SendRuneActivateCommand 持有独立限频器。
        return Policy{std::chrono::milliseconds(0), std::chrono::milliseconds(0),
                      // 策略项续行：超时时间与重试开关。
                      std::chrono::milliseconds(1500), false};
    }
    // 关键动作使用更长的限频与回执等待，并启用短窗口内容去重。
    if (command_class == CommandClass::Critical) {
        // 关键动作返回更保守的策略：300ms 限频、500ms 内容去重、3s 等待回执。
        // 300ms topic 间隔、500ms 幂等窗口、3s 回执超时。
        return Policy{std::chrono::milliseconds(300), std::chrono::milliseconds(500),
                      // 策略项续行：超时时间与重试开关。
                      std::chrono::milliseconds(3000), true};
    }
    // 连续控制类别预留：不做限频和幂等，避免服务层丢弃高频控制量。
    if (command_class == CommandClass::Control) {
        // 连续控制不做丢弃式限频或幂等，仅保留回执超时配置。
        // 0ms 间隔、0ms 幂等窗口、1.5s 回执超时，禁用内容幂等。
        return Policy{std::chrono::milliseconds(0), std::chrono::milliseconds(0),
                      // 策略项续行：超时时间与重试开关。
                      std::chrono::milliseconds(1500), false};
    }
    // 普通赛事指令：100ms 间隔 + 150ms 幂等窗口，覆盖 UI 误双击而不误伤正常操作。
    // 返回普通动作默认策略，并启用相同 topic+payload 的短窗口去重。
    return Policy{std::chrono::milliseconds(100), std::chrono::milliseconds(150),
                  // 策略项续行：超时时间与重试开关。
                  std::chrono::milliseconds(1500), true};
}

/**
 * @brief 追加一条审计记录并返回其 id。
 * @param topic 线上协议名。
 * @param options 提交选项；label 为空时回落到 topic。
 * @param status 初始状态。
 * @param detail 可读原因/说明。
 * @param bytes 序列化后字节数，未序列化时为 0。
 * @param now 记录时间，created_at 与 updated_at 都取它。
 * @return 新记录的 id（单调递增，从 1 开始）。
 * @note 必须在持 mutex_ 时调用；超过 kMaxRecords 丢最旧，因此返回的 id 仍对应当前尾部记录。
 */
std::uint64_t CommandService::PushRecordLocked(const std::string_view topic,
                                               // 函数参数续行：指令选项。
                                               CommandOptions &options, const CommandStatus status,
                                               // 函数参数续行：状态与详情文本。
                                               std::string detail, const std::size_t bytes,
                                               // 函数参数续行：字节数与当前时间。
                                               const TimePoint now) {
    // 默认构造记录，随后逐字段填充。
    CommandRecord record;
    // 分配当前 id，并把下一次使用的 id 加一。
    record.id = next_record_id_++;
    // string_view 转成拥有所有权的 topic 字符串，记录可在调用返回后长期保存。
    record.topic = std::string(topic);
    // 未提供可读标签时使用 topic，避免审计面板出现空名称。
    record.label = options.label.empty() ? record.topic : options.label;
    // 保存指令类别。
    record.command_class = options.command_class;
    // 保存初始状态（通常为 Rejected 或 Submitted）。
    record.status = status;
    // 移动详情，避免复制可能较长的错误文本。
    record.detail = std::move(detail);
    // 保存序列化负载大小。
    record.bytes = bytes;
    // 保存可选协议命令编号，供后续回执匹配。
    record.protocol_command_id = options.protocol_command_id;
    // 保存是否等待回执，Tick 据此跳过无需回执的记录。
    record.expects_ack = options.expects_ack;
    // 创建时间取本次提交的 now。
    record.created_at = now;
    // 初始更新时间与创建时间相同，也是回执超时起点。
    record.updated_at = now;
    // 追加到队尾，保持旧记录在前、新记录在后。
    records_.push_back(std::move(record));
    // 超过审计容量时持续从队首淘汰最旧记录，直到大小恢复到上限。
    while (records_.size() > kMaxRecords) records_.pop_front();
    // 新记录必在队尾；返回其 id 给 CommandResult。
    return records_.back().id;
}

/**
 * @brief 统一的拒绝出口：打印 DEBUG 日志，按 track 决定是否落审计。
 * @param options 提交选项；track=false 时不写记录（如未绑定/断链这类预期状态）。
 * @param topic 线上协议名。
 * @param detail 中文拒绝原因，同时写入 result.detail 与审计记录。
 * @param bytes 已序列化时的字节数，供审计展示。
 * @return accepted=false、status=Rejected 的结果；未写记录时 record_id 保持 0。
 * @note 必须在持 mutex_ 时调用（PushRecordLocked 的前提）。
 */
CommandResult CommandService::RejectLocked(CommandOptions &options, const std::string_view topic,
                                           // 函数参数续行：详情文本与字节数。
                                           std::string detail, const std::size_t bytes) {
    // 默认 result.accepted=false，因此无需重复赋值。
    CommandResult result;
    // 明确标记为拒绝状态。
    result.status = CommandStatus::Rejected;
    // 保存拒绝原因，供调用方或 UI 展示。
    result.detail = detail;
    // DEBUG 级记录所有拒绝，避免正常限频/断链在高频操作下刷屏。
    // topic 是 string_view，日志在本次同步调用内完成格式化，不保存其指针。
    SPDLOG_DEBUG("指令被拒绝 topic={} reason={}", topic, detail);
    // track=false 表示这类拒绝不进入审计队列。
    if (options.track) {
        // 追加 Rejected 记录并把 id 写回结果；详情移动进记录，因此先给 result 复制了一份。
        result.record_id = PushRecordLocked(topic, options, CommandStatus::Rejected,
                                            // 参数续行：详情、字节数与时钟时间。
                                            std::move(detail), bytes, clock_());
    }
    // 返回拒绝结果，record_id 在未审计时保持 0。
    return result;
}

/**
 * @brief 提交一条上行指令：预检 -> 校验/序列化 -> 确认 -> 限频 -> 幂等 -> 发布 -> 记账。
 * @param topic 线上协议名，必须与消息短类型名一致。
 * @param message 待发送消息。
 * @param options 提交选项；按值接收，函数内部会就地修改 track。
 * @return accepted=true 表示已交给 publish_（不代表对端收到）；否则 status=Rejected。
 * @note 整段持 mutex_；publish_ 抛出的异常会被转成拒绝结果，不会向上传播。
 */
CommandResult CommandService::Submit(const std::string_view topic,
                                     // 函数参数续行：protobuf 消息与指令选项。
                                     const google::protobuf::MessageLite &message,
                                     // 参数续行：指令选项拷贝。
                                     CommandOptions options) {
    // 整个检查-发布-记账序列持锁，保证同进程提交的限频与幂等判断原子化。
    std::lock_guard<std::mutex> lock(mutex_);
    // 只读取一次当前时间，保证本次提交各时间窗口使用同一基准。
    const TimePoint now = clock_();

    // 未绑定完整发布能力时，不能调用空回调。
    if (!connected_ || !publish_) {
        // 固定拒绝原因，区分“未绑定”和“已绑定但网络断开”。
        const std::string detail = "CommandService 未绑定或 MQTT 未连接";
        // 记录 DEBUG 日志，说明本次未发送。
        SPDLOG_DEBUG("指令未发送 topic={} reason={}", topic, detail);
        // 未绑定/断链属于预期状态，不写审计刷屏。
        options.track = false;
        // 走统一拒绝出口并返回。
        return RejectLocked(options, topic, detail);
    }
    // 这里再问一次连接状态：Bind 阶段缓存的结果可能已经过期（例如刚断线）。
    if (!connected_()) {
        // 断链时用 WARN，便于发现操作无响应的直接原因。
        SPDLOG_WARN("指令未发送 topic={}：MQTT 未连接", topic);
        // 返回带原因的拒绝；track 保持调用方原值，可记录断链拒绝。
        return RejectLocked(options, topic, "MQTT 未连接");
    }

    // 校验与序列化一次完成：失败时不会走到 publish_，这是“门禁”语义的全部保证。
    const auto serialized = protocol::ValidateAndSerialize(topic, message);
    // expected 无值表示 topic/消息类型或字段约束失败。
    if (!serialized.has_value()) {
        // 将结构化校验错误格式化为包含字段、实际值和限制的单行文本。
        const std::string detail = protocol::FormatValidationError(serialized.error());
        // 协议拒绝使用 WARN，便于现场定位非法指令。
        SPDLOG_WARN("指令被协议校验拒绝 topic={} reason={}", topic, detail);
        // 尚未得到合法 payload，因此 bytes 使用默认值 0。
        return RejectLocked(options, topic, detail);
    }
    // 危险动作（发射/确认装配）必须由 UI 显式二次确认，否则一律拒绝。
    if (options.command_class == CommandClass::Critical && !options.confirmed) {
        // 记录未确认的关键动作；标签为空时回落到 topic。
        // 警告同时给出 topic 与最终标签，便于定位是哪个危险操作缺少确认。
        SPDLOG_WARN("关键指令未确认 topic={} label={}", topic,
                    // 日志参数：指令标签或 topic 兜底。
                    options.label.empty() ? topic : options.label);
        // 序列化已完成，因此审计中保留 payload 字节数。
        return RejectLocked(options, topic, "关键指令需要二次确认", serialized->size());
    }

    // 取该 topic/类别的限频、幂等和超时策略。
    const Policy policy = PolicyFor(topic, options.command_class);
    // 限频按 topic 维度计，与 payload 无关：同 topic 的任意指令都受同一节流。
    if (policy.min_interval.count() > 0) {
        // 查找该 topic 最近一次成功提交时间。
        const auto last = last_sent_.find(std::string(topic));
        // 有历史记录且当前时间尚未越过“上次时间+最小间隔”，则拒绝。
        if (last != last_sent_.end() && now < last->second + policy.min_interval) {
            // 返回频率超限拒绝，并记录已序列化字节数。
            return RejectLocked(options, topic, "超过该指令的频率上限", serialized->size());
        }
    }
    // 幂等键 = hash(topic + 换行 + 序列化负载)：内容完全相同的重复提交视为误触。
    // 换行分隔防止 "AB"+"C" 与 "A"+"BC" 这类拼接碰撞。
    // 计算 topic 与序列化 payload 组合后的哈希键；临时字符串只用于本次哈希。
    const std::size_t key = std::hash<std::string>{}(
            // 日志参数：topic 与序列化后的消息正文。
            std::string(topic) + '\n' + *serialized);
    // 只有策略启用幂等且窗口大于 0 时才查重。
    if (policy.idempotent && policy.idempotency_window.count() > 0) {
        // 查找相同 topic+payload 的历史成功提交。
        const auto duplicate = idempotency_.find(key);
        // 若存在且仍在幂等窗口内，则当作重复误触拒绝。
        if (duplicate != idempotency_.end() &&
            // 条件续行：仍在幂等窗口内判定为重复。
            now < duplicate->second + policy.idempotency_window) {
            // 返回重复指令拒绝，不调用发布回调。
            return RejectLocked(options, topic, "重复指令（幂等窗口内）", serialized->size());
        }
    }

    // 发布失败可能是异常（队列满、底层错误），统一转成拒绝：UI 只需处理返回值，不必 try/catch。
    try {
        // 调用注入的同步发布出口；topic 与 payload 都复制进回调，避免 string_view 悬垂。
        publish_(std::string(topic), *serialized);
    // 捕获 std::exception，将发布失败转换为普通拒绝结果。
    } catch (const std::exception &error) {
        // 捕获标准异常并附带 what()，保留具体失败原因。
        // 拒绝结果保留已序列化字节数，但不更新限频和幂等时间。
        return RejectLocked(options, topic, std::string("发布异常: ") + error.what(),
                            // 参数续行：序列化消息字节数。
                            serialized->size());
    // 捕获非 std::exception 的未知异常，保证 UI 边界不被穿透。
    } catch (...) {
        // 捕获非标准异常，防止异常穿过 UI 调用边界。
        // 未知异常同样转换为带字节数的拒绝结果。
        return RejectLocked(options, topic, "发布异常", serialized->size());
    }

    // 只有确实发布成功才更新时间戳：被拒绝的尝试不应占用下一次的限频/幂等配额。
    last_sent_[std::string(topic)] = now;
    // 仅在策略启用幂等时记录内容键；禁用时不增加无用表项。
    if (policy.idempotent) idempotency_[key] = now;
    // 不写审计的快路径：仍返回成功状态，只是没有 record_id。
    if (!options.track) {
        // 构造成功结果。
        CommandResult result;
        // accepted=true 表示已交给发布回调。
        result.accepted = true;
        // 状态为已提交，而非已回执。
        result.status = CommandStatus::Submitted;
        // 填写统一成功说明。
        result.detail = "已提交";
        // record_id 保持 0 并直接返回。
        return result;
    }

    // 需要审计：构造另一份成功结果并关联新记录。
    CommandResult result;
    // 已成功通过全部门禁并调用发布回调。
    result.accepted = true;
    // 尚未收到回执，因此只能标记 Submitted。
    result.status = CommandStatus::Submitted;
    // 填写统一成功说明。
    result.detail = "已提交";
    // 追加 Submitted 审计记录，并将返回的 id 写入结果。
    result.record_id = PushRecordLocked(topic, options, CommandStatus::Submitted, "已提交",
                                        // 参数续行：序列化字节数与当前时间。
                                        serialized->size(), now);
    // INFO 记录实际下发、字节数和审计 id，便于将运行日志与面板记录关联。
    // 日志在锁内同步输出；record_id 可与 UI 审计列表逐项对应。
    SPDLOG_INFO("下发指令 topic={} bytes={} record={}", topic, serialized->size(),
                // 日志参数：指令记录 id。
                result.record_id);
    // 返回已提交结果。
    return result;
}

/**
 * @brief 把一条协议回执关联到等待中的审计记录。
 * @param topic 回执所属 topic，必须与提交时一致。
 * @param protocol_command_id 协议层 command_id，对应 CommandOptions::protocol_command_id。
 * @param success true 标 Acked，false 标 Failed。
 * @param detail 可选说明；为空时按成功/失败填默认文案。
 * @note 从尾部反向扫描取最近一条匹配记录；找不到匹配（重复回执、记录已被环形淘汰）时静默返回。
 */
void CommandService::Acknowledge(const std::string_view topic,
                                 // 函数参数续行：协议指令编号与成功标记。
                                 const std::uint32_t protocol_command_id, const bool success,
                                 // 参数续行：详情文本。
                                 std::string detail) {
    // 与 Submit/Tick 互斥，避免同时修改同一记录状态。
    std::lock_guard<std::mutex> lock(mutex_);
    // 反向遍历：优先关联最近一条仍在等待的同编号记录。
    for (auto it = records_.rbegin(); it != records_.rend(); ++it) {
        // 跳过非 Submitted、不等待回执、未设置编号、编号不同或 topic 不同的记录。
        if (it->status != CommandStatus::Submitted || !it->expects_ack ||
            // 条件续行：协议指令编号不匹配或缺失。
            !it->protocol_command_id.has_value() ||
            *it->protocol_command_id != protocol_command_id || it->topic != topic) {
            // 继续检查更旧的记录。
            continue;
        }
        // 根据回执成功标志迁移到 Acked 或 Failed 终态。
        it->status = success ? CommandStatus::Acked : CommandStatus::Failed;
        // 有详情则移动保存；为空时按结果选择默认中文文案。
        it->detail = detail.empty() ? (success ? "回执成功" : "回执失败") : std::move(detail);
        // 记录本次状态更新时间。
        it->updated_at = clock_();
        // 已关联一条记录，立即返回；同一回执不继续修改更旧记录。
        return;
    }
}

/**
 * @brief 推进未决审计记录。
 * @note 主循环/UI 每帧调用一次，把 Submitted 记录推进到断链失败或回执超时终态。
 */
void CommandService::Tick() {
    // 独占锁保护记录遍历和状态更新。
    std::lock_guard<std::mutex> lock(mutex_);
    // 本轮 Tick 的统一当前时间。
    const TimePoint now = clock_();
    // 断链失效安全：链路断开后，所有仍在等回执的指令都不会再收到回执，
    // 立即标记 Failed 并记录原因；恢复连接后不会补发/续跑断链前的动作。
    const bool link_lost = connected_ && !connected_();
    // 遍历全部审计记录；队列有界，因此每帧开销固定上限。
    for (CommandRecord &record : records_) {
        // 只有 Submitted 是未决状态，其余终态直接跳过。
        if (record.status != CommandStatus::Submitted) continue;
        // 已确认断链时，无论是否等待回执，未确认指令都不能继续视为在途。
        if (link_lost) {
            // 标记失败，避免之后恢复连接又收到旧回执造成误关联。
            record.status = CommandStatus::Failed;
            // 写明失败原因是链路断开而非协议失败回执。
            record.detail = "链路断开：指令未确认，已取消";
            // 更新终结时间。
            record.updated_at = now;
            // 继续处理下一条记录。
            continue;
        }
        // 未断链但该指令不期待回执：保持 Submitted，不做超时处理。
        if (!record.expects_ack) continue;
        // 按记录 topic/类别重新获取提交时同类策略；策略为纯函数，规则保持一致。
        const Policy policy = PolicyFor(record.topic, record.command_class);
        // 当前时间达到或超过“上次更新时间+回执超时”即判定超时。
        if (now >= record.updated_at + policy.ack_timeout) {
            // 迁移到 Timeout 终态。
            record.status = CommandStatus::Timeout;
            // 填写统一超时说明。
            record.detail = "等待回执超时";
            // 记录超时发生时间；终态之后不会再被 Tick 改写。
            record.updated_at = now;
        }
    }
}

/**
 * @brief 拷出一份审计记录，供面板渲染。
 * @return 记录副本；调用方可在锁外安全使用。
 * @note 按时间正序（旧 -> 新）；数量不超过 kMaxRecords。
 */
std::vector<CommandRecord> CommandService::Snapshot() const {
    // const 方法也通过 mutable mutex 与写入者互斥。
    std::lock_guard<std::mutex> lock(mutex_);
    // 用 deque 的迭代器范围构造 vector，完成深拷贝后再释放锁。
    return {records_.begin(), records_.end()};
}

/**
 * @brief 查询当前审计记录条数。
 * @return 当前 deque 中的记录数，上限 kMaxRecords。
 */
std::size_t CommandService::RecordCount() const {
    // 加锁防止与 PushRecordLocked 的入队/淘汰并发。
    std::lock_guard<std::mutex> lock(mutex_);
    // 返回无符号记录数。
    return records_.size();
}

/**
 * @brief 指令类别转中文短名。
 * @param command_class 待转换类别。
 * @return 静态中文字符串；未知值返回“未知”。
 */
const char *ToString(const CommandClass command_class) {
    // 按枚举值逐个映射。
    switch (command_class) {
        // 连续控制量。
        case CommandClass::Control: return "控制";
        // 普通赛事动作。
        case CommandClass::Action: return "指令";
        // 需二次确认的关键动作。
        case CommandClass::Critical: return "关键";
    }
    // 枚举已穷举；防御非法整数转换产生的未知值。
    return "未知";
}

/**
 * @brief 指令状态转中文短名。
 * @param status 待转换状态。
 * @return 静态中文字符串；未知值返回“未知”。
 */
const char *ToString(const CommandStatus status) {
    // 按状态逐个映射为审计面板文案。
    switch (status) {
        // 预检或协议门禁拒绝。
        case CommandStatus::Rejected: return "拒绝";
        // 已提交但尚无最终结果。
        case CommandStatus::Submitted: return "已提交";
        // 成功回执。
        case CommandStatus::Acked: return "已回执";
        // 失败回执或断链取消。
        case CommandStatus::Failed: return "回执失败";
        // 等待回执超时。
        case CommandStatus::Timeout: return "超时";
    }
    // 防御未知枚举值，保证 UI 不出现空字符串。
    return "未知";
}

}  // namespace RoboGo::io
