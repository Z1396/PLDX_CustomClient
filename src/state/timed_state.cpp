// timed_state.cpp：下行数据时效表实现。
// 上游：各下行 handler 解析成功后调用 MarkUpdated，连接管理在断链/重连时调用 MarkLost/MarkAllLost；
// 下游：F3/自检页与规则模块读 Query 的同一份视图，避免把旧数据当成实时数据。
// 关键约束：只保存“时标 + 来源”，不存消息本体；表按元数据下标索引，未知 topic 一律忽略；
// 本类不做加锁，约定由 UI/主线程独占访问。
#include "state/timed_state.hpp"
#include <algorithm>

namespace RoboGo::state {

// 匿名命名空间：超时上下限与纯触发式 topic 的默认窗口只在本翻译单元使用。
namespace {
// 超时窗口的钳制区间：下限防止高频 topic 因抖动一两个周期就被判过期，上限防止低频 topic
// 长时间收不到数据仍显示为实时。
// 超时下限 120ms，避免高频数据因短暂调度抖动立刻被判为过期。
constexpr auto kMinTimeout = std::chrono::milliseconds(120);
// 超时上限 3s，避免低频 topic 长时间无数据仍显示实时。
constexpr auto kMaxTimeout = std::chrono::milliseconds(3000);
// 纯触发式 topic（Event/PenaltyInfo/MapClickInfo/Radar 等）没有固定周期，
// 不能用“多久没来”判定过期；只在断链时标 Lost。24h 表示“不会自然过期”。
constexpr auto kTriggeredTimeout = std::chrono::hours(24);
}  // namespace

/**
 * @brief 在元数据表里定位 topic 下标；未知 topic 返回 nullopt（调用方据此静默忽略）。
 */
std::optional<std::size_t> TimedState::IndexOf(const std::string_view topic) {
    // 取全部下行 topic 的静态元数据；返回值包含 topic 与频率等信息。
    const auto metadata = protocol::AllMessageMetadata();
    // 按元数据顺序线性查找，表规模小且不在视频热路径。
    for (std::size_t index = 0; index < metadata.size(); ++index) {
        // topic 完全匹配时返回其数组下标。
        if (metadata[index].topic == topic) return index;
    }
    // 未找到匹配项：返回空 optional，由调用方决定忽略。
    return std::nullopt;
}

/**
 * @brief 记一次成功更新：刷新时标、来源与计数，并清 lost 标志（断链恢复后下一条数据即回到 Fresh）。
 * @param topic 线上协议名，必须是元数据中的已知下行。
 */
void TimedState::MarkUpdated(const std::string_view topic, const DataSource source,
                             // 函数参数续行：当前时间点。
                             const TimePoint now) {
    // 先把协议 topic 映射为时效表下标。
    const auto index = IndexOf(topic);
    // 未知 topic 由协议统计页单独处理
    if (!index.has_value()) return;
    // 取得该 topic 对应的可变时标记录。
    TopicTiming &entry = entries_[*index];
    // 刷新最近一次成功解析的本地时刻。
    entry.updated_at = now;
    // 记录本条数据来源（裁判系统、操作手、共享或模拟器）。
    entry.source = source;
    // 内容修订号加一，供上层识别发生过更新。
    ++entry.revision;
    // 成功更新总次数加一，也用于区分从未收到与收到后断链。
    ++entry.count;
    // 收到新数据即清除显式 Lost；是否过期由后续 Query 按时间判断。
    entry.lost = false;
}

/**
 * @brief 标记录一条 topic 失效（通常由断链触发）。
 * @param topic 线上协议名。
 * @note 只标记曾经收到过数据（count > 0）的 topic：从未到达的仍应显示 Unknown，
 *       否则“还没连上”和“连上后断了”在面板上无法区分。
 */
void TimedState::MarkLost(const std::string_view topic) {
    // 查找 topic 下标。
    const auto index = IndexOf(topic);
    // 未知 topic 没有对应表项，直接忽略。
    if (!index.has_value()) return;
    // 取得目标记录。
    TopicTiming &entry = entries_[*index];
    // 只有成功收到过数据的 topic 才标记 Lost，从未到达者保持 Unknown。
    if (entry.count > 0) entry.lost = true;
}

// 全表失效：链路断开时一次标记，规则同上（只动已有数据的 topic）。
void TimedState::MarkAllLost() {
    // 遍历整张时效表。
    for (TopicTiming &entry : entries_) {
        // 对曾收到数据的 topic 设置显式失效标志。
        if (entry.count > 0) entry.lost = true;
    }
}

// 换局/重新登录时整体清空：所有 topic 回到“从未收到”的 Unknown 状态。
// 用值初始化的 TopicTiming 填充所有槽位，时标、来源、计数和 lost 全部恢复默认。
void TimedState::Reset() { entries_.fill(TopicTiming{}); }

/**
 * @brief 查询某 topic 在 now 时刻的时效视图（未知 topic 返回默认视图：Unknown、timeout=0）。
 * @param now 判定时刻；默认取当前稳态时钟，测试可注入。
 * @note 判定顺序固定：从未到达 -> 显式失效 -> 按 age 与 timeout 比较，先短路可避免用无效时标算出巨大 age。
 */
TopicTimingView TimedState::Query(const std::string_view topic, const TimePoint now) const {
    // 先构造默认视图；未知 topic 会直接返回它。
    TopicTimingView view;
    // 解析 topic 对应下标。
    const auto index = IndexOf(topic);
    // 未知 topic 返回默认 Unknown 视图和零超时。
    if (!index.has_value()) return view;

    // 复制原始时标记录到查询结果。
    view.timing = entries_[*index];
    // 按元数据频率计算该 topic 的超时窗口。
    view.timeout = TimeoutFor(topic);
    // count==0 表示本次运行从未成功收到该 topic。
    if (view.timing.count == 0) {
        // 从未收到：时效固定为 Unknown，不依据 epoch 时标计算年龄。
        view.validity = DataValidity::Unknown;
        // 返回 Unknown 视图。
        return view;
    }
    // 已收到过但被显式标记失效（通常是断链）时优先报告 Lost。
    if (view.timing.lost) {
        // 设置查询结果为 Lost。
        view.validity = DataValidity::Lost;
        // Lost 不再按经过时间细分为 Fresh/Stale。
        return view;
    }
    // 计算最近更新时刻到 now 的毫秒差。
    view.age = std::chrono::duration_cast<std::chrono::milliseconds>(now - view.timing.updated_at);
    // 注入的 now 可能早于 updated_at（测试/时钟调整），负值统一钳到 0，避免面板显示负数。
    // 注入时间早于更新时刻时把负年龄钳为 0。
    if (view.age < std::chrono::milliseconds::zero()) view.age = std::chrono::milliseconds::zero();
    // 边界取等号算实时：恰好等于 timeout 时仍在容忍范围内。
    // 年龄不超过超时窗口算 Fresh，否则为 Stale；等号仍属实时。
    view.validity = view.age <= view.timeout ? DataValidity::Fresh : DataValidity::Stale;
    // 返回包含时标、年龄、超时和状态的完整视图。
    return view;
}

/**
 * @brief 统计“曾有数据但已过期”的 topic 数量。
 * @param now 判定时刻。
 * @return Stale 条数；Lost 不计入（它由 LostCount 单独统计）。
 */
std::size_t TimedState::StaleCount(const TimePoint now) const {
    // 累计 Stale 数量，从 0 开始。
    std::size_t count = 0;
    // 遍历全部协议元数据，确保未知/缺失 topic 也按统一规则分类。
    for (const protocol::MessageMetadata &metadata : protocol::AllMessageMetadata()) {
        // 查询该 topic 在 now 时刻的时效。
        const auto view = Query(metadata.topic, now);
        // 只有自然过期的 Stale 才计数，Lost 单独统计。
        if (view.validity == DataValidity::Stale) ++count;
    }
    // 返回 Stale 条数。
    return count;
}

// 当前被标记为失效的 topic 数量（断链后为“曾有数据且已标记”的条数）。
std::size_t TimedState::LostCount() const {
    // 从 0 开始累计 Lost 数量。
    std::size_t count = 0;
    // 直接遍历时效表，无需再次解析 topic。
    for (const TopicTiming &entry : entries_) {
        // lost 标志为真时计数加一。
        if (entry.lost) ++count;
    }
    // 返回 Lost 条数。
    return count;
}

// 是否至少有一条 topic 收到过数据：用于区分“还没连上”和“连上但某类数据没来”。
bool TimedState::HasData() const {
    // 任一表项 count>0 即说明至少收到过一条已知下行。
    return std::any_of(entries_.begin(), entries_.end(),
                       // lambda 参数续行：按计数判断条目是否活跃。
                       [](const TopicTiming &entry) { return entry.count > 0; });
}

/**
 * @brief 按元数据频率推导某个 topic 的超时窗口。
 * @param topic 线上协议名。
 * @return 毫秒级超时；触发式或未知 topic 返回 24h（表示不会自然过期）。
 * @note 取 3 个周期（3000/hz）留出丢包与调度抖动余量，再钳制到 120ms~3s；
 *       优先用 max_hz（最小周期），频率为 0 时回落到 hz。
 */
std::chrono::milliseconds TimedState::TimeoutFor(const std::string_view topic) {
    // 在协议元数据中查找 topic；FindMessageMetadata 返回可空指针。
    const protocol::MessageMetadata *metadata = protocol::FindMessageMetadata(topic);
    // 未知 topic 按纯触发式处理，给予 24h 的“不自然过期”窗口。
    if (metadata == nullptr) return kTriggeredTimeout;
    // 优先使用最大频率；没有 max_hz 时回落到常规 hz，频率为 0 表示无固定周期。
    const double hz = metadata->max_hz > 0.0 ? metadata->max_hz : metadata->hz;
    // 非正频率视为触发式或未知周期，不按时间自然过期。
    if (hz <= 0.0) return kTriggeredTimeout;
    // 3 个周期对应 3000/hz 毫秒，并转换为整数毫秒。
    const auto timeout = std::chrono::milliseconds(static_cast<std::int64_t>(3000.0 / hz));
    // 将计算结果钳制到 120ms~3s 后返回。
    return std::clamp(timeout, kMinTimeout, kMaxTimeout);
}

// 数据来源 -> 中文短名，供 F3 页的“来源”列显示。
const char *ToString(const DataSource source) {
    // 按数据来源选择固定中文显示名。
    switch (source) {
        // 裁判系统 MQTT 下行。
        case DataSource::Referee: return "裁判系统";
        // 本机操作手产生的数据。
        case DataSource::Operator: return "操作手";
        // 队内终端共享数据。
        case DataSource::TeamShared: return "队内共享";
        // 模拟器或回放数据。
        case DataSource::Simulator: return "模拟器";
        // Unknown 没有专属名称，跳出 switch 后统一返回“未知”。
        case DataSource::Unknown: break;
    }
    // 未覆盖的枚举值或 Unknown 均显示“未知”。
    return "未知";
}

// 时效状态 -> 中文短名；“实时/过期/失效”是面板上的固定文案，勿随意改动。
const char *ToString(const DataValidity validity) {
    // 按数据时效枚举选择面板固定文案。
    switch (validity) {
        // 超时窗口内：实时。
        case DataValidity::Fresh: return "实时";
        // 曾有数据但超过窗口：过期。
        case DataValidity::Stale: return "过期";
        // 断链或显式失效：失效。
        case DataValidity::Lost: return "失效";
        // Unknown 跳出 switch，由下方兜底文案处理。
        case DataValidity::Unknown: break;
    }
    // Unknown 或非法枚举值显示“未知”。
    return "未知";
}

}  // namespace RoboGo::state
