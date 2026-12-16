/**
 * @file command_service.hpp
 * @brief 上行离散指令的校验、限频、幂等、审计与回执状态机。
 *
 * 职责：
 * - 协议校验 + 序列化（复用 outgoing_validator）；
 * - 连接状态、关键动作确认、按 topic 限频、幂等去重；
 * - 指令状态机与审计记录（Submitted/Acked/Failed/Timeout）；
 * - 通过可注入的 transport 回调发布，便于单元测试，不直接依赖 MqttClient。
 *
 * 线程模型：
 * - clock_、connected_、publish_、限频表、幂等表、审计队列均由 mutex_ 保护；
 * - Submit/Acknowledge/Tick/Snapshot 可从不同线程调用，但 publish_ 在持锁状态下执行，
 *   因此回调不得重入本服务；Bind/Unbind 由上层按生命周期串行调用。
 *
 * 不变量：
 * - 只有成功交给 publish_ 后才更新限频/幂等时间；
 * - 审计记录最多保留最近 256 条，记录 id 单调递增；
 * - 高频连续量（KeyboardMouseControl / CustomControl）仍走 PublishCommand 快路径，
 *   避免 75Hz 审计记录和额外开销；离散赛事指令统一走本服务。
 */
#pragma once

// std::chrono::steady_clock 与时间段：限频、幂等窗口和回执超时。
#include <chrono>
// std::size_t：记录字节数、容器大小。
#include <cstddef>
// std::uint32_t / uint64_t：协议命令编号与审计记录 id。
#include <cstdint>
// std::deque：按时间正序保存有界审计记录。
#include <deque>
// std::function：可注入时钟、连接查询和发布回调。
#include <functional>
// std::mutex / lock_guard：保护服务全部可变状态。
#include <mutex>
// std::optional：可选协议命令编号。
#include <optional>
// std::string：topic、标签、详情和序列化负载。
#include <string>
// std::string_view：提交时只读 topic，避免调用方反复构造字符串。
#include <string_view>
// std::unordered_map：topic 限频表与内容幂等表。
#include <unordered_map>
// std::vector：审计快照返回类型。
#include <vector>

// protobuf 消息基类：Submit 只需要 MessageLite 的序列化接口。
#include <google/protobuf/message_lite.h>

namespace RoboGo::io {

/**
 * @brief 指令危险级别，用于选择默认限频、幂等、回执超时与二次确认策略。
 */
enum class CommandClass {
    Control,  ///< 连续控制量（预留；高频路径目前仍走 PublishCommand）。
    Action,   ///< 普通赛事指令。
    Critical, ///< 发射/确认装配等危险动作，必须显式 confirmed。
};

/**
 * @brief 一条指令在审计状态机中的状态。
 */
enum class CommandStatus {
    Rejected,  ///< 未通过预检、校验、确认、限频或幂等检查，未交给发布回调。
    Submitted, ///< 已交给发布回调，不代表对端收到或执行成功。
    Acked,     ///< 收到协议回执且回执表示成功。
    Failed,    ///< 收到失败回执，或链路断开导致未确认指令被取消。
    Timeout,   ///< 期待回执但超过该类指令的回执等待时限。
};

/**
 * @brief 提交指令时的可选策略与审计信息。
 * @note 默认值适用于普通 Action；需要回执或二次确认的指令由 command_sender 显式设置。
 */
struct CommandOptions {
    /// 指令类别，决定 PolicyFor 的默认策略以及 Critical 确认门禁。
    CommandClass command_class = CommandClass::Action;
    /// 审计用可读名称；为空时 PushRecordLocked 使用 topic 作为标签。
    std::string label;
    /// 是否等待 Acknowledge；false 时 Submitted 后不会因无回执而超时。
    bool expects_ack = false;
    /// 与回执中的 command_id 对应；仅 expects_ack=true 时参与匹配。
    std::optional<std::uint32_t> protocol_command_id;
    /// Critical 必须为 true，表示 UI 已完成二次确认；其他类别不检查该字段。
    bool confirmed = false;
    /// false 时不写审计记录；限频与幂等仍照常执行，record_id 保持 0。
    bool track = true;
};

/**
 * @brief Submit 的同步返回结果。
 * @note accepted=true 仅表示已提交到发布回调；最终执行结果需看后续状态或审计记录。
 */
struct CommandResult {
    /// 是否通过全部门禁并成功调用 publish_。
    bool accepted = false;
    /// 成功时通常为 Submitted；失败时为 Rejected。
    CommandStatus status = CommandStatus::Rejected;
    /// 拒绝原因或“已提交”等可读说明。
    std::string detail;
    /// 对应审计记录 id；options.track=false 或未写记录时为 0。
    std::uint64_t record_id = 0;
};

/**
 * @brief 一条不可变历史快照式的审计记录（后续仅状态、详情和更新时间会变化）。
 */
struct CommandRecord {
    /// 单调递增的记录编号，从 1 开始。
    std::uint64_t id = 0;
    /// 线上协议 topic 名。
    std::string topic;
    /// 面板展示名称；未提供 label 时等于 topic。
    std::string label;
    /// 提交时的指令类别。
    CommandClass command_class = CommandClass::Action;
    /// 当前状态机状态。
    CommandStatus status = CommandStatus::Rejected;
    /// 拒绝原因、提交说明或回执/超时详情。
    std::string detail;
    /// 成功序列化后的字节数；尚未序列化即拒绝时为 0。
    std::size_t bytes = 0;
    /// 可选协议命令编号，用于关联回执。
    std::optional<std::uint32_t> protocol_command_id;
    /// 是否等待协议回执。
    bool expects_ack = false;
    /// 创建记录时的单调时钟时间。
    std::chrono::steady_clock::time_point created_at{};
    /// 最近一次状态更新时间；回执超时从该时间起算。
    std::chrono::steady_clock::time_point updated_at{};
};

/**
 * @brief 离散指令服务：同步预检并发布，异步回执经 Acknowledge 关联。
 * @note 实例可跨线程调用；回调重入、对象析构与外部 MqttClient 生命周期仍由上层保证。
 */
class CommandService {
    // 公开类型与服务接口：提交、回执、帧驱动 Tick 和审计快照。
public:
    /// 默认单调时钟类型；测试可注入不同的 ClockFn。
    using Clock = std::chrono::steady_clock;
    /// 时间点类型，用于策略计算和记录时间戳。
    using TimePoint = Clock::time_point;
    /// 可注入时钟函数，返回当前时间点。
    using ClockFn = std::function<TimePoint()>;
    /// 实时连接状态查询；返回 true 表示当前允许提交。
    using ConnectedFn = std::function<bool()>;
    /// 实际发布函数：参数为 topic 与已序列化 payload；异常表示发布提交失败。
    using PublishFn = std::function<void(std::string, std::string)>;

    /**
     * @brief 构造服务，初始未绑定连接查询和发布回调。
     * @param clock 时间源；默认取 steady_clock，测试可注入手动推进的时钟。
     */
    explicit CommandService(ClockFn clock = [] { return Clock::now(); });

    /**
     * @brief 获取进程默认实例。
     * @return 函数内静态单例；Application 启动时 Bind、退出时 Unbind。
     */
    static CommandService &Default();

    /**
     * @brief 绑定连接状态查询与发布出口。
     * @param connected 实时连接状态查询。
     * @param publish 同步提交序列化消息的发布回调。
     */
    void Bind(ConnectedFn connected, PublishFn publish);

    /**
     * @brief 解绑两个回调；之后 Submit 被拒绝，历史审计记录保留。
     */
    void Unbind();

    /**
     * @brief 查询连接查询与发布回调是否都已绑定。
     * @return 两者均存在时为 true；不再次调用 connected_ 判断实际网络状态。
     */
    [[nodiscard]] bool IsBound() const;

    /**
     * @brief 预检、校验并发布一条指令。
     * @param topic 线上协议名，必须与消息短类型名及校验规则匹配。
     * @param message 待序列化的 protobuf 消息。
     * @param options 指令类别、回执、确认、审计等选项。
     * @return accepted=true 表示已交给 publish_；否则 status=Rejected 且 detail 说明原因。
     * @note 发布回调抛出的 std::exception 或未知异常都会转换为拒绝结果。
     */
    CommandResult Submit(std::string_view topic, const google::protobuf::MessageLite &message,
                         // 参数续行：指令选项。
                         CommandOptions options = {});

    /**
     * @brief 将协议回执关联到最近一条匹配的 Submitted 记录。
     * @param topic 回执对应的原指令 topic。
     * @param protocol_command_id 协议命令编号，与 options.protocol_command_id 匹配。
     * @param success true 标记 Acked，false 标记 Failed。
     * @param detail 可选回执说明；为空时使用默认成功/失败文案。
     * @note 仅匹配 expects_ack=true 且带相同 command_id 的 Submitted 记录；
     *       重复回执、已终结记录或已淘汰记录会被忽略。
     */
    void Acknowledge(std::string_view topic, std::uint32_t protocol_command_id, bool success,
                     // 参数续行：详情文本。
                     std::string detail = {});

    /**
     * @brief 推进未决记录状态：检测断链，并把超过回执时限的 Submitted 标为 Timeout。
     * @note 应由主循环/UI 每帧调用；Acked/Failed/Timeout 等终态不会重复改写。
     */
    void Tick();

    /**
     * @brief 拷贝当前审计记录，供锁外渲染。
     * @return 按创建时间正序排列的记录副本，最多 kMaxRecords 条。
     */
    [[nodiscard]] std::vector<CommandRecord> Snapshot() const;

    /**
     * @brief 查询当前保留的审计记录条数。
     * @return records_ 大小，不超过 256。
     */
    [[nodiscard]] std::size_t RecordCount() const;

    // 私有策略、锁内辅助函数和受 mutex_ 保护的可变状态。
private:
    /**
     * @brief 某类指令的时间策略集合。
     */
    struct Policy {
        /// 同 topic 两次成功提交之间的最小间隔；0 表示不做 topic 限频。
        std::chrono::milliseconds min_interval{100};
        /// 相同 topic+payload 的去重窗口；0 表示不做幂等去重。
        std::chrono::milliseconds idempotency_window{150};
        /// 等待回执的超时时间，从提交或最后一次状态更新起算。
        std::chrono::milliseconds ack_timeout{1500};
        /// 是否启用内容幂等；false 时即使计算了 key 也不查重、不记录。
        bool idempotent = true;
    };

    /**
     * @brief 按 topic 与指令类别获取策略。
     * @param topic 线上协议名；MapClickCmd、RuneActivateCommand 有专属规则。
     * @param command_class 指令类别；未命中专属 topic 时决定默认策略。
     * @return 策略值对象；纯函数，不修改服务状态。
     */
    [[nodiscard]] static Policy PolicyFor(std::string_view topic, CommandClass command_class);

    /**
     * @brief 统一拒绝出口，按需写审计记录。
     * @param options 提交选项；track=false 时只返回结果、不落审计。
     * @param topic 线上协议名。
     * @param detail 拒绝原因。
     * @param bytes 已序列化字节数；尚未序列化时为 0。
     * @return accepted=false、status=Rejected 的结果。
     * @note 调用方必须持有 mutex_。
     */
    [[nodiscard]] CommandResult RejectLocked(CommandOptions &options, std::string_view topic,
                                             // 参数续行：详情文本与字节数。
                                             std::string detail, std::size_t bytes = 0);

    /**
     * @brief 向有界审计队列追加记录。
     * @param topic 线上协议名。
     * @param options 提供标签、类别、命令编号、是否等待回执等信息。
     * @param status 初始状态。
     * @param detail 状态说明。
     * @param bytes 序列化后的字节数。
     * @param now 创建和更新时间。
     * @return 新记录的单调递增 id。
     * @note 调用方必须持有 mutex_；超过上限时从队首淘汰最旧记录。
     */
    [[nodiscard]] std::uint64_t PushRecordLocked(std::string_view topic, CommandOptions &options,
                                                 // 参数续行：状态与详情文本。
                                                 CommandStatus status, std::string detail,
                                                 // 参数续行：字节数与当前时间。
                                                 std::size_t bytes, TimePoint now);

    /// 单调时钟源；构造后通常不变，但仍在 mutex_ 保护下调用。
    ClockFn clock_;
    /// 保护连接/发布回调、所有时间戳表和审计队列的互斥锁。
    mutable std::mutex mutex_;
    /// 实时连接状态查询；为空表示未绑定。
    ConnectedFn connected_;
    /// 序列化消息发布回调；为空表示未绑定，持锁调用且不得重入。
    PublishFn publish_;
    /// topic -> 最近一次成功提交时间，用于按 topic 限频。
    std::unordered_map<std::string, TimePoint> last_sent_;
    /// topic+payload 哈希 -> 最近成功提交时间，用于幂等窗口内去重。
    std::unordered_map<std::size_t, TimePoint> idempotency_;
    /// 有界审计记录队列，旧记录在前、新记录在后。
    std::deque<CommandRecord> records_;
    /// 下一条审计记录 id；从 1 开始单调递增。
    std::uint64_t next_record_id_ = 1;
};

/**
 * @brief 将指令类别转换为中文短名。
 * @param command_class 指令类别。
 * @return 静态字符串；未知枚举值返回“未知”，不返回空串。
 */
[[nodiscard]] const char *ToString(CommandClass command_class);

/**
 * @brief 将指令状态转换为中文短名。
 * @param status 指令状态。
 * @return 静态字符串；未知枚举值返回“未知”。
 */
[[nodiscard]] const char *ToString(CommandStatus status);

}  // namespace RoboGo::io
