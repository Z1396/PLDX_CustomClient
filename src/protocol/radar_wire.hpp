// radar_wire.hpp：雷达下行线上格式（nested / flat）的进程级配置与 flat 编解码。
//
// 官方 proto/messages.proto 的 RadarInfoToClient 是 nested：字段 1 为 repeated
// RadarSingleRobotInfo 子消息。部分对接端使用 flat 变体：字段 1 为 packed repeated
// uint32，按「x, y, is_high_light」顺序排列 8 组共 24 个值。
// flat 不是 proto 定义的一部分，因此这里手写编解码，不修改 proto、不重新生成 gen。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <messages.pb.h>

namespace RoboGo::protocol {

// 线上格式：nested 为默认；flat 仅在显式配置时启用，不做自动猜测。
enum class RadarWireFormat {
    // 官方 proto/messages.proto 的 RadarInfoToClient
    Nested,
    // 部分对接端使用 flat 变体
    Flat,
};

// 雷达目标数量与每目标值个数（x, y, is_high_light）。
inline constexpr std::size_t kRadarTargetCount = 8;
// 每个目标在 flat 序列中依次占 x、y、is_high_light 三个 uint32 值。
inline constexpr std::size_t kRadarValuesPerTarget = 3;

// flat 解码失败原因（用于日志与测试断言，不抛异常）。
struct RadarWireError {
    // 可直接展示的中文错误原因，不包含字段原始值之外的协议推断。
    std::string message;
};

// 文本 -> 格式。接受 "nested" / "flat"（大小写不敏感）；成功写入 out 并返回 true。
[[nodiscard]] bool ParseRadarWireFormat(std::string_view text, RadarWireFormat &out);

// 格式 -> 文本（"nested" / "flat"）。
[[nodiscard]] std::string_view ToString(RadarWireFormat format);

// 进程级格式配置：默认 nested。读取端为 MQTT 主线程，写入端为启动阶段。
void SetRadarWireFormat(RadarWireFormat format);
// 读取当前进程级格式；未显式设置时返回 Nested。
[[nodiscard]] RadarWireFormat GetRadarWireFormat();

// 把 flat 载荷解析为现有 RadarInfoToClient 规范模型。
// 严格校验：字段号必须为 1；wire type 为 2（packed）或 0（非 packed varint 兼容）；
// 值个数必须是 3 的倍数且不超过 8 个目标；任何越界/溢出都返回错误。
[[nodiscard]] std::expected<void, RadarWireError> DecodeFlatRadarPayload(
    // 参数续行：负载视图与输出对象。
    std::string_view payload, RadarInfoToClient &out);

// 把现有消息编码为 flat 载荷（用于测试/发送）。目标数超过 8 时返回错误。
[[nodiscard]] std::expected<std::string, RadarWireError> EncodeFlatRadarPayload(
    // 参数续行：待编码消息。
    const RadarInfoToClient &message);

}  // namespace RoboGo::protocol
