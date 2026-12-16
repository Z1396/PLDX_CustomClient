// MQTT 下行消息分发：按 topic 查表调用对应处理函数，并统一收口 protobuf 解析日志。
//
// 上游：DispatchMqttMessage 在具体 handler 内调用 ParseInto。
// 下游：解析成功后填充调用方的 message、刷新 topic 数据时效并返回 true；
//       解析失败记录 ERROR 与累计失败数，返回 false，handler 不得覆盖旧 State。
// 关键约束：模板必须定义在头文件；g_parse_timed_state 仅在主线程单次分发期间有效，
//           无分发上下文的独立测试直接调用 ParseInto 时不更新时效。
#pragma once

#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
// State 完整定义（各处理函数写入的目标）
#include "main_window.hpp"
// 解析失败计数（协议调试页）
#include "mqtt/protocol_stats.hpp"
// 解析成功后的数据时效标记
#include "state/timed_state.hpp"
namespace RoboGo::mqtt {

// detail 命名空间只承载路由实现共享的线程局部解析上下文，不属于业务接口。
namespace detail {
// 由 DispatchMqttMessage 在调用 handler 期间设置；ParseInto 成功后自动写入时效表。
// 线程局部指针只在当前主线程的单次分发内有效，嵌套调用由 TimedScope 保存并恢复旧值。
// 初始 nullptr 表示没有分发上下文（例如独立测试直接调用 ParseInto），此时不更新时效。
inline thread_local state::TimedState *g_parse_timed_state = nullptr;
}  // namespace detail

// 单个 topic 的处理函数签名。
// state   ：待刷新的全局状态；
// topic   ：话题名，仅用于日志（由分发表传入，保证与表项一致）；
// payload ：protobuf 原始字节串。
using MessageHandler = void (*)(State &state, std::string_view topic, const std::string &payload);

// 分发表条目。整张表必须按 topic 字典序排列，二分查找依赖该前提（有 static_assert 兜底）。
struct TopicEntry {
    // 话题名，与裁判系统协议里的消息类型一致（如 "GameStatus"）
    std::string_view topic;
    // 该话题的处理函数
    MessageHandler handle;
};

// 反序列化 payload 到 message，并统一输出成功/失败日志。
// 返回 true 表示解析成功，调用方可以安全地把 message 写入 State。
//
// 统一收口的意义：原来每个 topic 都要重复一遍「构造 → ParseFromString → 成功日志 → 赋值 → 失败日志」，
// 23 个分支里大部分是同一个模式；抽成模板后每个处理函数只剩 2 行，新增 topic 也不会再抄错。
/**
 * @brief 将下行 protobuf 负载反序列化到消息对象，并统一记录解析结果与数据时效。
 * @tparam Message 具体 protobuf 消息类型，必须提供 ParseFromString。
 * @param topic 线上 topic 名，用于日志、失败计数和时效表索引。
 * @param payload 未解析的二进制 protobuf 数据。
 * @param message 调用方拥有的输出对象；只有解析成功后才可写入 State。
 * @return true=解析成功；false=解析失败，调用方应保留上一帧状态。
 * @note 成功且存在分发上下文时，以 DataSource::Referee 刷新 topic 时间戳；
 *       flat 雷达不经过此模板，成功后由 handler 手动 MarkUpdated。
 */
template<typename Message>
// 参数续行：topic、payload 与输出消息。
bool ParseInto(std::string_view topic, const std::string &payload, Message &message) {
    /*# `message.ParseFromString(payload)`
    这是 **Google Protobuf（Protocol Buffers）** 的反序列化 API（C++ / Python 版本），RM 电控 / 视觉通信最常用腾讯云
    > 作用：**把二进制字节流 payload 解析填充到这个 message 对象里**（二进制 → proto 对象）
    ### 对应关系
    - `SerializeToString()`：序列化，对象 → 二进制字节串（发出去）
    - `ParseFromString(payload)`：反序列化，二进制字节串 → 填充对象（收到包解析）
     */
    // ParseFromString 只负责二进制反序列化；失败时 message 的状态不作为本帧有效快照。
    if (!message.ParseFromString(payload)) {
        // 记录 topic 和负载字节数，便于定位损坏包或协议类型不匹配。
        SPDLOG_ERROR("MQTT消息解析失败 topic={} bytes={}", topic, payload.size());
        // 累加该 topic 的解析失败统计；未知 topic 的统计函数会忽略。
        RecordParseFailure(topic);
        // 返回失败，调用方不得用该对象覆盖 State。
        return false;
    }
    // 只有处于 DispatchMqttMessage 的 TimedScope 中才刷新时效。
    if (detail::g_parse_timed_state != nullptr) {
        // 标记数据来源为裁判系统，并记录本次成功接收时间。
        detail::g_parse_timed_state->MarkUpdated(topic, state::DataSource::Referee);
    }
    // 成功路径仅输出 DEBUG，避免 10Hz 周期消息造成日志噪声。
    SPDLOG_DEBUG("MQTT消息解析成功 topic={}", topic);
    // 告知 handler 可以读取字段并更新业务状态。
    return true;
}

// 分发表中的全部话题，供 MQTT 订阅时使用。
// 这样「订阅什么」与「能处理什么」只有一份定义：新增协议消息只改表，不会再出现
// 「表里有、订阅漏了」导致消息永远收不到、界面也不报错的情况。
std::span<const TopicEntry> AllTopics();

// 按 topic 分发一条消息；未匹配到任何处理函数时输出 WARN。
// 该 WARN 是发现「协议新增话题」的唯一线索，不要删除。
void DispatchMqttMessage(State &state, const std::string &topic, const std::string &payload);

}  // namespace RoboGo::mqtt

