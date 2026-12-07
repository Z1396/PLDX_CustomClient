// radar_wire.cpp：flat packed uint32 雷达载荷的手工编解码与格式配置实现。
#include "protocol/radar_wire.hpp"
#include <atomic>
#include <vector>

namespace RoboGo::protocol {
namespace {

constexpr std::uint32_t kRadarFieldNumber = 1;   // 雷达载荷唯一字段号
constexpr std::uint32_t kWireTypeVarint = 0;     // 兼容非 packed varint
constexpr std::uint32_t kWireTypeLengthDelimited = 2;  // packed repeated
constexpr std::size_t kMaxFlatValues = kRadarTargetCount * kRadarValuesPerTarget;  // 24

// 读取一个 uint32 varint；拒绝截断、超过 5 字节以及第 5 字节超出 uint32 范围的情况。
[[nodiscard]] std::expected<std::uint32_t, RadarWireError> ReadVarint(
    std::string_view data, std::size_t &position) {
    std::uint32_t result = 0;
    for (int index = 0; index < 5; ++index) {
        if (position >= data.size()) {
            return std::unexpected(RadarWireError{"varint 截断"});
        }
        const auto byte = static_cast<std::uint8_t>(data[position++]);
        const std::uint32_t payload_bits = byte & 0x7Fu;
        const int shift = index * 7;
        if (shift == 28 && payload_bits > 0x0Fu) {
            return std::unexpected(RadarWireError{"varint 超出 uint32 范围"});
        }
        result |= payload_bits << shift;
        if ((byte & 0x80u) == 0) {
            return result;
        }
    }
    return std::unexpected(RadarWireError{"varint 超过 5 字节"});
}

void AppendVarint(std::string &out, std::uint32_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<char>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<char>(value));
}

[[nodiscard]] std::expected<void, RadarWireError> PushValue(
    std::vector<std::uint32_t> &values, std::uint32_t value) {
    if (values.size() >= kMaxFlatValues) {
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }
    values.push_back(value);
    return {};
}

std::atomic<RadarWireFormat> g_radar_wire_format{RadarWireFormat::Nested};

}  // namespace

bool ParseRadarWireFormat(const std::string_view text, RadarWireFormat &out) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const char character : text) {
        lowered.push_back(character >= 'A' && character <= 'Z'
                                  ? static_cast<char>(character - 'A' + 'a')
                                  : character);
    }
    if (lowered == "nested") {
        out = RadarWireFormat::Nested;
        return true;
    }
    if (lowered == "flat") {
        out = RadarWireFormat::Flat;
        return true;
    }
    return false;
}

std::string_view ToString(const RadarWireFormat format) {
    return format == RadarWireFormat::Flat ? "flat" : "nested";
}

void SetRadarWireFormat(const RadarWireFormat format) {
    g_radar_wire_format.store(format, std::memory_order_relaxed);
}

RadarWireFormat GetRadarWireFormat() {
    return g_radar_wire_format.load(std::memory_order_relaxed);
}

std::expected<void, RadarWireError> DecodeFlatRadarPayload(
    const std::string_view payload, RadarInfoToClient &out) {
    std::vector<std::uint32_t> values;
    values.reserve(kMaxFlatValues);

    std::size_t position = 0;
    while (position < payload.size()) {
        const auto tag_result = ReadVarint(payload, position);
        if (!tag_result.has_value()) {
            return std::unexpected(tag_result.error());
        }
        const std::uint32_t tag = *tag_result;
        const std::uint32_t field_number = tag >> 3;
        const std::uint32_t wire_type = tag & 0x7u;
        if (field_number != kRadarFieldNumber) {
            return std::unexpected(RadarWireError{"字段号必须为 1"});
        }

        if (wire_type == kWireTypeLengthDelimited) {
            const auto length_result = ReadVarint(payload, position);
            if (!length_result.has_value()) {
                return std::unexpected(length_result.error());
            }
            const std::size_t packed_length = *length_result;
            if (packed_length > payload.size() - position) {
                return std::unexpected(RadarWireError{"packed 长度越界"});
            }
            const std::string_view packed = payload.substr(position, packed_length);
            position += packed_length;

            std::size_t packed_position = 0;
            while (packed_position < packed.size()) {
                const auto value_result = ReadVarint(packed, packed_position);
                if (!value_result.has_value()) {
                    return std::unexpected(value_result.error());
                }
                const auto push_result = PushValue(values, *value_result);
                if (!push_result.has_value()) {
                    return std::unexpected(push_result.error());
                }
            }
        } else if (wire_type == kWireTypeVarint) {
            const auto value_result = ReadVarint(payload, position);
            if (!value_result.has_value()) {
                return std::unexpected(value_result.error());
            }
            const auto push_result = PushValue(values, *value_result);
            if (!push_result.has_value()) {
                return std::unexpected(push_result.error());
            }
        } else {
            return std::unexpected(RadarWireError{"只支持 packed 或 varint wire type"});
        }
    }

    if (values.size() % kRadarValuesPerTarget != 0) {
        return std::unexpected(RadarWireError{"值个数必须是 3 的倍数"});
    }

    out.Clear();
    for (std::size_t index = 0; index < values.size(); index += kRadarValuesPerTarget) {
        RadarSingleRobotInfo *robot = out.add_robots_info();
        robot->set_target_pos_x(values[index]);
        robot->set_target_pos_y(values[index + 1]);
        robot->set_is_high_light(values[index + 2]);
    }
    return {};
}

std::expected<std::string, RadarWireError> EncodeFlatRadarPayload(
    const RadarInfoToClient &message) {
    if (static_cast<std::size_t>(message.robots_info_size()) > kRadarTargetCount) {
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }

    std::string packed;
    packed.reserve(message.robots_info_size() * kRadarValuesPerTarget * 2);
    for (const RadarSingleRobotInfo &robot : message.robots_info()) {
        AppendVarint(packed, robot.target_pos_x());
        AppendVarint(packed, robot.target_pos_y());
        AppendVarint(packed, robot.is_high_light());
    }

    if (packed.empty()) {
        return std::string{};
    }

    std::string payload;
    payload.push_back(static_cast<char>((kRadarFieldNumber << 3) | kWireTypeLengthDelimited));
    AppendVarint(payload, static_cast<std::uint32_t>(packed.size()));
    payload.append(packed);
    return payload;
}

}  // namespace RoboGo::protocol
