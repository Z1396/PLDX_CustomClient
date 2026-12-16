// test_publish_gate.cpp：下行校验、重连退避、事件去重与发布门禁的回归。
//
// 测试策略：协议边界采用“合法上限/上限+1”的成对样本；退避和去重使用确定性序号与时间点；
// 发布门禁用只记录调用的 MQTT 替身，直接统计 publish 次数，无需 broker 或网络。
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
//
// 锁死的契约：outgoing_validator 的六类官方上限（含边界值本身合法）、重连退避曲线
// （100ms 起指数翻倍、上限 5000ms）、事件去重的 1 秒窗口与 16 条环形容量、
// 以及 PublishCommand 作为唯一发布出口“校验失败绝不 publish”的语义。
// 失败意味着：非法 payload 可能真的被发到线上，或断线后重连风暴/事件重复弹窗回归。
#include <cstdio>   // 共用测试输出依赖。
#include <optional> // 校验结果的 optional/expected 相关类型。
#include <string>   // payload、topic 和去重键。
#include <array>    // 固定数组类型。
#include <cstdint>  // 固定宽度整数。
#include <span>     // 字节视图。

#include "app/number_parser.hpp"    // 数字解析接口。
#include "app/robot_registry.hpp"   // robot_id 注册表。
#include "app/team_util.hpp"        // 阵营工具。
#include "custom_control_payload.hpp"  // CustomControl 消息类型。
#include "io/controller_input.hpp"  // 手柄输入接口。
#include "io/referee_frame.hpp"     // 裁判帧接口。
#include "mqtt/event_formatter.hpp" // 事件格式化接口。
#include "mqtt/event_dedup.hpp"     // 被测事件去重器。
#include "io/reconnect_backoff.hpp" // 被测重连退避函数。
#include "protocol/message_metadata.hpp"  // 消息元数据。
#include "protocol/outgoing_validator.hpp"  // 被测下行校验器。
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"    // 被测 PublishCommand 与序列化接口。
#include "protocol/radar_wire.hpp" // 雷达线格式。

#include "test_support.hpp"  // 共享断言与计数。

namespace robo_test {

/**
 * @brief 逐条验证官方长度/位宽/数量约束的边界值。
 * @note 每组都是“上限值允许、上限 +1 拒绝”的成对断言：只测拒绝会漏掉“把上限写小”这类回归。
 *       数量类规则额外覆盖 0（本帧不携带）必须放行，这是官方约定而非疏漏。
 */
void TestOutgoingValidator() {
    using RoboGo::protocol::ValidateOutgoing;  // 按 topic 和消息类型执行校验。

    CustomControl custom_control;                       // 自定义控制消息。
    custom_control.mutable_data()->assign(60, '\0');    // 官方数据长度上限 60 字节。
    Check(ValidateOutgoing("CustomControl", custom_control).has_value(), "CustomControl 60B allowed");  // 恰好 60 必须通过。
    custom_control.mutable_data()->push_back('\0');      // 增加到 61 字节。
    Check(!ValidateOutgoing("CustomControl", custom_control).has_value(), "CustomControl 61B rejected");  // 上限+1 必须拒绝。

    CustomByteBlock byte_block;                          // 自定义字节块消息。
    byte_block.mutable_data()->assign(300, '\0');        // 官方上限 300 字节。
    Check(ValidateOutgoing("CustomByteBlock", byte_block).has_value(), "CustomByteBlock 300B allowed");  // 300 合法。
    byte_block.mutable_data()->push_back('\0');           // 增加到 301。
    Check(!ValidateOutgoing("CustomByteBlock", byte_block).has_value(), "CustomByteBlock 301B rejected");  // 301 拒绝。

    // 固定长度规则：MapClick 的 robot_id 必须是 7 字节，6 字节和 8 字节都要拒绝。
    for (const char *topic : {"MapClickInfo", "MapClickCmd"}) {
        // 下行 MapClickInfo 固定 robot_id 长度校验。
        if (std::string_view(topic) == "MapClickInfo") {
            MapClickInfo message;                         // 地图点击信息（下行类型）。
            message.set_robot_id(std::string(7, '\0'));   // 合法 7 字节 id。
            Check(ValidateOutgoing(topic, message).has_value(), "MapClickInfo 7B allowed");  // 上界/固定长度 7 通过。
            message.set_robot_id(std::string(6, '\0'));   // 缩短到 6 字节。
            Check(!ValidateOutgoing(topic, message).has_value(), "MapClickInfo 6B rejected");  // 过短必须拒绝。
        // 上行 MapClickCmd 固定 robot_id 长度校验。
        } else {
            MapClickCmd message;                          // 地图点击指令（上行类型）。
            message.set_robot_id(std::string(7, '\0'));   // 合法 7 字节。
            Check(ValidateOutgoing(topic, message).has_value(), "MapClickCmd 7B allowed");  // 7 字节通过。
            message.set_robot_id(std::string(8, '\0'));   // 增加到 8 字节。
            Check(!ValidateOutgoing(topic, message).has_value(), "MapClickCmd 8B rejected");  // 过长必须拒绝。
        }
    }

    // 位宽规则：键鼠位掩码只用 bit 0~15，0xFFFF 合法而 0x10000 超出定义。
    KeyboardMouseControl keyboard;                  // 键鼠控制消息。
    keyboard.set_keyboard_value(0xFFFF);            // 所有已定义位均置 1。
    Check(ValidateOutgoing("KeyboardMouseControl", keyboard).has_value(), "keyboard bit15 allowed");  // bit15 合法。
    keyboard.set_keyboard_value(0x10000);           // 使用 bit16，超出 16 位定义。
    Check(!ValidateOutgoing("KeyboardMouseControl", keyboard).has_value(), "keyboard bit16 rejected");  // 高位必须拒绝。

    GlobalUnitStatus unit;  // 全局单位状态消息。
    Check(ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "empty robot_health allowed");  // 0 条是合法空列表。
    for (int i = 0; i < 8; ++i) unit.add_robot_health(400);  // 添加 8 个机器人血量条目。
    Check(ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "8 robot_health allowed");  // 上限 8 合法。
    unit.add_robot_health(400);  // 第 9 条。
    Check(!ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "9 robot_health rejected");  // 超出数量上限拒绝。

    RadarInfoToClient radar;  // 雷达目标消息。
    Check(ValidateOutgoing("RadarInfoToClient", radar).has_value(), "empty radar allowed");  // 0 目标合法。
    for (int i = 0; i < 8; ++i) radar.add_robots_info();  // 添加 8 个空目标条目。
    Check(ValidateOutgoing("RadarInfoToClient", radar).has_value(), "8 radar targets allowed");  // 上限 8 合法。
    radar.add_robots_info();  // 第 9 个目标。
    Check(!ValidateOutgoing("RadarInfoToClient", radar).has_value(), "9 radar targets rejected");  // 第 9 个必须拒绝。

    GameStatus wrong_type;  // 实际消息类型与 topic 不符。
    Check(!ValidateOutgoing("DartCommand", wrong_type).has_value(), "topic/type mismatch rejected");  // 防止把错误 protobuf 发到目标 topic。
}

/**
 * @brief 锁定重连退避曲线：100ms 起每次失败翻倍，封顶 5000ms。
 * @note 曲线同时约束“重连不要太频繁拖垮主线程”和“长时间断线后仍能较快重试”；
 *       失败通常意味着有人把上限或基数改错，真机上会表现为重连风暴或恢复迟钝。
 */
void TestReconnectBackoff() {
    using RoboGo::io::ComputeReconnectDelay;  // 输入连续失败次数，返回等待时长。
    CheckEq(ComputeReconnectDelay(0).count(), 100, "backoff: failures=0 -> 100ms");  // 尚未失败也使用初始 100ms。
    CheckEq(ComputeReconnectDelay(1).count(), 100, "backoff: 1 -> 100ms");  // 第 1 次失败仍为 100ms。
    CheckEq(ComputeReconnectDelay(2).count(), 200, "backoff: 2 -> 200ms");  // 第 2 次翻倍。
    CheckEq(ComputeReconnectDelay(3).count(), 400, "backoff: 3 -> 400ms");  // 第 3 次为 400ms。
    CheckEq(ComputeReconnectDelay(4).count(), 800, "backoff: 4 -> 800ms");  // 第 4 次为 800ms。
    CheckEq(ComputeReconnectDelay(5).count(), 1600, "backoff: 5 -> 1600ms");  // 第 5 次为 1.6s。
    CheckEq(ComputeReconnectDelay(6).count(), 3200, "backoff: 6 -> 3200ms");  // 第 6 次为 3.2s。
    CheckEq(ComputeReconnectDelay(7).count(), 5000, "backoff: 7 capped at 5000ms");  // 下一档本应 6.4s，但封顶 5s。
    CheckEq(ComputeReconnectDelay(1000).count(), 5000, "backoff: far future capped");  // 极大失败次数也不能溢出或超过上限。
}

/**
 * @brief 验证事件去重的窗口语义与环形容量行为。
 * @note 去重键是完整 payload：窗口内完全相同才抑制，不同 payload 必须放行；
 *       超过 16 条容量后旧条目被覆盖，新事件不能被误拒；Reset 后历史清空。
 */
void TestEventDedup() {
    using Clock = RoboGo::mqtt::EventDeduplicator::Clock;  // 与生产代码一致的时钟类型。
    RoboGo::mqtt::EventDeduplicator dedup;                 // 默认窗口和容量。
    const auto t0 = Clock::now();                         // 固定起点的真实时间；后续均使用相对偏移。

    Check(dedup.ShouldProcess("event-1", t0), "dedup: first event processed");  // 首次出现必须处理。
    // 校验 200ms 内相同 payload 被去重抑制。
    Check(!dedup.ShouldProcess("event-1", t0 + std::chrono::milliseconds(200)),
          "dedup: same payload within window suppressed");  // 200ms 内相同 payload 应抑制。
    // 校验不同 payload 正常放行。
    Check(dedup.ShouldProcess("event-2", t0 + std::chrono::milliseconds(300)),
          "dedup: different payload processed");  // 不同 payload 不能误去重。
    // 校验超过 1s 窗口后相同 payload 再次放行。
    Check(dedup.ShouldProcess("event-1", t0 + std::chrono::milliseconds(1200)),
          "dedup: same payload after window processed again");  // 超过 1s 窗口后允许再次处理。
    // 环形容量溢出后仍能正常工作，不会因旧条目堆积拒绝新事件。
    for (int i = 0; i < 40; ++i) {
        const std::string payload = "bulk-" + std::to_string(i);  // 40 个互不相同的新事件。
        Check(dedup.ShouldProcess(payload, t0 + std::chrono::seconds(5)), "dedup: bulk unique processed");  // 容量覆盖不能误拒新键。
    }
    dedup.Reset();  // 清空全部去重历史。
    Check(dedup.ShouldProcess("event-1", t0 + std::chrono::seconds(6)), "dedup: reset clears history");  // Reset 后旧事件重新放行。
}

// 发布出口替身：只统计 publish 调用次数与最后一次的 topic/长度。
// 用它就能证明“被拒绝的指令一次都没有到达 publish”，不必启动 MQTT。
struct CountingMqttClient {
    int publish_calls = 0;          // 实际 publish 次数。
    std::string last_topic;         // 最后一次发布的 topic。
    std::size_t last_bytes = 0;     // 最后一次 payload 的字节数。
    // 与真实 MQTT 客户端对应的发布接口；只记录，不进行网络 IO。
    void publish(const std::string &topic, const std::string &payload) {
        ++publish_calls;       // 每次调用计数加一。
        last_topic = topic;    // 保存 topic 供断言。
        last_bytes = payload.size();  // 保存序列化后的长度。
    }
};

/**
 * @brief 验证唯一发布出口的门禁语义。
 * @note 三类断言：非法指令与类型不匹配时 publish_calls 必须保持不变；合法指令必须恰好发布一次、
 *       且 topic 原样透传；ValidateAndSerialize 的返回值可直接当“能否发布”的判据。
 */
void TestPublishCommandGate() {
    CountingMqttClient client;  // 每个场景独立计数，初值为 0。

    MapClickCmd invalid;                         // 非法地图点击指令。
    invalid.set_robot_id(std::string(8, '\0')); // robot_id 为 8 字节。
    // 校验非法指令被发布门禁拒绝。
    Check(!RoboGo::io::PublishCommand(client, "MapClickCmd", invalid),
          "gate: invalid command rejected");  // 门禁应返回 false。
    CheckEq(client.publish_calls, 0, "gate: invalid command never reaches publish");  // 关键：一次网络发布都不能发生。

    MapClickCmd valid;                          // 合法地图点击指令。
    valid.set_robot_id(std::string(7, '\0'));   // 合法 7 字节 id。
    valid.set_map_x(1.0f);                      // 填充 x 坐标。
    valid.set_map_y(2.0f);                      // 填充 y 坐标。
    // 校验合法指令被接受。
    Check(RoboGo::io::PublishCommand(client, "MapClickCmd", valid),
          "gate: valid command accepted");  // 合法指令应返回 true。
    CheckEq(client.publish_calls, 1, "gate: valid command published once");  // 恰好发布一次，不能重试或重复序列化发布。
    CheckStr(client.last_topic, "MapClickCmd", "gate: topic preserved");  // topic 必须原样传递。
    Check(client.last_bytes > 0, "gate: payload serialized");  // 发布内容必须是非空 protobuf 负载。

    // topic/类型不一致同样不应发布。
    GameStatus wrong;  // 与 DartCommand 不匹配的消息类型。
    // 校验 topic/类型不匹配被拒绝。
    Check(!RoboGo::io::PublishCommand(client, "DartCommand", wrong),
          "gate: type mismatch rejected");  // 类型不匹配返回 false。
    CheckEq(client.publish_calls, 1, "gate: mismatch does not publish");  // 调用次数保持上一场景的 1。

    // ValidateAndSerialize：失败给错误，成功给非空负载。
    const auto bad = RoboGo::protocol::ValidateAndSerialize("MapClickCmd", invalid);  // 单独验证序列化前置校验。
    Check(!bad.has_value(), "gate: ValidateAndSerialize rejects invalid");  // 非法消息不得产生可发布字节串。
    const auto good = RoboGo::protocol::ValidateAndSerialize("MapClickCmd", valid);  // 合法消息序列化。
    Check(good.has_value() && !good->empty(), "gate: ValidateAndSerialize returns payload");  // 成功时必须返回非空负载。
}

}  // namespace robo_test
