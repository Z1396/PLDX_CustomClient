// serial_bridge.cpp：串口手柄原始帧的解析、日志与键鼠注入。

#include "app/serial_bridge.hpp"

#include "io/controller_input.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace RoboGo::app {
namespace {

/**
 * @brief 把字节串转成十六进制文本（仅用于 --serial-raw 的现场排查）。
 * @param data 原始字节；limit 最多打印多少字节（超出部分用 "..." 表示）。
 * @return 形如 "01 A5 3C ..." 的文本。
 */
std::string ToHexText(const std::vector<std::uint8_t> &data, const std::size_t limit) {
    // 输出文本
    std::string text;
    // 每个字节 3 个字符（两位十六进制 + 空格）
    text.reserve(limit * 3);
    // 单字节格式化缓冲
    char buffer[4] = {};
    // 实际打印字节数
    const std::size_t count = data.size() < limit ? data.size() : limit;
    for (std::size_t i = 0; i < count; ++i) {
        // 转两位十六进制
        std::snprintf(buffer, sizeof(buffer), "%02X", data[i]);
        if (!text.empty()) {
            text.push_back(' ');
        }
        text += buffer;
    }
    if (data.size() > limit) {
        // 明确提示还有后续字节
        text += " ...";
    }
    return text;
}

}  // namespace

/**
 * @brief 处理串口收到的一帧控制器数据：解码 → 摇杆积分成鼠标速度 → 按键映射成键盘/鼠标位。
 * @param frame 完整帧（cmd_id + data）。
 * @param raw_mode 只打印原始内容、不做映射（用于反推自家固件的载荷布局）。
 * @param pixels_per_second 摇杆满杆时每秒注入的鼠标像素（灵敏度=1 时）。
 * @note 2027 规则下官方已删除 0x0302/0x0306/0x0309，这里解析的是队伍私有的串口约定；
 *       默认载荷布局见 io/controller_input.hpp，与固件不一致时只改那张偏移表即可。
 * @note 只在 IO 线程调用（SerialController 的回调），函数内的 static 无需加锁。
 */
void HandleControllerFrame(const RoboGo::io::referee::Frame &frame,
                           const bool raw_mode,
                           const float pixels_per_second) {
    using namespace RoboGo::io::controller;

    // 只打印前 10 帧原始内容，够用来核对载荷布局
    if (raw_mode) {
        // 注意：raw 模式必须放在 cmd_id 过滤之前——它的用途就是看清「固件到底发了什么」，
        // 包括未知命令码；先过滤就永远看不到真正想排查的东西。
        static int raw_logged = 0;
        if (raw_logged < 10) {
            ++raw_logged;
            SPDLOG_INFO("串口原始帧 #{}/10 cmd_id=0x{:04X} seq={} len={} data=[{}]",
                        raw_logged, frame.cmd_id, frame.seq, frame.data.size(), ToHexText(frame.data, 40));
        }
        return;
    }

    // 目前只解析 0x0302（旧控制器数据帧）
    if (frame.cmd_id != kCmdIdControllerData) {
        // 上次提示过的未知命令码
        static std::uint16_t last_unknown_cmd = 0xFFFFu;
        // 同一个未知 cmd_id 只提示一次，避免刷屏
        if (last_unknown_cmd != frame.cmd_id) {
            last_unknown_cmd = frame.cmd_id;
            SPDLOG_WARN("串口收到未识别的帧 cmd_id=0x{:04X} len={}；当前只解析 0x0302（可用 --serial-raw 查看原始内容）",
                        frame.cmd_id, frame.data.size());
        }
        return;
    }

    // 按默认布局解码
    const RawState state = DecodeDefaultLayout(frame.data);
    // 长度不足（固件可能与默认布局不一致）
    if (!state.valid) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SPDLOG_WARN("控制器帧长度不足 len={}（默认布局至少需要 {} 字节，请用 --serial-raw 核对）",
                        frame.data.size(), kMinPayloadSize);
        }
        return;
    }

    // 摇杆按时间积分：手柄 50Hz 还是 100Hz 发，手感都一致。
    // 上一帧时刻
    static auto last_frame_time = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    // 默认按 50Hz 估；首帧或长时间中断时用它兜底
    float delta_seconds = 0.02f;
    if (last_frame_time != std::chrono::steady_clock::time_point{}) {
        // 实际间隔（秒）
        const float measured = std::chrono::duration<float>(now - last_frame_time).count();
        // 超过 200ms 视为中断，不把攒下的时间一次性补上
        if (measured > 0.0f && measured < 0.2f) {
            delta_seconds = measured;
        }
    }
    last_frame_time = now;

    // 横轴速度
    const float velocity_x = AxisToVelocity(state.axis_x, kDefaultAxisDeadzone, pixels_per_second);
    // 纵轴速度
    const float velocity_y = AxisToVelocity(state.axis_y, kDefaultAxisDeadzone, pixels_per_second);
    // 只有在动的时候才累加，避免无意义原子写
    if (velocity_x != 0.0f || velocity_y != 0.0f) {
        accumulate_relative_mouse_delta(velocity_x * delta_seconds, velocity_y * delta_seconds);
    }

    // 按键映射
    const MappedInput mapped = MapButtons(state.buttons);
    // 与 UI 键盘取并集
    set_controller_keyboard_bits(mapped.keyboard_bits);
    // 与 UI 鼠标取并集
    set_controller_mouse_buttons(mapped.mouse_buttons);
}

}  // namespace RoboGo::app
