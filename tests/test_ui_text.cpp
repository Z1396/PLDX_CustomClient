// test_ui_text.cpp：载荷布局、发布节流、事件文案与整数解析的纯逻辑回归。
//
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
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
 * @brief 用例 1：逐字节锁死 CustomControl 的 13 字节私有载荷布局。
 * @note 契约：5 槽 uint16 小端 + 2 保留字节(0) + 1 调试计数；偏移由
 *       kCustomControl*Offset 常量给出，防止电控侧读错位。
 * @note 覆盖 BuildCustomControlPayload()：hp{1,258,400,65535,0} 的 8 个数据字节、
 *       两个保留字节与末字节计数器 0x7F，共 11 条断言。
 * @note 由 main() 第一个调用；CTest 的 robogo_unit 依据 main() 返回值判定成败。
 */
void TestPayloadLayout() {
    // 尺寸契约：5 槽 × uint16 + 2 保留字节 + 1 调试计数 = 13
    CheckEq(static_cast<long long>(kCustomControlPayloadSize), 13, "payload size is 13 bytes");
    CheckEq(static_cast<long long>(kCustomControlRobotCount), 5, "payload carries 5 health slots");

    const std::array<uint16_t, kCustomControlRobotCount> hp{1, 258, 400, 65535, 0};
    const auto data = BuildCustomControlPayload(hp, 0x7F);

    // 每个 uint16 都是小端：低字节在前
    CheckEq(data[0], 1, "slot0 low byte");
    CheckEq(data[1], 0, "slot0 high byte");
    CheckEq(data[2], 0x02, "slot1 low byte (258 = 0x0102)");
    CheckEq(data[3], 0x01, "slot1 high byte");
    CheckEq(data[4], 0x90, "slot2 low byte (400 = 0x0190)");
    CheckEq(data[5], 0x01, "slot2 high byte");
    CheckEq(data[6], 0xFF, "slot3 low byte (65535)");
    CheckEq(data[7], 0xFF, "slot3 high byte");
    CheckEq(data[8], 0, "slot4 low byte");
    CheckEq(data[9], 0, "slot4 high byte");

    // 2027 起两个保留字节固定为 0，偏移不变
    CheckEq(data[kCustomControlAirSupportCallOffset], 0, "reserved byte 0 is zero");
    CheckEq(data[kCustomControlCounterCooldownOffset], 0, "reserved byte 1 is zero");
    CheckEq(data[kCustomControlDebugCounterOffset], 0x7F, "debug counter at last byte");
}

/**
 * @brief 用例 2：验证 CustomControl 100ms 发布节流的四个边界。
 * @note 边界：从未发布(nullopt) / 99ms / 100ms / 150ms，期望依次为 发 / 不发 / 发 / 发。
 * @note 用 steady_clock::time_point{} + seconds(1000) 构造固定时刻，不读真实时钟，
 *       因此结果与机器负载、运行时长无关，测试完全确定。
 * @note 被测函数 IsCustomControlPublishDue()，对应客户端 10Hz 的上报节流。
 */
void TestPublishThrottle() {
    using namespace std::chrono;
    const steady_clock::time_point t0 = steady_clock::time_point{} + seconds(1000);

    Check(IsCustomControlPublishDue(std::nullopt, t0), "never published -> due");
    Check(!IsCustomControlPublishDue(t0, t0 + milliseconds(99)), "99ms -> not due");
    Check(IsCustomControlPublishDue(t0, t0 + milliseconds(100)), "100ms -> due");
    Check(IsCustomControlPublishDue(t0, t0 + milliseconds(150)), "150ms -> due");
}

/**
 * @brief 用例 3：校验 Event → 中文文案的映射与未知事件兜底。
 * @note 覆盖 event_id 1(击杀) / 2(前哨站摧毁，红蓝两分支) / 5(阵地控制) /
 *       9(飞镖命中) / 15(装配成功与战亡两种参数)。
 * @note 关键兜底：未识别 ID 必须输出「未知事件: ID=99, 参数=xyz」，保留原始
 *       ID 与参数，否则赛场新增事件时无法事后补全处理。
 * @note 被测函数 RoboGo::mqtt::FormatEventText()，顶部提示与系统日志都依赖它的文案。
 */
void TestEventText() {
    Event event;

    event.set_event_id(1);
    // 协议原文举例：「1,101 表示蓝方英雄击毁红方英雄」——参数 1 是被击杀者，参数 2 是击杀者。
    event.set_param("1,101");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "蓝1 × 红1", "event 1 kill text");

    event.set_event_id(2);
    event.set_param("11");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红前哨被摧毁", "event 2 red outpost");

    event.set_event_id(2);
    event.set_param("111");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "蓝前哨被摧毁", "event 2 blue outpost");

    event.set_event_id(5);
    event.set_param("4");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红前哨: 蓝完全", "event 5 control state");

    event.set_event_id(9);
    event.set_param("1,2");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红飞镖命中基地固定", "event 9 dart hit");

    event.set_event_id(15);
    event.set_param("0");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "装配: 成功", "event 15 assembly ok");

    event.set_event_id(15);
    event.set_param("4");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "装配: 重装战亡", "event 15 assembly aborted");

    // 事件日志级别：摧毁/飞镖/基地攻击/重装战亡红色，控制权/装配/护甲琥珀色，击杀普通。
    Check(RoboGo::mqtt::EventLogLevel(2) == 2, "event 2 log level error");
    Check(RoboGo::mqtt::EventLogLevel(13) == 1, "event 13 log level warning");
    Check(RoboGo::mqtt::EventLogLevel(1) == 0, "event 1 log level info");

    // 未识别的事件必须带上原始 ID 与参数，否则现场无法补全处理
    event.set_event_id(99);
    event.set_param("xyz");
    CheckStr(RoboGo::mqtt::FormatEventText(event), "未知事件: ID=99, 参数=xyz", "unknown event keeps raw payload");
}

/**
 * @brief 用例 4：校验顶部提示 PushEventToast() 的事件定级与过滤。
 * @note 断言：level 2(危急) 入队且 level 保持 2；level 1(普通) 入队后 level 为 0；
 *       level 3(纯日志) 不入队，event_toasts.size() 保持 2。
 * @note 直接构造 State{} 调用被测函数，不经过 MQTT 与协程，属于纯逻辑单测。
 */
void TestToastLevels() {
    State state{};
    // 危急，应入队
    RoboGo::mqtt::PushEventToast(state, 2, "outpost destroyed");
    CheckEq(static_cast<long long>(state.event_toasts.size()), 1, "critical event pushes a toast");
    CheckEq(state.event_toasts.back().level, 2, "critical event level is 2");

    // 普通，应入队
    RoboGo::mqtt::PushEventToast(state, 1, "kill");
    CheckEq(static_cast<long long>(state.event_toasts.size()), 2, "normal event pushes a toast");
    CheckEq(state.event_toasts.back().level, 0, "normal event level is 0");

    // 纯日志事件，不应入队
    RoboGo::mqtt::PushEventToast(state, 3, "rune activated");
    CheckEq(static_cast<long long>(state.event_toasts.size()), 2, "log-only event does not push a toast");
}

/**
 * @brief 用例 7：校验 ParseInteger 的四类失败原因与正常值边界。
 * @note 正常值：3334 / 65535 / -1；失败原因必须可区分为 Empty、
 *       InvalidCharacter（含前导空格 " 12"）、OutOfRange、TrailingCharacters。
 * @note 带符号与无符号差异：uint32 收到 "-1" 判 OutOfRange；uint16 的 70000 判 OutOfRange。
 * @note 这是 C++23 std::expected 落地后的契约测试；ToString() 需保证错误原因可打印。
 */
void TestIntegerParsing() {
    using RoboGo::app::IntegerParseError;
    using RoboGo::app::ParseInteger;

    const auto ok = ParseInteger<int>("3334");
    Check(ok.has_value(), "parse 3334 succeeds");
    CheckEq(ok.value_or(-1), 3334, "parse 3334 value");
    CheckEq(ParseInteger<int>("65535").value_or(-1), 65535, "parse 65535");
    CheckEq(ParseInteger<int>("-1").value_or(0), -1, "parse negative");

    Check(!ParseInteger<int>("").has_value(), "empty string fails");
    CheckEq(static_cast<int>(ParseInteger<int>("").error()),
            static_cast<int>(IntegerParseError::Empty), "empty -> Empty");
    CheckEq(static_cast<int>(ParseInteger<int>("abc").error()),
            static_cast<int>(IntegerParseError::InvalidCharacter), "abc -> InvalidCharacter");
    CheckEq(static_cast<int>(ParseInteger<int>(" 12").error()),
            static_cast<int>(IntegerParseError::InvalidCharacter), "leading space -> InvalidCharacter");
    CheckEq(static_cast<int>(ParseInteger<int>("99999999999999999999999").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "huge number -> OutOfRange");
    CheckEq(static_cast<int>(ParseInteger<int>("12abc").error()),
            static_cast<int>(IntegerParseError::TrailingCharacters), "12abc -> TrailingCharacters");
    CheckEq(static_cast<int>(ParseInteger<uint32_t>("-1").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "negative for unsigned -> OutOfRange");
    CheckEq(static_cast<int>(ParseInteger<uint16_t>("70000").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "70000 for uint16 -> OutOfRange");

    Check(std::string(RoboGo::app::ToString(IntegerParseError::Empty)).size() > 0,
          "error reason is printable");
}

}  // namespace robo_test
