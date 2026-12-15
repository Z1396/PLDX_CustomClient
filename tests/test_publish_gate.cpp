// test_publish_gate.cpp：下行校验、重连退避、事件去重与发布门禁的回归。
//
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
//
// 锁死的契约：outgoing_validator 的六类官方上限（含边界值本身合法）、重连退避曲线
// （100ms 起指数翻倍、上限 5000ms）、事件去重的 1 秒窗口与 16 条环形容量、
// 以及 PublishCommand 作为唯一发布出口“校验失败绝不 publish”的语义。
// 失败意味着：非法 payload 可能真的被发到线上，或断线后重连风暴/事件重复弹窗回归。
#include <cstdio>
#include <optional>
#include <string>
#include <array>
#include <cstdint>
#include <span>

#include "app/number_parser.hpp"
#include "app/robot_registry.hpp"
#include "app/team_util.hpp"
#include "custom_control_payload.hpp"
#include "io/controller_input.hpp"
#include "io/referee_frame.hpp"
#include "mqtt/event_formatter.hpp"
#include "mqtt/event_dedup.hpp"
#include "io/reconnect_backoff.hpp"
#include "protocol/message_metadata.hpp"
#include "protocol/outgoing_validator.hpp"
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"
#include "protocol/radar_wire.hpp"

#include "test_support.hpp"

namespace robo_test {

/**
 * @brief 逐条验证官方长度/位宽/数量约束的边界值。
 * @note 每组都是“上限值允许、上限 +1 拒绝”的成对断言：只测拒绝会漏掉“把上限写小”这类回归。
 *       数量类规则额外覆盖 0（本帧不携带）必须放行，这是官方约定而非疏漏。
 */
void TestOutgoingValidator() {
    using RoboGo::protocol::ValidateOutgoing;

    CustomControl custom_control;
    custom_control.mutable_data()->assign(60, '\0');
    Check(ValidateOutgoing("CustomControl", custom_control).has_value(), "CustomControl 60B allowed");
    custom_control.mutable_data()->push_back('\0');
    Check(!ValidateOutgoing("CustomControl", custom_control).has_value(), "CustomControl 61B rejected");

    CustomByteBlock byte_block;
    byte_block.mutable_data()->assign(300, '\0');
    Check(ValidateOutgoing("CustomByteBlock", byte_block).has_value(), "CustomByteBlock 300B allowed");
    byte_block.mutable_data()->push_back('\0');
    Check(!ValidateOutgoing("CustomByteBlock", byte_block).has_value(), "CustomByteBlock 301B rejected");

    // 固定长度规则：MapClick 的 robot_id 必须是 7 字节，6 字节和 8 字节都要拒绝。
    for (const char *topic : {"MapClickInfo", "MapClickCmd"}) {
        if (std::string_view(topic) == "MapClickInfo") {
            MapClickInfo message;
            message.set_robot_id(std::string(7, '\0'));
            Check(ValidateOutgoing(topic, message).has_value(), "MapClickInfo 7B allowed");
            message.set_robot_id(std::string(6, '\0'));
            Check(!ValidateOutgoing(topic, message).has_value(), "MapClickInfo 6B rejected");
        } else {
            MapClickCmd message;
            message.set_robot_id(std::string(7, '\0'));
            Check(ValidateOutgoing(topic, message).has_value(), "MapClickCmd 7B allowed");
            message.set_robot_id(std::string(8, '\0'));
            Check(!ValidateOutgoing(topic, message).has_value(), "MapClickCmd 8B rejected");
        }
    }

    // 位宽规则：键鼠位掩码只用 bit 0~15，0xFFFF 合法而 0x10000 超出定义。
    KeyboardMouseControl keyboard;
    keyboard.set_keyboard_value(0xFFFF);
    Check(ValidateOutgoing("KeyboardMouseControl", keyboard).has_value(), "keyboard bit15 allowed");
    keyboard.set_keyboard_value(0x10000);
    Check(!ValidateOutgoing("KeyboardMouseControl", keyboard).has_value(), "keyboard bit16 rejected");

    GlobalUnitStatus unit;
    Check(ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "empty robot_health allowed");
    for (int i = 0; i < 8; ++i) unit.add_robot_health(400);
    Check(ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "8 robot_health allowed");
    unit.add_robot_health(400);
    Check(!ValidateOutgoing("GlobalUnitStatus", unit).has_value(), "9 robot_health rejected");

    RadarInfoToClient radar;
    Check(ValidateOutgoing("RadarInfoToClient", radar).has_value(), "empty radar allowed");
    for (int i = 0; i < 8; ++i) radar.add_robots_info();
    Check(ValidateOutgoing("RadarInfoToClient", radar).has_value(), "8 radar targets allowed");
    radar.add_robots_info();
    Check(!ValidateOutgoing("RadarInfoToClient", radar).has_value(), "9 radar targets rejected");

    GameStatus wrong_type;
    Check(!ValidateOutgoing("DartCommand", wrong_type).has_value(), "topic/type mismatch rejected");
}

/**
 * @brief 锁定重连退避曲线：100ms 起每次失败翻倍，封顶 5000ms。
 * @note 曲线同时约束“重连不要太频繁拖垮主线程”和“长时间断线后仍能较快重试”；
 *       失败通常意味着有人把上限或基数改错，真机上会表现为重连风暴或恢复迟钝。
 */
void TestReconnectBackoff() {
    using RoboGo::io::ComputeReconnectDelay;
    CheckEq(ComputeReconnectDelay(0).count(), 100, "backoff: failures=0 -> 100ms");
    CheckEq(ComputeReconnectDelay(1).count(), 100, "backoff: 1 -> 100ms");
    CheckEq(ComputeReconnectDelay(2).count(), 200, "backoff: 2 -> 200ms");
    CheckEq(ComputeReconnectDelay(3).count(), 400, "backoff: 3 -> 400ms");
    CheckEq(ComputeReconnectDelay(4).count(), 800, "backoff: 4 -> 800ms");
    CheckEq(ComputeReconnectDelay(5).count(), 1600, "backoff: 5 -> 1600ms");
    CheckEq(ComputeReconnectDelay(6).count(), 3200, "backoff: 6 -> 3200ms");
    CheckEq(ComputeReconnectDelay(7).count(), 5000, "backoff: 7 capped at 5000ms");
    CheckEq(ComputeReconnectDelay(1000).count(), 5000, "backoff: far future capped");
}

/**
 * @brief 验证事件去重的窗口语义与环形容量行为。
 * @note 去重键是完整 payload：窗口内完全相同才抑制，不同 payload 必须放行；
 *       超过 16 条容量后旧条目被覆盖，新事件不能被误拒；Reset 后历史清空。
 */
void TestEventDedup() {
    using Clock = RoboGo::mqtt::EventDeduplicator::Clock;
    RoboGo::mqtt::EventDeduplicator dedup;
    const auto t0 = Clock::now();

    Check(dedup.ShouldProcess("event-1", t0), "dedup: first event processed");
    Check(!dedup.ShouldProcess("event-1", t0 + std::chrono::milliseconds(200)),
          "dedup: same payload within window suppressed");
    Check(dedup.ShouldProcess("event-2", t0 + std::chrono::milliseconds(300)),
          "dedup: different payload processed");
    Check(dedup.ShouldProcess("event-1", t0 + std::chrono::milliseconds(1200)),
          "dedup: same payload after window processed again");
    // 环形容量溢出后仍能正常工作，不会因旧条目堆积拒绝新事件。
    for (int i = 0; i < 40; ++i) {
        const std::string payload = "bulk-" + std::to_string(i);
        Check(dedup.ShouldProcess(payload, t0 + std::chrono::seconds(5)), "dedup: bulk unique processed");
    }
    dedup.Reset();
    Check(dedup.ShouldProcess("event-1", t0 + std::chrono::seconds(6)), "dedup: reset clears history");
}

// 发布出口替身：只统计 publish 调用次数与最后一次的 topic/长度。
// 用它就能证明“被拒绝的指令一次都没有到达 publish”，不必启动 MQTT。
struct CountingMqttClient {
    int publish_calls = 0;
    std::string last_topic;
    std::size_t last_bytes = 0;
    void publish(const std::string &topic, const std::string &payload) {
        ++publish_calls;
        last_topic = topic;
        last_bytes = payload.size();
    }
};

/**
 * @brief 验证唯一发布出口的门禁语义。
 * @note 三类断言：非法指令与类型不匹配时 publish_calls 必须保持不变；合法指令必须恰好发布一次、
 *       且 topic 原样透传；ValidateAndSerialize 的返回值可直接当“能否发布”的判据。
 */
void TestPublishCommandGate() {
    CountingMqttClient client;

    MapClickCmd invalid;
    invalid.set_robot_id(std::string(8, '\0'));
    Check(!RoboGo::io::PublishCommand(client, "MapClickCmd", invalid),
          "gate: invalid command rejected");
    CheckEq(client.publish_calls, 0, "gate: invalid command never reaches publish");

    MapClickCmd valid;
    valid.set_robot_id(std::string(7, '\0'));
    valid.set_map_x(1.0f);
    valid.set_map_y(2.0f);
    Check(RoboGo::io::PublishCommand(client, "MapClickCmd", valid),
          "gate: valid command accepted");
    CheckEq(client.publish_calls, 1, "gate: valid command published once");
    CheckStr(client.last_topic, "MapClickCmd", "gate: topic preserved");
    Check(client.last_bytes > 0, "gate: payload serialized");

    // topic/类型不一致同样不应发布。
    GameStatus wrong;
    Check(!RoboGo::io::PublishCommand(client, "DartCommand", wrong),
          "gate: type mismatch rejected");
    CheckEq(client.publish_calls, 1, "gate: mismatch does not publish");

    // ValidateAndSerialize：失败给错误，成功给非空负载。
    const auto bad = RoboGo::protocol::ValidateAndSerialize("MapClickCmd", invalid);
    Check(!bad.has_value(), "gate: ValidateAndSerialize rejects invalid");
    const auto good = RoboGo::protocol::ValidateAndSerialize("MapClickCmd", valid);
    Check(good.has_value() && !good->empty(), "gate: ValidateAndSerialize returns payload");
}

}  // namespace robo_test
