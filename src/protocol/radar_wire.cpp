// radar_wire.cpp：flat packed uint32 雷达载荷的手工编解码与格式配置实现。
//
// 上游：MQTT 下行分发先读 GetRadarWireFormat()，为 Flat 时改走 DecodeFlatRadarPayload；
// 下游：解码结果写入与 nested 版本相同的 RadarInfoToClient 模型，供 UI/雷达页使用。
// 关键约束：线上格式由对端决定，这里不做自动猜测；flat 不是 proto 定义的一部分，
// 因此只在显式配置为 Flat 时启用，任何格式异常都返回 RadarWireError 而不是抛异常。
#include "protocol/radar_wire.hpp"
#include <atomic>
#include <vector>

// 雷达线上格式工具所属协议命名空间。
namespace RoboGo::protocol {
// 匿名命名空间：varint 原语、数量检查和进程级开关仅在本编译单元使用。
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
    // data 是当前正在解析的完整负载或 packed 子串。
    std::string_view data,
    // position 是共享游标，读取一个字节后立即向后推进。
    std::size_t &position) {
    // 累加各字节的低 7 位，初始为零。
    std::uint32_t result = 0;
    // uint32 最多需要 5 个 LEB128 字节，index 同时决定当前组的位移。
    for (int index = 0; index < 5; ++index) {
        // 读取前先确认游标仍在缓冲区内，防止截断包越界。
        if (position >= data.size()) {
            // 数据不足：返回带中文原因的解析错误。
            return std::unexpected(RadarWireError{"varint 截断"});
        }
        // 取出当前无符号字节并推进游标；char 的符号不会影响位解析。
        const auto byte = static_cast<std::uint8_t>(data[position++]);
        // 最高位是 continuation 标志，低 7 位才是数值负载。
        const std::uint32_t payload_bits = byte & 0x7Fu;
        // 第 index 组负载在结果中的起始位偏移为 index * 7。
        const int shift = index * 7;
        // 第 5 组只有低 4 位属于 uint32，超过 0x0F 表示数值溢出。
        if (shift == 28 && payload_bits > 0x0Fu) {
            // 超出 uint32 可表示范围，按溢出拒绝。
            return std::unexpected(RadarWireError{"varint 超出 uint32 范围"});
        }
        // 将本组 7 位负载按位移合并到结果中。
        result |= payload_bits << shift;
        // continuation 位为 0 表示这是 varint 的最后一个字节。
        if ((byte & 0x80u) == 0) {
            // 正常结束并返回已推进游标后的值。
            return result;
        }
    }
    // 连续 5 字节都带 continuation 位：不符合 uint32 varint 编码。
    return std::unexpected(RadarWireError{"varint 超过 5 字节"});
}

/**
 * @brief 按 LEB128 向字符串追加一个 uint32 varint。
 * @param out 输出字节串，已有内容保留并在末尾追加。
 * @param value 待编码的无符号 32 位值。
 * @note 每字节低 7 位有效，最高位表示还有后续；uint32 最多写 5 字节。
 */
void AppendVarint(std::string &out, std::uint32_t value) {
    // 剩余值仍超过 7 位时，需要输出带 continuation 位的中间字节。
    while (value >= 0x80u) {
        // 取低 7 位并置最高位 1，再把字节追加到输出串。
        out.push_back(static_cast<char>((value & 0x7Fu) | 0x80u));
        // 右移 7 位，处理下一组有效位。
        value >>= 7;
    }
    // 最后一组不足 0x80，最高位保持 0，表示 varint 结束。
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
    // values 保存跨多个 packed/varint 字段累计的 x/y/highlight 序列。
    std::vector<std::uint32_t> &values,
    // value 是刚从线上解出的一个 uint32。
    std::uint32_t value) {
    // 8 个目标各 3 个值是硬上限，达到 24 后拒绝继续追加。
    if (values.size() >= kMaxFlatValues) {
        // 错误文案沿用目标数口径；实际也可能是字段顺序或冗余值导致超限。
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }
    // 容量检查通过后追加，保持线上出现顺序。
    values.push_back(value);
    // 空 expected 表示追加成功。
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
    // 准备规范化后的小写文本；仅做 ASCII 大写字母转换。
    std::string lowered;
    // 预分配与输入相同长度，避免逐字符追加时反复扩容。
    lowered.reserve(text.size());
    // 逐字符处理，非 A~Z 字符（含空白）原样保留，因此不会隐式 trim。
    for (const char character : text) {
        // 大写字母按 ASCII 差值转小写，其余字符直接追加。
        lowered.push_back(character >= 'A' && character <= 'Z'
                                  // 三元续行：大写字母转小写。
                                  ? static_cast<char>(character - 'A' + 'a')
                                  // 三元续行：其他字符保持不变。
                                  : character);
    }
    // 识别 nested：官方 protobuf 嵌套子消息格式。
    if (lowered == "nested") {
        // 只有匹配成功才写输出参数。
        out = RadarWireFormat::Nested;
        // 向调用方报告解析成功。
        return true;
    }
    // 识别 flat：字段 1 中连续排列的 packed/varint uint32 变体。
    if (lowered == "flat") {
        // 写入显式 flat 模式；不会根据报文内容自动切换。
        out = RadarWireFormat::Flat;
        // 向调用方报告解析成功。
        return true;
    }
    // 未知文本不修改 out，由配置调用方决定报错或保留默认值。
    return false;
}

/**
 * @brief 将雷达线上格式枚举转换为稳定的配置/日志文本。
 * @param format 雷达线上格式。
 * @return Flat 返回 "flat"，其余值返回 "nested"。
 */
std::string_view ToString(const RadarWireFormat format) {
    // Flat 输出 "flat"，其余值（含未来新增枚举）统一按 "nested" 显示。
    return format == RadarWireFormat::Flat ? "flat" : "nested";
}

/**
 * @brief 设置进程级线上格式。
 * @param format 目标格式；只在启动/重连配置阶段调用。
 * @note 运行中切换不会重放已缓存的雷达消息，切换方需自行丢弃旧数据。
 */
void SetRadarWireFormat(const RadarWireFormat format) {
    // relaxed 原子写入只保证格式值本身的原子性，不同步其他业务状态。
    g_radar_wire_format.store(format, std::memory_order_relaxed);
}

// 读取进程级线上格式；MQTT 主线程每条雷达消息调用一次，开销为一次原子读。
RadarWireFormat GetRadarWireFormat() {
    // 返回当前格式快照；调用方据此在 nested protobuf 与 flat 解码之间二选一。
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
    // payload 是 MQTT 消息中未经 protobuf 解析的完整二进制负载。
    const std::string_view payload,
    // out 是调用方提供的规范消息，只有完整解码成功后才会被清空和重填。
    RadarInfoToClient &out) {
    // 按线上顺序收集所有目标值，先解析再统一构造 protobuf 对象。
    std::vector<std::uint32_t> values;
    // 预留 24 个值的空间；超过上限仍由 PushValue 拒绝。
    values.reserve(kMaxFlatValues);

    // position 是外层 payload 的字节游标，从负载头开始。
    std::size_t position = 0;
    // 逐字段读取，直到外层负载全部消费完毕。
    while (position < payload.size()) {
        // 每个 protobuf 字段以 varint tag 开始。
        const auto tag_result = ReadVarint(payload, position);
        // tag 截断或溢出时无法继续确定字段边界。
        if (!tag_result.has_value()) {
            // 原样返回底层 varint 错误，且尚未修改 out。
            return std::unexpected(tag_result.error());
        }
        // protobuf tag = (field_number << 3) | wire_type，这里手工拆出两部分。
        const std::uint32_t tag = *tag_result;
        // 右移 3 位得到字段号。
        const std::uint32_t field_number = tag >> 3;
        // 低 3 位是 wire type。
        const std::uint32_t wire_type = tag & 0x7u;
        // 只认字段 1：其它字段号意味着对端发来的不是雷达消息，直接拒绝而不是跳过。
        if (field_number != kRadarFieldNumber) {
            // 不按 protobuf 规则跳过未知字段，避免把不兼容负载误当 flat 雷达。
            return std::unexpected(RadarWireError{"字段号必须为 1"});
        }

        // wire type 2：长度分隔的 packed uint32 段。
        if (wire_type == kWireTypeLengthDelimited) {
            // 长度 varint 紧跟在 tag 后，表示后续 packed 子串的字节数。
            const auto length_result = ReadVarint(payload, position);
            // 长度字段损坏时停止解析。
            if (!length_result.has_value()) {
                // 返回长度 varint 的具体错误。
                return std::unexpected(length_result.error());
            }
            // 将长度转为 size_t，用于边界检查和构造 string_view。
            const std::size_t packed_length = *length_result;
            // 先做减法式越界检查，避免 position + packed_length 溢出后误判为合法。
            if (packed_length > payload.size() - position) {
                // 声明长度超过剩余字节，属于截断包。
                return std::unexpected(RadarWireError{"packed 长度越界"});
            }
            // 构造只覆盖 packed 内容的视图，不复制字节。
            const std::string_view packed = payload.substr(position, packed_length);
            // 外层游标跳过整个 packed 段，之后继续读取后续字段。
            position += packed_length;

            // packed 内部使用独立游标，逐个读取 uint32 varint。
            std::size_t packed_position = 0;
            // 直到该长度分隔段全部消费完毕。
            while (packed_position < packed.size()) {
                // 从 packed 子串读取下一个值。
                const auto value_result = ReadVarint(packed, packed_position);
                // packed 内截断或溢出同样使整条消息失败。
                if (!value_result.has_value()) {
                    // 返回具体的值解析错误。
                    return std::unexpected(value_result.error());
                }
                // 将值追加到总序列，并执行 24 值上限检查。
                const auto push_result = PushValue(values, *value_result);
                // 超过 8 个目标等数量错误在此返回。
                if (!push_result.has_value()) {
                    // 转发数量上限错误，out 仍未被修改。
                    return std::unexpected(push_result.error());
                }
            }
        // 兼容非 packed 的逐值 varint 形式。
        } else if (wire_type == kWireTypeVarint) {
            // 兼容未 packed 的写法：字段 1 以独立 varint 逐个重复出现。
            // 直接从外层 payload 读取该字段的数值，position 由 ReadVarint 推进。
            const auto value_result = ReadVarint(payload, position);
            // 单值字段截断或溢出时返回错误。
            if (!value_result.has_value()) {
                // 保留底层解析失败原因。
                return std::unexpected(value_result.error());
            }
            // 与 packed 路径汇入同一个有序值序列。
            const auto push_result = PushValue(values, *value_result);
            // 非 packed 重复字段同样不能超过 24 个值。
            if (!push_result.has_value()) {
                // 返回数量检查失败。
                return std::unexpected(push_result.error());
            }
        // 其余 wire type 不受支持，直接拒绝。
        } else {
            // fixed32/fixed64/start-group 等 wire type 不在 flat 变体定义内。
            return std::unexpected(RadarWireError{"只支持 packed 或 varint wire type"});
        }
    }

    // 3 个值构成一个目标；余数非 0 说明流被截断，或对端字段顺序与约定不同。
    if (values.size() % kRadarValuesPerTarget != 0) {
        // 不把缺失的第三个值补零，避免伪造高亮或坐标。
        return std::unexpected(RadarWireError{"值个数必须是 3 的倍数"});
    }

    // 全部校验通过后才清空旧消息，失败路径因此能保留调用方上一帧数据。
    out.Clear();
    // 每三个连续值构造一个雷达目标，index 每次前进三元组。
    for (std::size_t index = 0; index < values.size(); index += kRadarValuesPerTarget) {
        // 字段映射与 nested 版本保持一致：x / y / is_high_light 三元组。
        // 需作者确认：flat 变体的三元组顺序与实机雷达线上含义是否一致；
        // proto 已注明 nested 字段 x/y 单位为 cm、高亮 0/1/2 的含义，flat 不另行猜测。
        RadarSingleRobotInfo *robot = out.add_robots_info();
        // 三元组第 1 个值写入 proto 字段 1 target_pos_x；不做坐标换算。
        robot->set_target_pos_x(values[index]);
        // 三元组第 2 个值写入 proto 字段 2 target_pos_y；不做坐标换算。
        robot->set_target_pos_y(values[index + 1]);
        // 三元组第 3 个值写入 proto 字段 3 is_high_light；保留原始 0/1/2 值。
        robot->set_is_high_light(values[index + 2]);
    }
    // 解码与模型填充成功。
    return {};
}

/**
 * @brief 把 RadarInfoToClient 编码为 flat 载荷，与 DecodeFlatRadarPayload 互逆。
 * @param message 规范模型；只读取 robots_info 的 x / y / is_high_light 三个字段。
 * @return 成功返回线上字节；目标数超过 8 时返回 RadarWireError。
 * @note 空消息返回空串，而不是“只有 tag 的空 packed 字段”，便于上层区分“无雷达数据”。
 */
std::expected<std::string, RadarWireError> EncodeFlatRadarPayload(
    // message 提供已经按规范模型填好的 repeated robots_info。
    const RadarInfoToClient &message) {
    // 先按目标数拦截，避免编码出超过官方 8 目标的载荷。
    if (static_cast<std::size_t>(message.robots_info_size()) > kRadarTargetCount) {
        // 超过 8 项目标时不生成部分负载，直接返回错误。
        return std::unexpected(RadarWireError{"目标数量超过 8"});
    }

    // 先把 x/y/is_high_light 逐目标编成一段 packed varint，再统一加字段头。
    std::string packed;
    // 按每值约 2 字节预留空间，仅为性能提示，string 仍可自动扩容。
    packed.reserve(message.robots_info_size() * kRadarValuesPerTarget * 2);
    // 按 protobuf repeated 中的目标顺序遍历，不排序也不去重。
    for (const RadarSingleRobotInfo &robot : message.robots_info()) {
        // 读取 proto 字段 1 target_pos_x 并编码；单位为 cm，此处不做换算。
        AppendVarint(packed, robot.target_pos_x());
        // 读取 proto 字段 2 target_pos_y 并编码；单位为 cm，此处不做换算。
        AppendVarint(packed, robot.target_pos_y());
        // 读取 proto 字段 3 is_high_light 并保留原值；0/1/2 语义见 proto。
        AppendVarint(packed, robot.is_high_light());
    }

    // 空 packed 段不写字段头：0 目标时线上应为空负载。
    if (packed.empty()) {
        // 返回拥有所有权的空字符串，明确表示成功编码零目标。
        return std::string{};
    }

    // payload 依次容纳 tag、packed 长度和 packed 内容。
    std::string payload;
    // tag = (字段号 1 << 3) | wire type 2（length-delimited），即固定的 0x0A。
    payload.push_back(static_cast<char>((kRadarFieldNumber << 3) | kWireTypeLengthDelimited));
    // 长度按 uint32 varint 编码；8 目标最多 24 个值、120 字节，转换不会溢出。
    AppendVarint(payload, static_cast<std::uint32_t>(packed.size()));
    // 追加全部目标值字节，形成完整字段 1。
    payload.append(packed);
    // 返回可直接发布或用于测试的二进制负载。
    return payload;
}

}  // namespace RoboGo::protocol
