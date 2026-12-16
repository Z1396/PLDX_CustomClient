// test_referee.cpp：裁判帧布局、手柄输入与雷达线格式的回归。
//
// 测试策略：CRC 使用独立的逐位参考实现对照查表实现；串口解析覆盖整帧、逐字节半包、
// 噪声、坏 CRC 后重同步；手柄使用定长小端样本和过短缓冲；雷达用同一组 8 目标比较
// nested/flat 往返，并构造长度、字段号、wire type、varint 截断等非法输入。
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
#include <cstdio>   // 共用测试输出依赖。
#include <optional> // 可选值类型。
#include <string>   // 雷达负载与文本。
#include <array>    // 帧、载荷和噪声数组。
#include <cstdint>  // 固定宽度整数。
#include <span>     // 向解析器传递字节视图。

#include "app/number_parser.hpp"    // 数字解析接口。
#include "app/robot_registry.hpp"   // robot_id 注册表。
#include "app/team_util.hpp"        // 阵营工具。
#include "custom_control_payload.hpp"  // 自定义控制载荷。
#include "io/controller_input.hpp"  // 被测手柄解码、按键映射和摇杆速度。
#include "io/referee_frame.hpp"     // 被测 CRC、组帧和增量解析器。
#include "mqtt/event_formatter.hpp" // 事件格式化接口。
#include "mqtt/event_dedup.hpp"     // 事件去重接口。
#include "io/reconnect_backoff.hpp" // 重连退避接口。
#include "protocol/message_metadata.hpp"  // 消息元数据。
#include "protocol/outgoing_validator.hpp"  // 下行校验。
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"    // 命令发布接口。
#include "protocol/radar_wire.hpp"  // 被测雷达 nested/flat 编解码。

#include "test_support.hpp"  // 共享断言与计数。

namespace robo_test {

/**
 * @brief 用例 8：裁判系统串口帧的 CRC 与增量解析。
 * @note 契约：帧格式 SOF(0xA5)+len(2)+seq+CRC8+cmd_id(2)+data+CRC16。
 *       这里用一份「逐位计算」的参考实现去校验查表实现，避免查表本身写错却自洽；
 *       再覆盖半包、噪声前缀、坏帧后重同步三种现场最常见的异常。
 */
void TestRefereeFrame() {
    // 引入裁判帧命名空间。
    using namespace RoboGo::io::referee;

    // CRC8 参考实现（逐位，与查表实现相互独立）
    const auto crc8_ref = [](const std::uint8_t *data, std::size_t len, std::uint8_t crc) {
        while (len-- > 0) {       // 逐字节处理，len 到 0 后结束。
            crc ^= *data++;       // 当前字节异或进 CRC。
            // 逐位处理 8 位。
            for (int bit = 0; bit < 8; ++bit) {
                // 根据最高位决定是否异或多项式。
                crc = (crc & 0x80u) != 0
                              ? static_cast<std::uint8_t>((crc << 1) ^ 0x31u)  // 高位为 1 时左移并异或多项式 0x31。
                              : static_cast<std::uint8_t>(crc << 1);          // 否则只左移。
            }
        }
        return crc;  // 返回最终 CRC8。
    };
    // CRC16 参考实现（逐位）
    const auto crc16_ref = [](const std::uint8_t *data, std::size_t len, std::uint16_t crc) {
        while (len-- > 0) {  // 逐字节处理。
            crc ^= static_cast<std::uint16_t>(static_cast<std::uint16_t>(*data++) << 8);  // CRC16-CCITT 将字节放到高 8 位。
            // 逐位处理 8 位。
            for (int bit = 0; bit < 8; ++bit) {
                // 根据最高位决定是否异或多项式。
                crc = (crc & 0x8000u) != 0
                              ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021u)  // 高位为 1 时异或 0x1021。
                              : static_cast<std::uint16_t>(crc << 1);             // 否则只左移。
            }
        }
        return crc;  // 返回最终 CRC16。
    };

    // 全量单字节：查表必须与逐位一致
    for (int value = 0; value < 256; ++value) {
        const std::uint8_t byte = static_cast<std::uint8_t>(value);  // 枚举全部 256 个字节值。
        CheckEq(Crc8(&byte, 1), crc8_ref(&byte, 1, 0xFF), "crc8 table == bitwise");  // 初值 0xFF，比较两种实现。
    }
    // 全量单字节：CRC16 同样比对
    for (int value = 0; value < 256; ++value) {
        const std::uint8_t byte = static_cast<std::uint8_t>(value);  // 枚举全部字节值。
        CheckEq(Crc16(&byte, 1), crc16_ref(&byte, 1, 0xFFFF), "crc16 table == bitwise");  // 初值 0xFFFF。
    }

    // 模拟 0x0302 的 30 字节数据段
    std::array<std::uint8_t, 30> payload{};  // 30 字节协议数据，初始全 0。
    // 逐一填充 30 字节数据段。
    for (std::size_t i = 0; i < payload.size(); ++i) {
        // 用递增序列，便于发现偏移错误
        payload[i] = static_cast<std::uint8_t>(i + 1);  // 填入 1..30。
    }
    // 封一帧
    const auto bytes = BuildFrame(0x0302, 7, payload);  // cmd=0x0302、seq=7。
    CheckEq(bytes.size(), static_cast<long long>(kOverhead + payload.size()), "frame size = 9 + payload");  // 总长度=固定开销+30。
    CheckEq(bytes[0], kSof, "frame starts with SOF");  // 首字节必须是 0xA5。
    CheckEq(bytes[1], payload.size(), "length low byte");  // 数据长度低字节为 30。
    CheckEq(bytes[2], 0, "length high byte");  // 长度高字节为 0。
    CheckEq(bytes[3], 7, "seq");  // 序号位于偏移 3。
    CheckEq(bytes[4], crc8_ref(bytes.data() + 1, 3, 0xFF), "header crc8 matches reference");  // CRC8 覆盖长度两字节和 seq。

    FrameParser parser;  // 整帧解析器。
    // 整帧喂入
    parser.Push(std::span<const std::uint8_t>(bytes.data(), bytes.size()));  // 一次性传入完整帧。
    Frame frame;  // 接收解析结果。
    Check(parser.Pop(frame), "whole frame parsed");  // 应成功解析一帧。
    CheckEq(frame.cmd_id, 0x0302, "cmd id");  // 命令 id 正确。
    CheckEq(frame.seq, 7, "seq parsed");  // 序号正确。
    CheckEq(frame.data.size(), payload.size(), "payload size");  // 数据长度为 30。
    CheckEq(frame.data[0], payload[0], "payload[0]");  // 首字节正确。
    CheckEq(frame.data[29], payload[29], "payload[29]");  // 末字节正确，防止截断或偏移。
    Check(!parser.Pop(frame), "no extra frame");  // 一帧之后不得凭空产生第二帧。

    // 逐字节喂入：模拟串口半包
    FrameParser chunked;  // 独立解析器，避免上一帧状态影响。
    // 逐字节喂入以模拟串口半包。
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        chunked.Push(std::span<const std::uint8_t>(&bytes[i], 1));  // 每次只喂 1 字节，覆盖跨多次 Push 的重组。
    }
    Check(chunked.Pop(frame), "frame parsed from 1-byte chunks");  // 所有碎片到齐后应成功。
    CheckEq(frame.cmd_id, 0x0302, "chunked cmd id");  // 半包重组后的命令 id 正确。

    // 噪声 + 坏帧 + 好帧：必须能自己恢复
    FrameParser resync;  // 重同步场景解析器。
    const std::array<std::uint8_t, 3> noise{0x00, 0x11, 0x22};  // SOF 前的随机噪声。
    resync.Push(std::span<const std::uint8_t>(noise.data(), noise.size()));  // 先输入噪声前缀。
    auto broken = bytes;  // 复制好帧后破坏校验。
    // 破坏 CRC16
    broken.back() ^= 0xFFu;  // 翻转最后一字节，制造 CRC16 错误。
    resync.Push(std::span<const std::uint8_t>(broken.data(), broken.size()));  // 输入坏帧。
    Check(!resync.Pop(frame), "broken frame rejected");  // CRC 错误的帧不得交付。
    Check(resync.CrcErrors() >= 1, "crc error counted");  // 必须累计至少一次 CRC 错误。
    resync.Push(std::span<const std::uint8_t>(bytes.data(), bytes.size()));  // 紧接着输入完整好帧。
    Check(resync.Pop(frame), "resync after broken frame");  // 解析器应丢弃坏帧并重新找到 SOF。
    CheckEq(frame.cmd_id, 0x0302, "resync cmd id");  // 恢复后得到正确命令。
}

/**
 * @brief 用例 9：外接手柄的载荷解码与按键映射。
 * @note 契约：默认布局 0..1 横轴、2..3 纵轴、6..7 按键位图，均为小端；
 *       位 0/1 映射鼠标左右键、位 2 映射 Shift、位 8 映射 W。
 *       布局若与固件不一致，改 io/controller_input.hpp 的偏移表，本用例同步改。
 */
void TestControllerInput() {
    // 引入手柄控制输入命名空间。
    using namespace RoboGo::io::controller;

    // 30 字节默认布局
    std::array<std::uint8_t, 30> payload{};  // 只填前 8 字节，其余保持 0。
    // axis_x = 1000
    payload[0] = 0xE8;  // 1000 的低字节。
    payload[1] = 0x03;  // 1000 的高字节。
    // axis_y = -1000 (0xFC18)
    payload[2] = 0x18;  // 负数补码低字节。
    payload[3] = 0xFC;  // 负数补码高字节。
    // buttons = bit0 | bit1
    payload[6] = 0x03;  // 鼠标左右键对应两位均为 1。
    payload[7] = 0x00;  // 高字节为 0。

    const auto state = DecodeDefaultLayout(std::span<const std::uint8_t>(payload.data(), payload.size()));  // 解码完整 30 字节。
    Check(state.valid, "decode: valid");  // 足够长度的载荷必须有效。
    CheckEq(state.axis_x, 1000, "decode: axis_x");  // 小端无符号横轴解析正确。
    CheckEq(state.axis_y, -1000, "decode: axis_y");  // 纵轴必须按有符号 int16 解释。
    CheckEq(state.buttons, 3, "decode: buttons");  // 按键位图为 3。

    const auto mapped = MapButtons(state.buttons);  // 将固件按键位映射为 UI 输入位。
    CheckEq(mapped.mouse_buttons, 0x3u, "map: bit0/bit1 -> mouse left/right");  // 低两位映射鼠标左右键。
    CheckEq(mapped.keyboard_bits, 0u, "map: no keyboard bits");  // 这两位不得误产生键盘输入。

    CheckEq(MapButtons(static_cast<std::uint16_t>(1u << 2)).keyboard_bits, 1u << 4, "map: bit2 -> Shift");  // 固件 bit2 映射 Shift 位。
    CheckEq(MapButtons(static_cast<std::uint16_t>(1u << 8)).keyboard_bits, 1u << 0, "map: bit8 -> W");  // 固件 bit8 映射 W 位。

    // 长度不足：必须拒绝，不能越界读
    std::array<std::uint8_t, 4> too_short{};  // 小于默认布局所需最小长度。
    // 长度不足应返回 invalid 而不是越界读。
    Check(!DecodeDefaultLayout(std::span<const std::uint8_t>(too_short.data(), too_short.size())).valid,
          "decode: short payload rejected");  // 必须返回 invalid 而不是读取越界。

    Check(AxisToVelocity(0) == 0.0f, "axis: 0 -> 0");  // 居中位置速度为 0。
    Check(AxisToVelocity(kDefaultAxisDeadzone) == 0.0f, "axis: at deadzone -> 0");  // 恰好处于死区边界也不移动。
    Check(AxisToVelocity(-1000) < 0.0f, "axis: full left -> negative");  // 负方向产生负速度。
    Check(AxisToVelocity(1000) > 0.0f, "axis: full right -> positive");  // 正方向产生正速度。
    Check(AxisToVelocity(2000) == AxisToVelocity(1000), "axis: overshoot clamped");  // 超出满量程必须钳制到同一速度。
}

/**
 * @brief 用例：F05 雷达 nested/flat 双线上格式。
 * @note 契约：同一组 8 目标分别走 nested protobuf 与 flat packed uint32，还原后逐字段一致；
 *       flat 载荷字段号必须为 1，值个数必须是 3 的倍数且最多 8 目标，异常输入必须被拒绝。
 * @note 默认配置为 nested；flat 只能显式启用。
 */
void TestRadarWireFormats() {
    // 引入协议命名空间。
    using namespace RoboGo::protocol;

    RadarWireFormat parsed_format = RadarWireFormat::Nested;  // 从 Nested 开始验证解析会改写。
    // 校验小写 nested 解析。
    Check(ParseRadarWireFormat("nested", parsed_format) && parsed_format == RadarWireFormat::Nested,
          "radar format: parse nested");  // 小写 nested 合法。
    // 校验大写 FLAT 不区分大小写。
    Check(ParseRadarWireFormat("FLAT", parsed_format) && parsed_format == RadarWireFormat::Flat,
          "radar format: parse flat case-insensitive");  // 大写 FLAT 也必须接受。
    Check(!ParseRadarWireFormat("bogus", parsed_format), "radar format: reject unknown text");  // 未知格式必须拒绝。

    SetRadarWireFormat(RadarWireFormat::Nested);  // 显式恢复全局默认，避免其他用例遗留 Flat。
    Check(GetRadarWireFormat() == RadarWireFormat::Nested, "radar format: default nested");  // 默认线上格式为 nested。

    RadarInfoToClient original;  // 构造 8 个目标的基准消息。
    // 循环构造 8 个目标。
    for (int index = 0; index < 8; ++index) {
        RadarSingleRobotInfo *robot = original.add_robots_info();  // 添加第 index 个目标。
        robot->set_target_pos_x(static_cast<std::uint32_t>(1000 + index * 37));  // 每个目标 x 不同。
        robot->set_target_pos_y(static_cast<std::uint32_t>(2000 + index * 53));  // 每个目标 y 不同。
        robot->set_is_high_light(static_cast<std::uint32_t>(index % 3));  // 覆盖多个高亮状态值。
    }

    // 逐目标比较 flat/nested 往返后的三个业务字段。
    const auto same_targets = [](const RadarInfoToClient &lhs, const RadarInfoToClient &rhs) {
        if (lhs.robots_info_size() != rhs.robots_info_size()) return false;  // 目标数量必须一致。
        // 逐个目标比较三个业务字段。
        for (int index = 0; index < lhs.robots_info_size(); ++index) {
            const RadarSingleRobotInfo &left = lhs.robots_info(index);   // 左侧目标。
            const RadarSingleRobotInfo &right = rhs.robots_info(index);  // 同索引右侧目标。
            // 三个业务字段任一不同即不等价。
            if (left.target_pos_x() != right.target_pos_x() ||
                // 条件续行：比较目标点 Y 坐标。
                left.target_pos_y() != right.target_pos_y() ||
                // 条件续行：比较高亮标记。
                left.is_high_light() != right.is_high_light()) {
                return false;  // 任一字段不同即往返不等价。
            }
        }
        return true;  // 全部目标和字段一致。
    };

    std::string nested_payload;  // nested protobuf 序列化结果。
    Check(original.SerializeToString(&nested_payload), "radar nested: serialize");  // 序列化必须成功。
    RadarInfoToClient nested_decoded;  // nested 回读消息。
    Check(nested_decoded.ParseFromString(nested_payload), "radar nested: parse");  // 必须能解析。
    Check(same_targets(original, nested_decoded), "radar nested: round trip identical");  // nested 往返不能丢字段或改顺序。

    const auto flat_payload = EncodeFlatRadarPayload(original);  // 编码为字段 1 的 packed uint32 序列。
    Check(flat_payload.has_value(), "radar flat: encode succeeds");  // 8 目标在允许范围内。
    // 校验 flat 负载首字节为字段 1 packed tag。
    Check(flat_payload.has_value() && !flat_payload->empty() &&
              // 条件续行：校验 flat 负载首字节为 0x0A。
              static_cast<std::uint8_t>((*flat_payload)[0]) == 0x0Au,
          "radar flat: field 1 packed tag");  // 首字节 0x0A = 字段 1、wire type 2（长度分隔）。

    RadarInfoToClient flat_decoded;  // flat 解码结果。
    // 解码 flat 负载并校验结果。
    const auto flat_decode_result = DecodeFlatRadarPayload(
        flat_payload.has_value() ? *flat_payload : std::string{}, flat_decoded);  // 编码失败时传空串，同时避免解引用 nullopt。
    Check(flat_decode_result.has_value(), "radar flat: decode succeeds");  // 合法 flat 负载必须解码成功。
    Check(same_targets(original, flat_decoded), "radar flat: round trip identical to nested");  // 与 nested 基准逐字段一致。

    // 非 packed varint 兼容路径：字段 1 wire type 0，逐值重复 24 次。
    std::string unpacked;  // 保存非 packed 编码。
    // 逐值构造非 packed varint 序列。
    for (std::uint32_t value = 1; value <= 24; ++value) {
        // field 1, wire type 0
        unpacked.push_back(0x08);  // 每个值前的 tag 都是 0x08。
        unpacked.push_back(static_cast<char>(value));  // 值均小于 128，单字节 varint 即可。
    }
    RadarInfoToClient unpacked_decoded;  // 非 packed 解码结果。
    // 校验非 packed varint 被兼容接受。
    Check(DecodeFlatRadarPayload(unpacked, unpacked_decoded).has_value(),
          "radar flat: unpacked varint accepted");  // 必须兼容合法的非 packed varint 表示。
    CheckEq(unpacked_decoded.robots_info_size(), 8, "radar flat: unpacked yields 8 targets");  // 24 个值还原为 8 个目标。

    // 22 个值：不是 3 的倍数，必须拒绝。
    std::string twenty_two_values;  // 22 字节值序列。
    // 构造 22 个值的非法序列。
    for (int index = 0; index < 22; ++index) {
        twenty_two_values.push_back(static_cast<char>(index + 1));  // 填入非零单字节值。
    }
    std::string bad_multiple;  // 构造 packed 字段。
    bad_multiple.push_back(0x0A);  // 字段 1、wire type 2。
    bad_multiple.push_back(static_cast<char>(twenty_two_values.size()));  // 长度 22。
    bad_multiple.append(twenty_two_values);  // 追加值体。
    RadarInfoToClient scratch;  // 复用非法输入的输出消息；失败时不应依赖其内容。
    // 校验值个数非 3 的倍数被拒绝。
    Check(!DecodeFlatRadarPayload(bad_multiple, scratch).has_value(),
          "radar flat: value count not multiple of 3 rejected");  // 无法组成完整 x/y/highlight 三元组。

    // 27 个值：超过 8 目标上限，必须拒绝。
    std::string twenty_seven_values;  // 27 个值即 9 个目标。
    // 构造 27 个值（9 目标）序列。
    for (int index = 0; index < 27; ++index) {
        twenty_seven_values.push_back(static_cast<char>(index + 1));  // 构造值体。
    }
    std::string too_many;  // packed 超限消息。
    too_many.push_back(0x0A);  // 字段 1、packed。
    too_many.push_back(static_cast<char>(twenty_seven_values.size()));  // 长度 27。
    too_many.append(twenty_seven_values);  // 追加 9 目标数据。
    // 校验超过 8 目标上限被拒绝。
    Check(!DecodeFlatRadarPayload(too_many, scratch).has_value(),
          "radar flat: more than 8 targets rejected");  // 第 9 个目标必须被协议上限拒绝。

    // 字段号 2：必须拒绝。
    std::string wrong_field;  // 错误字段号消息。
    // field 2, wire type 2
    wrong_field.push_back(0x12);  // tag 0x12 表示字段 2、长度分隔。
    wrong_field.push_back(0x00);  // 空负载长度。
    // 校验字段号非 1 被拒绝。
    Check(!DecodeFlatRadarPayload(wrong_field, scratch).has_value(),
          "radar flat: field number other than 1 rejected");  // 只接受约定的字段 1。

    // wire type 5（fixed32）：不支持。
    std::string wrong_wire;  // 错误 wire type 消息。
    // field 1, wire type 5
    wrong_wire.push_back(0x0D);  // tag 0x0D 表示字段 1、fixed32。
    // 校验不支持的 wire type 被拒绝。
    Check(!DecodeFlatRadarPayload(wrong_wire, scratch).has_value(),
          "radar flat: unsupported wire type rejected");  // 不能按错误布局继续读取。

    // packed 内截断 varint。
    std::string truncated;  // 不完整 varint 消息。
    truncated.push_back(0x0A);  // 字段 1、packed。
    truncated.push_back(0x01);  // 声明 packed 长度为 1。
    truncated.push_back(static_cast<char>(0x80));  // 0x80 的 continuation 位为 1，但后续没有字节。
    // 校验截断 varint 被拒绝。
    Check(!DecodeFlatRadarPayload(truncated, scratch).has_value(),
          "radar flat: truncated varint rejected");  // 必须报告解析错误而非读到越界数据。

    // packed 声明长度越界。
    std::string overrun;  // 长度与实际内容不符的消息。
    overrun.push_back(0x0A);  // 字段 1、packed。
    overrun.push_back(0x05);  // 声明后续有 5 字节。
    overrun.push_back(0x01);  // 实际只给 1 字节。
    // 校验 packed 声明长度越界被拒绝。
    Check(!DecodeFlatRadarPayload(overrun, scratch).has_value(),
          "radar flat: packed length overrun rejected");  // 声明长度超过输入剩余空间必须拒绝。

    // 编码端：9 个目标必须拒绝。
    RadarInfoToClient nine_targets = original;  // 复制 8 目标基准。
    nine_targets.add_robots_info();             // 添加第 9 个目标。
    // 校验超过 8 目标上限的 flat 负载被拒绝。
    Check(!EncodeFlatRadarPayload(nine_targets).has_value(),
          "radar flat: encode more than 8 targets rejected");  // 编码端也必须执行同一上限。
}

}  // namespace robo_test
