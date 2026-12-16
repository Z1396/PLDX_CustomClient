// serial_bridge.cpp：串口手柄原始帧的解析、日志与键鼠注入。
// 上游：SerialController 在 IO 线程交付的完整 Frame；下游：键盘鼠标原子状态与相对鼠标位移累积器。
// 线程模型：HandleControllerFrame 仅由串口 IO 回调线程调用，函数内静态状态无需加锁。
// 不变量：raw 模式先于命令过滤并只记录前 10 帧；有效帧按实际时间间隔积分摇杆，按键与 UI 输入取并集。
// 待确认：默认载荷偏移和 0x0302 命令字来自队伍私有固件约定，若固件不同需作者/电控确认。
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
// 匿名命名空间：仅本翻译单元使用的十六进制日志辅助函数。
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
    // 逐个格式化实际需要打印的字节。
    for (std::size_t i = 0; i < count; ++i) {
        // 转两位十六进制
        std::snprintf(buffer, sizeof(buffer), "%02X", data[i]);
        // 非首字节前插入空格，保证十六进制文本易读。
        if (!text.empty()) {
            // 在当前字节前补一个分隔空格。
            text.push_back(' ');
        }
        // 追加当前字节的两位十六进制文本。
        text += buffer;
    }
    // 原始数据超过打印上限时追加省略标记。
    if (data.size() > limit) {
        // 明确提示还有后续字节
        text += " ...";
    }
    // 返回构造完成的日志文本。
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
                           // 参数续行：原始模式开关。
                           const bool raw_mode,
                           // 参数续行：像素缩放速度。
                           const float pixels_per_second) {
    // 引入控制器默认布局、死区与映射函数所在命名空间。
    using namespace RoboGo::io::controller;

    // 只打印前 10 帧原始内容，够用来核对载荷布局
    if (raw_mode) {
        // 注意：raw 模式必须放在 cmd_id 过滤之前——它的用途就是看清「固件到底发了什么」，
        // 包括未知命令码；先过滤就永远看不到真正想排查的东西。
        static int raw_logged = 0;
        // 原始日志最多输出 10 帧，避免长期运行造成日志洪水。
        if (raw_logged < 10) {
            // 已打印帧数加一。
            ++raw_logged;
            // 输出命令号、序号、长度和最多 40 字节的原始数据。
            SPDLOG_INFO("串口原始帧 #{}/10 cmd_id=0x{:04X} seq={} len={} data=[{}]",
                        // 日志参数：原始模式标记、帧号、序号与数据摘要。
                        raw_logged, frame.cmd_id, frame.seq, frame.data.size(), ToHexText(frame.data, 40));
        }
        // raw 模式只观察和记录，不进行协议解析或键鼠注入。
        return;
    }

    // 目前只解析 0x0302（旧控制器数据帧）
    if (frame.cmd_id != kCmdIdControllerData) {
        // 上次提示过的未知命令码
        static std::uint16_t last_unknown_cmd = 0xFFFFu;
        // 同一个未知 cmd_id 只提示一次，避免刷屏
        if (last_unknown_cmd != frame.cmd_id) {
            // 记录已经提示过的未知命令号，同一命令只警告一次。
            last_unknown_cmd = frame.cmd_id;
            // 输出未知命令、载荷长度及 raw 排查提示。
            SPDLOG_WARN("串口收到未识别的帧 cmd_id=0x{:04X} len={}；当前只解析 0x0302（可用 --serial-raw 查看原始内容）",
                        // 日志参数：命令号与数据长度。
                        frame.cmd_id, frame.data.size());
        }
        // 未知命令不进入默认布局解码。
        return;
    }

    // 按默认布局解码
    const RawState state = DecodeDefaultLayout(frame.data);
    // 长度不足（固件可能与默认布局不一致）
    if (!state.valid) {
        // 长度不足只警告一次，避免高频率无效帧刷屏。
        static bool warned = false;
        // 首次遇到无效长度时进入警告分支。
        if (!warned) {
            // 置位已警告标志。
            warned = true;
            // 输出实际长度与默认布局所需最小长度。
            SPDLOG_WARN("控制器帧长度不足 len={}（默认布局至少需要 {} 字节，请用 --serial-raw 核对）",
                        // 日志参数：数据长度与最小负载长度。
                        frame.data.size(), kMinPayloadSize);
        }
        // 数据不足时放弃本帧，避免按错误偏移读取。
        return;
    }

    // 摇杆按时间积分：手柄 50Hz 还是 100Hz 发，手感都一致。
    // 上一帧时刻
    static auto last_frame_time = std::chrono::steady_clock::time_point{};
    // 读取本次有效帧的稳态时刻，用于计算摇杆积分时间。
    const auto now = std::chrono::steady_clock::now();
    // 默认按 50Hz 估；首帧或长时间中断时用它兜底
    float delta_seconds = 0.02f;
    // 只有存在上一帧时刻时才计算实测间隔。
    if (last_frame_time != std::chrono::steady_clock::time_point{}) {
        // 计算相邻有效帧之间的秒数。
        // 实际间隔（秒）
        const float measured = std::chrono::duration<float>(now - last_frame_time).count();
        // 超过 200ms 视为中断，不把攒下的时间一次性补上
        // 仅接受正且小于 200ms 的间隔，首帧、乱序或长时间中断使用默认 50Hz 步长。
        if (measured > 0.0f && measured < 0.2f) {
            // 用实测帧间隔替代默认 0.02 秒。
            delta_seconds = measured;
        }
    }
    // 更新上一帧时刻，供下一次积分使用。
    last_frame_time = now;

    // 横轴速度
    const float velocity_x = AxisToVelocity(state.axis_x, kDefaultAxisDeadzone, pixels_per_second);
    // 纵轴速度
    const float velocity_y = AxisToVelocity(state.axis_y, kDefaultAxisDeadzone, pixels_per_second);
    // 只有在动的时候才累加，避免无意义原子写
    if (velocity_x != 0.0f || velocity_y != 0.0f) {
        // 速度乘以秒数得到本帧相对位移，再累积到键鼠状态。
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
