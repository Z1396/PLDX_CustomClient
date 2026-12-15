// radar_wire.cpp：flat packed uint32 雷达载荷的手工编解码与格式配置实现。
//
// 上游：MQTT 下行分发先读 GetRadarWireFormat()，为 Flat 时改走 DecodeFlatRadarPayload；
// 下游：解码结果写入与 nested 版本相同的 RadarInfoToClient 模型，供 UI/雷达页使用。
// 关键约束：线上格式由对端决定，这里不做自动猜测；flat 不是 proto 定义的一部分，
// 因此只在显式配置为 Flat 时启用，任何格式异常都返回 RadarWireError 而不是抛异常。
#include "protocol/radar_wire.hpp"
#include <atomic>
#include <vector>

namespace RoboGo::protocol {
namespace {

// 雷达载荷唯一字段号
constexpr std::uint32_t kRadarFieldNumber = 1;
// 兼容非 packed varint
constexpr std::uint32_t kWireTypeVarint = 0;
// packed repeated
constexpr std::uint32_t kWireTypeLengthDelimited = 2;
// flat 载荷的取值上限：8 目标 × 3 值 = 24；解码时一旦超出即按“目标数量超过 8”拒绝。
constexpr std::size_t kMaxFlatValues = kRadarTargetCount * kRadarValuesPerTarget;

/**
 * @brief 从 data 的 position 处读取一个 uint32 varint，并推进 position。
 * @param data 待解析缓冲区（packed 子串由调用方先切好）。
 * @param position 读写游标；成功时前进到 varint 之后的字节，失败时可能已部分前进。
 * @return 成功返回解析值；截断、超过 5 字节或第 5 字节超出 uint32 范围时返回 RadarWireError。
 * @note 上限 5 字节来自 32/7 向上取整；第 5 字节只允许 4 bit 有效位，其余视为溢出。
 */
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

// 按 LEB128 追加一个 uint32 varint：每字节低 7 位有效，最高位表示“还有后续”。
// 因为入参是 uint32，最多写 5 字节，不需要额外的溢出保护。
void AppendVarint(std::string &out, std::uint32_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<char>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<char>(value));
}

/**
 * @brief 追加一个解码值，并在越界时统一报错。
 * @param values 已解出的取值序列。
 * @param value 待追加的单个值。
 * @return 超过 24 个值时返回 "目标数量超过 8"。
 * @note packed 段可以声明任意长度，因此上限必须在这里逐值检查，不能只在入口处校验。
 */
[[nodiscard]] std::expected<void, RadarWireError> PushValue(
    std::vector<std::uint32_t> &values, std::uint32_t value) {
    if (values.size() >= kMaxFlatValues) {
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }
    values.push_back(value);
    return {};
}

// 进程级格式开关：启动阶段写入，之后 MQTT 主线程只读，故用 relaxed 原子即可，
// 不需要与其它变量建立 happens-before 关系。默认 Nested，即官方 proto 行为。
std::atomic<RadarWireFormat> g_radar_wire_format{RadarWireFormat::Nested};

}  // namespace

/**
 * @brief 解析配置文本为线上格式枚举。
 * @param text 配置值，接受 "nested" / "flat"，大小写不敏感。
 * @param out 仅在匹配成功时写入。
 * @return 是否匹配到已知格式；不匹配时 out 保持不变，由调用方决定回退默认值。
 * @note 不做去空白处理：配置里出现多余空格视为非法，避免“看似生效其实没生效”。
 */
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

// 枚举 -> 配置文本。非 Flat 一律按 "nested" 输出，保证日志里不会出现未知字符串。
std::string_view ToString(const RadarWireFormat format) {
    return format == RadarWireFormat::Flat ? "flat" : "nested";
}

/**
 * @brief 设置进程级线上格式。
 * @param format 目标格式；只在启动/重连配置阶段调用。
 * @note 运行中切换不会重放已缓存的雷达消息，切换方需自行丢弃旧数据。
 */
void SetRadarWireFormat(const RadarWireFormat format) {
    g_radar_wire_format.store(format, std::memory_order_relaxed);
}

// 读取进程级线上格式；MQTT 主线程每条雷达消息调用一次，开销为一次原子读。
RadarWireFormat GetRadarWireFormat() {
    return g_radar_wire_format.load(std::memory_order_relaxed);
}

/**
 * @brief 把 flat 载荷（字段 1 = packed repeated uint32）还原为 RadarInfoToClient。
 * @param payload 去掉 MQTT 帧头后的 protobuf 字节流。
 * @param out 输出模型；仅在全部校验通过后才被 Clear() 并重填，失败时保持原值。
 * @return 成功返回空 expected；格式不符返回带中文原因的 RadarWireError。
 * @note 严格模式：只接受字段号 1 与 wire type 2/0，不做 nested 与 flat 的自动猜测。
 */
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
        // protobuf tag = (field_number << 3) | wire_type，这里手工拆出两部分。
        const std::uint32_t tag = *tag_result;
        const std::uint32_t field_number = tag >> 3;
        const std::uint32_t wire_type = tag & 0x7u;
        // 只认字段 1：其它字段号意味着对端发来的不是雷达消息，直接拒绝而不是跳过。
        if (field_number != kRadarFieldNumber) {
            return std::unexpected(RadarWireError{"字段号必须为 1"});
        }

        if (wire_type == kWireTypeLengthDelimited) {
            const auto length_result = ReadVarint(payload, position);
            if (!length_result.has_value()) {
                return std::unexpected(length_result.error());
            }
            const std::size_t packed_length = *length_result;
            // 先做减法式越界检查，避免 position + packed_length 溢出后误判为合法。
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
            // 兼容未 packed 的写法：字段 1 以独立 varint 逐个重复出现。
            const auto value_result = ReadVarint(payload, position);
            if (!value_result.has_value()) {
                return std::unexpected(value_result.error());
            }
            const auto push_result = PushValue(values, *value_result);
            if (!push_result.has_value()) {
                return std::unexpected(push_result.error());
            }
        } else {
            // fixed32/fixed64/start-group 等 wire type 不在 flat 变体定义内。
            return std::unexpected(RadarWireError{"只支持 packed 或 varint wire type"});
        }
    }

    // 3 个值构成一个目标；余数非 0 说明流被截断，或对端字段顺序与约定不同。
    if (values.size() % kRadarValuesPerTarget != 0) {
        return std::unexpected(RadarWireError{"值个数必须是 3 的倍数"});
    }

    out.Clear();
    for (std::size_t index = 0; index < values.size(); index += kRadarValuesPerTarget) {
        // 字段映射与 nested 版本保持一致：x / y / is_high_light 三元组。
        RadarSingleRobotInfo *robot = out.add_robots_info();
        robot->set_target_pos_x(values[index]);
        robot->set_target_pos_y(values[index + 1]);
        robot->set_is_high_light(values[index + 2]);
    }
    return {};
}

/**
 * @brief 把 RadarInfoToClient 编码为 flat 载荷，与 DecodeFlatRadarPayload 互逆。
 * @param message 规范模型；只读取 robots_info 的 x / y / is_high_light 三个字段。
 * @return 成功返回线上字节；目标数超过 8 时返回 RadarWireError。
 * @note 空消息返回空串，而不是“只有 tag 的空 packed 字段”，便于上层区分“无雷达数据”。
 */
std::expected<std::string, RadarWireError> EncodeFlatRadarPayload(
    const RadarInfoToClient &message) {
    // 先按目标数拦截，避免编码出超过官方 8 目标的载荷。
    if (static_cast<std::size_t>(message.robots_info_size()) > kRadarTargetCount) {
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }

    // 先把 x/y/is_high_light 逐目标编成一段 packed varint，再统一加字段头。
    std::string packed;
    packed.reserve(message.robots_info_size() * kRadarValuesPerTarget * 2);
    for (const RadarSingleRobotInfo &robot : message.robots_info()) {
        AppendVarint(packed, robot.target_pos_x());
        AppendVarint(packed, robot.target_pos_y());
        AppendVarint(packed, robot.is_high_light());
    }

    // 空 packed 段不写字段头：0 目标时线上应为空负载。
    if (packed.empty()) {
        return std::string{};
    }

    std::string payload;
    // tag = (字段号 1 << 3) | wire type 2（length-delimited），即固定的 0x0A。
    payload.push_back(static_cast<char>((kRadarFieldNumber << 3) | kWireTypeLengthDelimited));
    AppendVarint(payload, static_cast<std::uint32_t>(packed.size()));
    payload.append(packed);
    return payload;
}

}  // namespace RoboGo::protocol
