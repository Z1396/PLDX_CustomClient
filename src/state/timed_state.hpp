// timed_state.hpp：下行数据的来源、更新时刻与时效判定。
// 上游：MQTT handler 解析成功后调用 MarkUpdated，连接管理调用 MarkLost/MarkAllLost；
// 下游：F3/自检页、规则模块与其他需要判断数据是否仍可信的 UI。
// 线程模型：不内部加锁，约定由 UI/主线程独占访问；测试可注入 TimePoint。
// 关键不变量：只保存时标、来源、计数和 lost，不保存消息本体；未知 topic 不写入表。
// 判定优先级：从未收到为 Unknown，显式失效为 Lost，其余再按年龄和超时分为 Fresh/Stale。
// timed_state.hpp：下行数据的来源、更新时刻与时效判定。
// 设计目标：
// - 每个 topic 只保留一份权威时标，handler 解析成功后自动刷新；
// - UI/规则模块读同一份时效视图，避免“旧数据当实时数据”；
// - 断链时显式标记 Lost，重连后由新消息自动恢复 Fresh；
// - 不依赖 UI、MQTT 或 State 的其他字段，便于独立测试。
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "protocol/message_metadata.hpp"
namespace RoboGo::state {

/**
 * @brief 时效数据的来源分类。
 */
enum class DataSource {
    /// @brief 尚未记录来源，或无法识别。
    Unknown,
    // 裁判系统 MQTT
    Referee,
    // 本机操作手输入
    Operator,
    // 队内终端共享
    TeamShared,
    // 模拟器/回放
    Simulator,
};

/**
 * @brief 某条下行 topic 在查询时刻的可信状态。
 */
enum class DataValidity {
    // 尚未收到过有效数据
    Unknown,
    // 在超时窗口内
    Fresh,
    // 超过超时窗口，但曾有有效数据
    Stale,
    // 链路断开或显式失效
    Lost,
};

/**
 * @brief 单个 topic 的原始时标与累计更新信息。
 */
struct TopicTiming {
    /// @brief 最近一次成功更新的稳态时钟时刻；默认 epoch 表示尚未更新。
    std::chrono::steady_clock::time_point updated_at{};
    /// @brief 最近一次成功更新的数据来源。
    DataSource source = DataSource::Unknown;
    // 每次成功更新 +1
    std::uint64_t revision = 0;
    // 成功更新次数
    std::uint64_t count = 0;
    /// @brief 是否被显式标记失效；通常由断链触发，新消息会清除。
    bool lost = false;
};

/**
 * @brief Query 返回的完整快照，包含原始记录、年龄、超时和最终状态。
 */
struct TopicTimingView {
    /// @brief 查询时复制的 topic 原始时标记录。
    TopicTiming timing{};
    /// @brief 距最近更新的非负时长；Unknown 时通常为 0。
    std::chrono::milliseconds age{0};
    /// @brief 按协议频率推导的超时窗口；触发式 topic 为 24h。
    std::chrono::milliseconds timeout{0};
    /// @brief 按固定优先级计算出的时效状态。
    DataValidity validity = DataValidity::Unknown;
};

/**
 * @brief 按协议元数据下标保存全部已知下行 topic 的时效表。
 * @note 不可从多个线程并发调用非 const 更新接口；Query 也应遵守同一主线程访问约定。
 */
class TimedState {
// 公共接口。
public:
    /// @brief 全表统一使用稳态时钟，避免系统时间回拨影响年龄计算。
    using Clock = std::chrono::steady_clock;
    /// @brief 可注入的时间点类型，便于确定性测试。
    using TimePoint = Clock::time_point;

    // handler 解析成功后调用；topic 必须是元数据中的已知下行。
    /**
     * @brief 记录一次成功解析，并刷新来源、时标、修订号和计数。
     * @param topic 协议元数据中的 topic 名。
     * @param source 数据来源，默认裁判系统。
     * @param now 本次更新时间，默认当前稳态时钟。
     */
    void MarkUpdated(std::string_view topic, DataSource source = DataSource::Referee,
                     // 参数续行：当前时间点默认值。
                     TimePoint now = Clock::now());

    /**
     * @brief 链路断开时标记单个 topic 为 Lost；从未收到数据的 topic 保持 Unknown。
     * @param topic 协议元数据中的 topic 名。
     */
    void MarkLost(std::string_view topic);
    /**
     * @brief 将所有曾收到数据的 topic 标记为 Lost；从未收到者保持 Unknown。
     */
    /// @brief 将所有曾经收到数据的 topic 标记为 Lost。
    void MarkAllLost();

    /// @brief 换局或重新登录时清空全部时标，使所有 topic 回到 Unknown。
    void Reset();

    /**
     * @brief 查询单个 topic 在指定时刻的时效视图。
     * @param topic 协议 topic 名；未知 topic 返回默认 Unknown 视图。
     * @param now 判定时刻，可由测试注入。
     */
    [[nodiscard]] TopicTimingView Query(std::string_view topic,
                                        // 参数续行：当前时间点默认值。
                                        TimePoint now = Clock::now()) const;

    /**
     * @brief 统计自然过期的 Stale topic 数量；Lost 不计入。
     * @param now 判定时刻，可由测试注入。
     */
    // now 用于逐 topic 计算 Stale；默认取当前时刻。
    [[nodiscard]] std::size_t StaleCount(TimePoint now = Clock::now()) const;
    /**
     * @brief 统计 lost 标志为真的 topic 数；该查询不依赖当前时间。
     */
    /// @brief 返回 lost 标志为真的 topic 数量。
    [[nodiscard]] std::size_t LostCount() const;
    /**
     * @brief 判断是否至少有一个已知 topic 成功更新过。
     * @return 有任意 count>0 的表项时返回 true。
     */
    /// @brief 是否至少有一个已知 topic 成功收到过数据。
    [[nodiscard]] bool HasData() const;

    /**
     * @brief 按元数据频率推导超时：3 个周期并钳制在 120ms~3s。
     * @param topic 协议 topic；未知或非周期 topic 返回 24h。
     */
    [[nodiscard]] static std::chrono::milliseconds TimeoutFor(std::string_view topic);

// 私有实现：topic 到元数据下标的映射和定长记录表。
private:
    /// @brief 在线性元数据表中查找 topic；未知名称返回 nullopt。
    /// @brief 查找 topic 对应的元数据下标；未知 topic 返回 nullopt。
    [[nodiscard]] static std::optional<std::size_t> IndexOf(std::string_view topic);
    /// @brief 按协议元数据下标排列的全部 topic 时标。
    std::array<TopicTiming, protocol::kMessageMetadataCount> entries_{};
};

/**
 * @brief 将数据来源转换为 F3 页面使用的中文短名。
 */
[[nodiscard]] const char *ToString(DataSource source);
/**
 * @brief 将时效状态转换为面板使用的中文固定文案。
 */
[[nodiscard]] const char *ToString(DataValidity validity);

}  // namespace RoboGo::state
