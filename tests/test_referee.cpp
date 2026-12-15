// test_referee.cpp：裁判帧布局、手柄输入与雷达线格式的回归。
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

}  // namespace robo_test
