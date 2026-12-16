// test_ui_text.cpp：载荷布局、事件文案与整数解析的纯逻辑回归。
//
// 测试策略：直接构造协议结构和固定时间点，不连接 MQTT、不启动 UI 事件循环；
// 用逐字节断言锁死私有载荷，用精确中文文案和错误枚举
// 验证映射及非法输入。所有用例由 test_main.cpp 顺序调度。
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
#include <cstdio>   // 本文件未直接打印，保留既有标准头与 include 顺序。
#include <string>   // 事件参数、错误文案和字符串转换。
#include <array>    // 五槽生命值数组。
#include <cstdint>  // uint16_t、uint32_t 等固定宽度类型。
#include <span>     // 部分共用接口需要的字节视图类型。

#include "app/number_parser.hpp"    // 被测整数解析及错误原因。
#include "app/robot_registry.hpp"   // 与其他 UI 用例共用的 robot_id 映射。
#include "app/team_util.hpp"        // 阵营判断接口。
#include "custom_control_payload.hpp"  // 被测 CustomControl 私有载荷构造。
#include "io/controller_input.hpp"  // 手柄输入类型，保持测试 TU 的既有依赖集合。
#include "io/referee_frame.hpp"     // 裁判帧接口。
#include "mqtt/event_formatter.hpp" // 被测事件文案、日志级别和 toast 入队。
#include "mqtt/event_dedup.hpp"     // 事件去重类型。
#include "io/reconnect_backoff.hpp" // 重连退避接口。
#include "protocol/message_metadata.hpp"  // 消息元数据。
#include "protocol/outgoing_validator.hpp"  // 下行校验。
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"    // 发布门禁接口。
#include "protocol/radar_wire.hpp"  // 雷达线格式。

#include "test_support.hpp"  // Check/CheckEq/CheckStr 与跨 TU 计数。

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
    CheckEq(static_cast<long long>(kCustomControlPayloadSize), 13, "payload size is 13 bytes");  // 总长度必须为 13。
    CheckEq(static_cast<long long>(kCustomControlRobotCount), 5, "payload carries 5 health slots");  // 载荷固定包含 5 个槽位。

    const std::array<uint16_t, kCustomControlRobotCount> hp{1, 258, 400, 65535, 0};  // 覆盖 1、多字节、400、65535 和 0。
    const auto data = BuildCustomControlPayload(hp, 0x7F);  // 构造调试计数为 0x7F 的完整载荷。

    // 每个 uint16 都是小端：低字节在前
    CheckEq(data[0], 1, "slot0 low byte");    // 1 的低字节为 1。
    CheckEq(data[1], 0, "slot0 high byte");   // 1 的高字节为 0。
    CheckEq(data[2], 0x02, "slot1 low byte (258 = 0x0102)");  // 258 低字节为 0x02。
    CheckEq(data[3], 0x01, "slot1 high byte");  // 258 高字节为 0x01。
    CheckEq(data[4], 0x90, "slot2 low byte (400 = 0x0190)");  // 400 低字节为 0x90。
    CheckEq(data[5], 0x01, "slot2 high byte");  // 400 高字节为 0x01。
    CheckEq(data[6], 0xFF, "slot3 low byte (65535)");  // 65535 低字节为 FF。
    CheckEq(data[7], 0xFF, "slot3 high byte");  // 65535 高字节为 FF。
    CheckEq(data[8], 0, "slot4 low byte");    // 0 的低字节为 0。
    CheckEq(data[9], 0, "slot4 high byte");   // 0 的高字节为 0。

    // 2027 起两个保留字节固定为 0，偏移不变
    CheckEq(data[kCustomControlAirSupportCallOffset], 0, "reserved byte 0 is zero");  // 空中支援调用保留位必须清零。
    CheckEq(data[kCustomControlCounterCooldownOffset], 0, "reserved byte 1 is zero");  // 冷却计数保留位必须清零。
    CheckEq(data[kCustomControlDebugCounterOffset], 0x7F, "debug counter at last byte");  // 调试计数必须位于最后一字节。
}

/**
/**
 * @brief 用例 2：校验 Event → 中文文案的映射与未知事件兜底。
 * @note 覆盖 event_id 1(击杀) / 2(前哨站摧毁，红蓝两分支) / 5(阵地控制) /
 *       9(飞镖命中) / 15(装配成功与战亡两种参数)。
 * @note 关键兜底：未识别 ID 必须输出「未知事件: ID=99, 参数=xyz」，保留原始
 *       ID 与参数，否则赛场新增事件时无法事后补全处理。
 * @note 被测函数 RoboGo::mqtt::FormatEventText()，顶部提示与系统日志都依赖它的文案。
 */
void TestEventText() {
    Event event;  // 复用 protobuf 事件对象，逐个修改 id 和参数。

    event.set_event_id(1);  // 击杀事件。
    // 协议原文举例：「1,101 表示蓝方重装击毁红方重装」——参数 1 是被击杀者，参数 2 是击杀者。
    event.set_param("1,101");  // 受害者红 1，击杀者蓝 101。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "蓝1 × 红1", "event 1 kill text");  // 文案顺序和阵营名称必须准确。

    event.set_event_id(2);  // 前哨站摧毁事件。
    event.set_param("11");  // 红方前哨 id。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红前哨被摧毁", "event 2 red outpost");  // 红方分支。

    event.set_event_id(2);   // 同一事件类型。
    event.set_param("111");  // 蓝方前哨 id。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "蓝前哨被摧毁", "event 2 blue outpost");  // 蓝方分支。

    event.set_event_id(5);  // 阵地控制事件。
    event.set_param("4");   // 红方前哨被蓝方完全控制。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红前哨: 蓝完全", "event 5 control state");  // 控制点和状态文案。

    event.set_event_id(9);    // 飞镖命中事件。
    event.set_param("1,2");  // 目标与命中部位参数。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "红飞镖命中基地固定", "event 9 dart hit");  // 映射到基地固定目标。

    event.set_event_id(15);  // 装配状态事件。
    event.set_param("0");    // 参数 0 表示成功。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "装配: 成功", "event 15 assembly ok");  // 成功分支。

    event.set_event_id(15);  // 同一装配事件。
    event.set_param("4");    // 参数 4 表示重装战亡。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "装配: 重装战亡", "event 15 assembly aborted");  // 战亡分支。

    // 事件日志级别：摧毁/飞镖/基地攻击/重装战亡红色，控制权/装配/护甲琥珀色，击杀普通。
    Check(RoboGo::mqtt::EventLogLevel(2) == 2, "event 2 log level error");  // 前哨摧毁为级别 2。
    Check(RoboGo::mqtt::EventLogLevel(13) == 1, "event 13 log level warning");  // 事件 13 为警告级别 1。
    Check(RoboGo::mqtt::EventLogLevel(1) == 0, "event 1 log level info");  // 击杀为普通信息级别 0。

    // 未识别的事件必须带上原始 ID 与参数，否则现场无法补全处理
    event.set_event_id(99);   // 未定义事件 id。
    event.set_param("xyz");  // 非数字原始参数，也必须原样保留。
    CheckStr(RoboGo::mqtt::FormatEventText(event), "未知事件: ID=99, 参数=xyz", "unknown event keeps raw payload");  // 未知事件兜底格式。
}

/**
 * @brief 用例 4：校验顶部提示 PushEventToast() 的事件定级与过滤。
 * @note 断言：level 2(危急) 入队且 level 保持 2；level 1(普通) 入队后 level 为 0；
 *       level 3(纯日志) 不入队，event_toasts.size() 保持 2。
 * @note 直接构造 State{} 调用被测函数，不经过 MQTT 与协程，属于纯逻辑单测。
 */
void TestToastLevels() {
    State state{};  // 默认 UI 状态，toast 队列为空。
    // 危急，应入队
    RoboGo::mqtt::PushEventToast(state, 2, "outpost destroyed");  // 输入级别 2 和文案。
    CheckEq(static_cast<long long>(state.event_toasts.size()), 1, "critical event pushes a toast");  // 危急事件使队列变为 1。
    CheckEq(state.event_toasts.back().level, 2, "critical event level is 2");  // 危急级别不被降级。

    // 普通，应入队
    RoboGo::mqtt::PushEventToast(state, 1, "kill");  // 输入普通事件级别 1。
    CheckEq(static_cast<long long>(state.event_toasts.size()), 2, "normal event pushes a toast");  // 普通事件也入队。
    CheckEq(state.event_toasts.back().level, 0, "normal event level is 0");  // UI 展示时映射为级别 0。

    // 纯日志事件，不应入队
    RoboGo::mqtt::PushEventToast(state, 3, "rune activated");  // 级别 3 仅记录日志。
    CheckEq(static_cast<long long>(state.event_toasts.size()), 2, "log-only event does not push a toast");  // 队列长度保持 2。
}

/**
 * @brief 用例 7：校验 ParseInteger 的四类失败原因与正常值边界。
 * @note 正常值：3334 / 65535 / -1；失败原因必须可区分为 Empty、
 *       InvalidCharacter（含前导空格 " 12"）、OutOfRange、TrailingCharacters。
 * @note 带符号与无符号差异：uint32 收到 "-1" 判 OutOfRange；uint16 的 70000 判 OutOfRange。
 * @note 这是 C++23 std::expected 落地后的契约测试；ToString() 需保证错误原因可打印。
 */
void TestIntegerParsing() {
    using RoboGo::app::IntegerParseError;  // 错误分类枚举。
    using RoboGo::app::ParseInteger;       // 被测模板解析函数。

    const auto ok = ParseInteger<int>("3334");  // 普通正整数。
    Check(ok.has_value(), "parse 3334 succeeds");  // 应返回值而非错误。
    CheckEq(ok.value_or(-1), 3334, "parse 3334 value");  // 解析数值正确。
    CheckEq(ParseInteger<int>("65535").value_or(-1), 65535, "parse 65535");  // int 可容纳 65535。
    CheckEq(ParseInteger<int>("-1").value_or(0), -1, "parse negative");  // 有符号类型必须接受负数。

    Check(!ParseInteger<int>("").has_value(), "empty string fails");  // 空串必须失败。
    // 校验空串错误归类为 Empty。
    CheckEq(static_cast<int>(ParseInteger<int>("").error()),
            static_cast<int>(IntegerParseError::Empty), "empty -> Empty");  // 空串归类为 Empty。
    // 校验非数字字符归类为 InvalidCharacter。
    CheckEq(static_cast<int>(ParseInteger<int>("abc").error()),
            static_cast<int>(IntegerParseError::InvalidCharacter), "abc -> InvalidCharacter");  // 非数字字符归类为 InvalidCharacter。
    // 校验前导空格归类为 InvalidCharacter。
    CheckEq(static_cast<int>(ParseInteger<int>(" 12").error()),
            static_cast<int>(IntegerParseError::InvalidCharacter), "leading space -> InvalidCharacter");  // 不允许隐式跳过前导空白。
    // 校验超出 int 范围归类为 OutOfRange。
    CheckEq(static_cast<int>(ParseInteger<int>("99999999999999999999999").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "huge number -> OutOfRange");  // 超出 int 范围归类为 OutOfRange。
    // 校验尾随字符归类为 TrailingCharacters。
    CheckEq(static_cast<int>(ParseInteger<int>("12abc").error()),
            static_cast<int>(IntegerParseError::TrailingCharacters), "12abc -> TrailingCharacters");  // 数字后的字母属于尾随字符。
    // 校验无符号类型收到负值归类为 OutOfRange。
    CheckEq(static_cast<int>(ParseInteger<uint32_t>("-1").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "negative for unsigned -> OutOfRange");  // 无符号类型拒绝负值。
    // 校验 uint16 超上限归类为 OutOfRange。
    CheckEq(static_cast<int>(ParseInteger<uint16_t>("70000").error()),
            static_cast<int>(IntegerParseError::OutOfRange), "70000 for uint16 -> OutOfRange");  // 超过 65535 必须报范围错误。

    // 校验错误枚举能转为非空可读文本。
    Check(std::string(RoboGo::app::ToString(IntegerParseError::Empty)).size() > 0,
          "error reason is printable");  // 错误枚举必须能转成非空可读文本。
}

}  // namespace robo_test
