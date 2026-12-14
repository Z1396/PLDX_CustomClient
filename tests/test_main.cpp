// 不引入第三方测试框架，用三个手写断言函数累计 checks/failed，
// 失败打印明细并以非零码退出，供 CTest 判定。
// 覆盖范围刻意只挑「改错了不报错、只会静默出错」的纯逻辑：
// 1) CustomControl 的 13 字节布局 —— 与电控的私有约定，偏移错了下位机直接读错位；
// 2) 发布节流边界 —— 100ms 周期，早了刷包、晚了掉帧；
// 3) Event → 中文文案 —— 协议码与文案错位，现场看到的就是错误战况；
// 4) 顶部提示定级 —— 危急事件漏提示比误提示更危险；
// 5) robot_id → 阵营/兵种名 —— 敌我判定错一次就是战术事故；
// 6) 无异常整数解析 —— 空串/非法字符/溢出/尾随字符四类失败原因必须可区分；
// 7) 指挥手登录槽位 = 6 —— 登错照样能连上服务器，但机库永远收不到 CustomControl，
//    现场只表现为"舱门打不开"，是最典型的静默失败。
// 设计要点：所有被测函数都不依赖 GUI、网络或硬件，纯函数可直接链接进测试可执行；
// 断言失败不中断，跑完全部用例后统一汇报，便于一次看到所有回归。
// 依赖：custom_control_payload.hpp、mqtt/event_formatter.hpp、app/number_parser.hpp、
// app/robot_registry.hpp、app/team_util.hpp。
// 注意：新增纯逻辑回归时直接加 Test*() 并在 main() 里调用即可，不需要改 CMakeLists。
// 轻量单元测试：不引入第三方框架，失败即打印并以非零码退出（供 CTest 判定）。
// 覆盖范围刻意只挑「改错了不会报错、只会静默出错」的纯逻辑：
// 1) CustomControl 的 13 字节布局 —— 这是与机器人电控的私有约定，偏移错了下位机直接读错位；
// 2) 发布节流边界 —— 100ms 周期，早了会刷包、晚了会掉帧；
// 3) Event → 中文文案 —— 协议码与文案的映射一旦错位，现场看到的就是错误战况；
// 4) robot_id → 阵营/兵种名 —— 敌我判定错一次就是战术事故。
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
namespace {

// 全局计数：断言总数与失败数。单线程执行，无需原子量。
int g_failed = 0;
int g_checks = 0;

/**
 * @brief 布尔断言。
 * @note 思路：无论成功与否都累加 g_checks，失败时打印 FAIL 与用例名并累加 g_failed，不中断后续用例，便于一次跑完看到所有回归。
 */
void Check(bool ok, const char *what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL  %s\n", what);
    }
}

/**
 * @brief 整数断言，失败时同时打印期望值与实际值。
 * @note 参数：统一收窄成 long long，避免 uint16/int/uint64 混用时的重载歧义。
 */
void CheckEq(long long actual, long long expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);
    }
}

/**
 * @brief 字符串断言，失败时分两行打印期望与实际（便于看中文文案差异）。
 */
void CheckStr(const std::string &actual, const std::string &expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s\n        expected: %s\n        actual  : %s\n", what, expected.c_str(), actual.c_str());
    }
}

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
 * @brief 用例 5：校验 robot_id → 中文兵种名与红蓝阵营判定。
 * @note 覆盖红方 1/3、蓝方 107、建筑 11/112、非法串 "abc" 与空串；
 *       边界规则为 id < 100 判红、>= 100 判蓝（用例含 99 红 / 100 蓝）。
 * @note 被测函数 GetRobotName() 与 IsRedRobotId()；UI 顶部胶囊与日志文案都走它们。
 */
void TestRobotIdMapping() {
    using RoboGo::app::robot_registry::GetRobotName;

    CheckStr(GetRobotName("1"), "红1", "id 1");
    CheckStr(GetRobotName("3"), "红3", "id 3");
    CheckStr(GetRobotName("107"), "蓝7", "id 107");
    CheckStr(GetRobotName("11"), "红前哨", "id 11");
    CheckStr(GetRobotName("110"), "蓝基地", "id 110");
    CheckStr(GetRobotName("abc"), "未知机器人", "non-numeric id");
    CheckStr(GetRobotName(""), "未知机器人", "empty id");

    Check(RoboGo::app::team_util::IsRedRobotId(1), "id 1 is red");
    Check(RoboGo::app::team_util::IsRedRobotId(99), "id 99 is red");
    Check(!RoboGo::app::team_util::IsRedRobotId(100), "id 100 is blue");
    Check(!RoboGo::app::team_util::IsRedRobotId(107), "id 107 is blue");
}

/**
 * @brief 用例 6：锁定「指挥手登哪个槽位」这条规则约定。
 * @note 2027 规则：机库/空中系统的 CustomControl(0x0311) 只认 clientID = 6；飞镖与哨兵的指令
 *       消息体里没有目标字段，服务器按消息类型路由，所以登 6 也能发。因此指挥手槽位必须是 6/106。
 * @note 这个值改错的后果是静默的：登录照样成功、MQTT 照样连上，但机库永远收不到自定义控制包，
 *       现场只会表现为"舱门打不开"，极难定位。所以用测试把它钉住。
 * @note 反向断言：指挥手槽位不能是 8 —— 2027 飞镖发射架没有图传发送端，登 8 收不到 0x0311 回传。
 */
void TestCommanderLoginSlot() {
    using RoboGo::app::robot_registry::kLoginRobotIds;

    CheckEq(kLoginRobotIds[0][3], 6, "red commander slot is 6");
    CheckEq(kLoginRobotIds[1][3], 106, "blue commander slot is 106");

    // 其余三个槽位是常规兵种，不应被这条规则牵动。
    CheckEq(kLoginRobotIds[0][0], 1, "red slot 0 still heavy");
    CheckEq(kLoginRobotIds[0][1], 3, "red slot 1 still infantry 3");
    CheckEq(kLoginRobotIds[0][2], 4, "red slot 2 still infantry 4");
    CheckEq(kLoginRobotIds[1][0], 101, "blue slot 0 still heavy");
    CheckEq(kLoginRobotIds[1][1], 103, "blue slot 1 still infantry 3");
    CheckEq(kLoginRobotIds[1][2], 104, "blue slot 2 still infantry 4");

    // 蓝队 = 红队 +100，这条不变量对四个槽位同时成立。
    for (int slot = 0; slot < 4; ++slot) {
        CheckEq(kLoginRobotIds[1][slot], kLoginRobotIds[0][slot] + 100,
                "blue id == red id + 100");
    }

    // 兵种编号必须能落回「空中系统」，否则说明表里的数字和展示名已经脱节。
    // 注意 kRobotTypes 的下标是「兵种编号 - 1」（见 robot_registry.cpp 的 num - 1），
    // 所以这里直接走对外契约 GetRobotName()，比按下标去猜更可靠。
    CheckStr(RoboGo::app::robot_registry::GetRobotName("6"), "红6", "6 is aerial system");
    CheckStr(RoboGo::app::robot_registry::GetRobotName("106"), "蓝6", "106 is aerial system");
    Check(kLoginRobotIds[0][3] != 8 && kLoginRobotIds[1][3] != 108,
          "commander must not log in as dart (8 routes CustomControl to dart, not hangar)");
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

/**
 * @brief 用例 8：裁判系统串口帧的 CRC 与增量解析。
 * @note 契约：帧格式 SOF(0xA5)+len(2)+seq+CRC8+cmd_id(2)+data+CRC16。
 *       这里用一份「逐位计算」的参考实现去校验查表实现，避免查表本身写错却自洽；
 *       再覆盖半包、噪声前缀、坏帧后重同步三种现场最常见的异常。
 */
void TestRefereeFrame() {
    using namespace RoboGo::io::referee;

    // CRC8 参考实现（逐位，与查表实现相互独立）
    const auto crc8_ref = [](const std::uint8_t *data, std::size_t len, std::uint8_t crc) {
        while (len-- > 0) {
            crc ^= *data++;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 0x80u) != 0
                              ? static_cast<std::uint8_t>((crc << 1) ^ 0x31u)
                              : static_cast<std::uint8_t>(crc << 1);
            }
        }
        return crc;
    };
    // CRC16 参考实现（逐位）
    const auto crc16_ref = [](const std::uint8_t *data, std::size_t len, std::uint16_t crc) {
        while (len-- > 0) {
            crc ^= static_cast<std::uint16_t>(static_cast<std::uint16_t>(*data++) << 8);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 0x8000u) != 0
                              ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021u)
                              : static_cast<std::uint16_t>(crc << 1);
            }
        }
        return crc;
    };

    // 全量单字节：查表必须与逐位一致
    for (int value = 0; value < 256; ++value) {
        const std::uint8_t byte = static_cast<std::uint8_t>(value);
        CheckEq(Crc8(&byte, 1), crc8_ref(&byte, 1, 0xFF), "crc8 table == bitwise");
    }
    // 全量单字节：CRC16 同样比对
    for (int value = 0; value < 256; ++value) {
        const std::uint8_t byte = static_cast<std::uint8_t>(value);
        CheckEq(Crc16(&byte, 1), crc16_ref(&byte, 1, 0xFFFF), "crc16 table == bitwise");
    }

    // 模拟 0x0302 的 30 字节数据段
    std::array<std::uint8_t, 30> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) {
        // 用递增序列，便于发现偏移错误
        payload[i] = static_cast<std::uint8_t>(i + 1);
    }
    // 封一帧
    const auto bytes = BuildFrame(0x0302, 7, payload);
    CheckEq(bytes.size(), static_cast<long long>(kOverhead + payload.size()), "frame size = 9 + payload");
    CheckEq(bytes[0], kSof, "frame starts with SOF");
    CheckEq(bytes[1], payload.size(), "length low byte");
    CheckEq(bytes[2], 0, "length high byte");
    CheckEq(bytes[3], 7, "seq");
    CheckEq(bytes[4], crc8_ref(bytes.data() + 1, 3, 0xFF), "header crc8 matches reference");

    FrameParser parser;
    // 整帧喂入
    parser.Push(std::span<const std::uint8_t>(bytes.data(), bytes.size()));
    Frame frame;
    Check(parser.Pop(frame), "whole frame parsed");
    CheckEq(frame.cmd_id, 0x0302, "cmd id");
    CheckEq(frame.seq, 7, "seq parsed");
    CheckEq(frame.data.size(), payload.size(), "payload size");
    CheckEq(frame.data[0], payload[0], "payload[0]");
    CheckEq(frame.data[29], payload[29], "payload[29]");
    Check(!parser.Pop(frame), "no extra frame");

    // 逐字节喂入：模拟串口半包
    FrameParser chunked;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        chunked.Push(std::span<const std::uint8_t>(&bytes[i], 1));
    }
    Check(chunked.Pop(frame), "frame parsed from 1-byte chunks");
    CheckEq(frame.cmd_id, 0x0302, "chunked cmd id");

    // 噪声 + 坏帧 + 好帧：必须能自己恢复
    FrameParser resync;
    const std::array<std::uint8_t, 3> noise{0x00, 0x11, 0x22};
    resync.Push(std::span<const std::uint8_t>(noise.data(), noise.size()));
    auto broken = bytes;
    // 破坏 CRC16
    broken.back() ^= 0xFFu;
    resync.Push(std::span<const std::uint8_t>(broken.data(), broken.size()));
    Check(!resync.Pop(frame), "broken frame rejected");
    Check(resync.CrcErrors() >= 1, "crc error counted");
    resync.Push(std::span<const std::uint8_t>(bytes.data(), bytes.size()));
    Check(resync.Pop(frame), "resync after broken frame");
    CheckEq(frame.cmd_id, 0x0302, "resync cmd id");
}

/**
 * @brief 用例 9：外接手柄的载荷解码与按键映射。
 * @note 契约：默认布局 0..1 横轴、2..3 纵轴、6..7 按键位图，均为小端；
 *       位 0/1 映射鼠标左右键、位 2 映射 Shift、位 8 映射 W。
 *       布局若与固件不一致，改 io/controller_input.hpp 的偏移表，本用例同步改。
 */
void TestControllerInput() {
    using namespace RoboGo::io::controller;

    // 30 字节默认布局
    std::array<std::uint8_t, 30> payload{};
    // axis_x = 1000
    payload[0] = 0xE8;
    payload[1] = 0x03;
    // axis_y = -1000 (0xFC18)
    payload[2] = 0x18;
    payload[3] = 0xFC;
    // buttons = bit0 | bit1
    payload[6] = 0x03;
    payload[7] = 0x00;

    const auto state = DecodeDefaultLayout(std::span<const std::uint8_t>(payload.data(), payload.size()));
    Check(state.valid, "decode: valid");
    CheckEq(state.axis_x, 1000, "decode: axis_x");
    CheckEq(state.axis_y, -1000, "decode: axis_y");
    CheckEq(state.buttons, 3, "decode: buttons");

    const auto mapped = MapButtons(state.buttons);
    CheckEq(mapped.mouse_buttons, 0x3u, "map: bit0/bit1 -> mouse left/right");
    CheckEq(mapped.keyboard_bits, 0u, "map: no keyboard bits");

    CheckEq(MapButtons(static_cast<std::uint16_t>(1u << 2)).keyboard_bits, 1u << 4, "map: bit2 -> Shift");
    CheckEq(MapButtons(static_cast<std::uint16_t>(1u << 8)).keyboard_bits, 1u << 0, "map: bit8 -> W");

    // 长度不足：必须拒绝，不能越界读
    std::array<std::uint8_t, 4> too_short{};
    Check(!DecodeDefaultLayout(std::span<const std::uint8_t>(too_short.data(), too_short.size())).valid,
          "decode: short payload rejected");

    Check(AxisToVelocity(0) == 0.0f, "axis: 0 -> 0");
    Check(AxisToVelocity(kDefaultAxisDeadzone) == 0.0f, "axis: at deadzone -> 0");
    Check(AxisToVelocity(-1000) < 0.0f, "axis: full left -> negative");
    Check(AxisToVelocity(1000) > 0.0f, "axis: full right -> positive");
    Check(AxisToVelocity(2000) == AxisToVelocity(1000), "axis: overshoot clamped");
}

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

/**
 * @brief 用例：F05 雷达 nested/flat 双线上格式。
 * @note 契约：同一组 8 目标分别走 nested protobuf 与 flat packed uint32，还原后逐字段一致；
 *       flat 载荷字段号必须为 1，值个数必须是 3 的倍数且最多 8 目标，异常输入必须被拒绝。
 * @note 默认配置为 nested；flat 只能显式启用。
 */
void TestRadarWireFormats() {
    using namespace RoboGo::protocol;

    RadarWireFormat parsed_format = RadarWireFormat::Nested;
    Check(ParseRadarWireFormat("nested", parsed_format) && parsed_format == RadarWireFormat::Nested,
          "radar format: parse nested");
    Check(ParseRadarWireFormat("FLAT", parsed_format) && parsed_format == RadarWireFormat::Flat,
          "radar format: parse flat case-insensitive");
    Check(!ParseRadarWireFormat("bogus", parsed_format), "radar format: reject unknown text");

    SetRadarWireFormat(RadarWireFormat::Nested);
    Check(GetRadarWireFormat() == RadarWireFormat::Nested, "radar format: default nested");

    RadarInfoToClient original;
    for (int index = 0; index < 8; ++index) {
        RadarSingleRobotInfo *robot = original.add_robots_info();
        robot->set_target_pos_x(static_cast<std::uint32_t>(1000 + index * 37));
        robot->set_target_pos_y(static_cast<std::uint32_t>(2000 + index * 53));
        robot->set_is_high_light(static_cast<std::uint32_t>(index % 3));
    }

    const auto same_targets = [](const RadarInfoToClient &lhs, const RadarInfoToClient &rhs) {
        if (lhs.robots_info_size() != rhs.robots_info_size()) return false;
        for (int index = 0; index < lhs.robots_info_size(); ++index) {
            const RadarSingleRobotInfo &left = lhs.robots_info(index);
            const RadarSingleRobotInfo &right = rhs.robots_info(index);
            if (left.target_pos_x() != right.target_pos_x() ||
                left.target_pos_y() != right.target_pos_y() ||
                left.is_high_light() != right.is_high_light()) {
                return false;
            }
        }
        return true;
    };

    std::string nested_payload;
    Check(original.SerializeToString(&nested_payload), "radar nested: serialize");
    RadarInfoToClient nested_decoded;
    Check(nested_decoded.ParseFromString(nested_payload), "radar nested: parse");
    Check(same_targets(original, nested_decoded), "radar nested: round trip identical");

    const auto flat_payload = EncodeFlatRadarPayload(original);
    Check(flat_payload.has_value(), "radar flat: encode succeeds");
    Check(flat_payload.has_value() && !flat_payload->empty() &&
              static_cast<std::uint8_t>((*flat_payload)[0]) == 0x0Au,
          "radar flat: field 1 packed tag");

    RadarInfoToClient flat_decoded;
    const auto flat_decode_result = DecodeFlatRadarPayload(
        flat_payload.has_value() ? *flat_payload : std::string{}, flat_decoded);
    Check(flat_decode_result.has_value(), "radar flat: decode succeeds");
    Check(same_targets(original, flat_decoded), "radar flat: round trip identical to nested");

    // 非 packed varint 兼容路径：字段 1 wire type 0，逐值重复 24 次。
    std::string unpacked;
    for (std::uint32_t value = 1; value <= 24; ++value) {
        // field 1, wire type 0
        unpacked.push_back(0x08);
        unpacked.push_back(static_cast<char>(value));
    }
    RadarInfoToClient unpacked_decoded;
    Check(DecodeFlatRadarPayload(unpacked, unpacked_decoded).has_value(),
          "radar flat: unpacked varint accepted");
    CheckEq(unpacked_decoded.robots_info_size(), 8, "radar flat: unpacked yields 8 targets");

    // 22 个值：不是 3 的倍数，必须拒绝。
    std::string twenty_two_values;
    for (int index = 0; index < 22; ++index) {
        twenty_two_values.push_back(static_cast<char>(index + 1));
    }
    std::string bad_multiple;
    bad_multiple.push_back(0x0A);
    bad_multiple.push_back(static_cast<char>(twenty_two_values.size()));
    bad_multiple.append(twenty_two_values);
    RadarInfoToClient scratch;
    Check(!DecodeFlatRadarPayload(bad_multiple, scratch).has_value(),
          "radar flat: value count not multiple of 3 rejected");

    // 27 个值：超过 8 目标上限，必须拒绝。
    std::string twenty_seven_values;
    for (int index = 0; index < 27; ++index) {
        twenty_seven_values.push_back(static_cast<char>(index + 1));
    }
    std::string too_many;
    too_many.push_back(0x0A);
    too_many.push_back(static_cast<char>(twenty_seven_values.size()));
    too_many.append(twenty_seven_values);
    Check(!DecodeFlatRadarPayload(too_many, scratch).has_value(),
          "radar flat: more than 8 targets rejected");

    // 字段号 2：必须拒绝。
    std::string wrong_field;
    // field 2, wire type 2
    wrong_field.push_back(0x12);
    wrong_field.push_back(0x00);
    Check(!DecodeFlatRadarPayload(wrong_field, scratch).has_value(),
          "radar flat: field number other than 1 rejected");

    // wire type 5（fixed32）：不支持。
    std::string wrong_wire;
    // field 1, wire type 5
    wrong_wire.push_back(0x0D);
    Check(!DecodeFlatRadarPayload(wrong_wire, scratch).has_value(),
          "radar flat: unsupported wire type rejected");

    // packed 内截断 varint。
    std::string truncated;
    truncated.push_back(0x0A);
    truncated.push_back(0x01);
    truncated.push_back(static_cast<char>(0x80));
    Check(!DecodeFlatRadarPayload(truncated, scratch).has_value(),
          "radar flat: truncated varint rejected");

    // packed 声明长度越界。
    std::string overrun;
    overrun.push_back(0x0A);
    overrun.push_back(0x05);
    overrun.push_back(0x01);
    Check(!DecodeFlatRadarPayload(overrun, scratch).has_value(),
          "radar flat: packed length overrun rejected");

    // 编码端：9 个目标必须拒绝。
    RadarInfoToClient nine_targets = original;
    nine_targets.add_robots_info();
    Check(!EncodeFlatRadarPayload(nine_targets).has_value(),
          "radar flat: encode more than 8 targets rejected");
}

/**
 * @brief 用例：F07/F08/F14 32 条消息元数据契约。
 * @note 契约：9 上行 + 23 下行；23 个下行 topic 全部订阅并可找到元数据。
 */
void TestMessageMetadata() {
    using namespace RoboGo::protocol;

    const auto metadata = AllMessageMetadata();
    CheckEq(static_cast<long long>(metadata.size()), 32, "metadata: total 32 messages");

    int upstream = 0;
    int downstream = 0;
    int send_entries = 0;
    int subscribed = 0;
    for (const MessageMetadata &entry : metadata) {
        Check(!entry.topic.empty(), "metadata: topic non-empty");
        Check(!entry.field_summary.empty(), "metadata: field summary non-empty");
        Check(FindMessageMetadata(entry.topic) == &entry, "metadata: lookup returns same entry");
        if (entry.direction == MessageDirection::Upstream) {
            ++upstream;
            if (entry.client_usage == ClientUsage::SendEntry) ++send_entries;
        } else {
            ++downstream;
            if (entry.client_usage == ClientUsage::DownlinkReceive) ++subscribed;
        }
    }
    CheckEq(upstream, 9, "metadata: 9 upstream");
    CheckEq(downstream, 23, "metadata: 23 downstream");
    CheckEq(send_entries, 9, "metadata: all upstream have send entry");
    CheckEq(subscribed, 23, "metadata: 23 subscribed downstream");
    Check(FindMessageMetadata("NoSuchTopic") == nullptr, "metadata: unknown topic returns null");

    const MessageMetadata *byte_block = FindMessageMetadata("CustomByteBlock");
    Check(byte_block != nullptr, "metadata: CustomByteBlock present");
    Check(byte_block != nullptr && byte_block->client_usage == ClientUsage::DownlinkReceive,
          "metadata: CustomByteBlock subscribed");

    // 与 mqtt/mqtt_router.cpp 订阅表一致的 23 个 topic：每个都必须有元数据。
    constexpr std::array<std::string_view, 23> kSubscribedTopics{{
            "Buff", "CustomByteBlock", "DartSelectTargetStatusSync", "Event", "GameStatus",
            "GlobalLogisticsStatus", "GlobalSpecialMechanism", "GlobalUnitStatus",
            "MapClickInfo", "PenaltyInfo", "RadarInfoToClient", "RobotDynamicStatus",
            "RobotInjuryStat", "RobotModuleStatus", "RobotPathPlanInfo",
            "RobotPerformanceSelectionSync", "RobotPosition", "RobotRespawnStatus",
            "RobotStaticStatus", "RuneStatusSync", "SentryCtrlResult",
            "SentryStatusSync", "TechCoreMotionStateSync",
    }};
    for (const std::string_view topic : kSubscribedTopics) {
        const MessageMetadata *entry = FindMessageMetadata(topic);
        Check(entry != nullptr && entry->direction == MessageDirection::Downstream &&
                  entry->client_usage == ClientUsage::DownlinkReceive,
              "metadata: every subscribed topic has downstream metadata");
    }
}

// 伪客户端：只统计 publish 调用次数，证明校验失败时不会进入发布路径。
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

}  // namespace

/**
 * @brief 按固定顺序跑完全部用例并汇报。
 * @return 0 表示全部通过，1 表示至少一条失败（CTest 据此判定）。
 */
int main() {
    TestPayloadLayout();
    TestPublishThrottle();
    TestEventText();
    TestToastLevels();
    TestRobotIdMapping();
    TestCommanderLoginSlot();
    TestIntegerParsing();
    TestRefereeFrame();
    TestControllerInput();
    TestOutgoingValidator();
    TestReconnectBackoff();
    TestEventDedup();
    TestPublishCommandGate();
    TestRadarWireFormats();
    TestMessageMetadata();

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
