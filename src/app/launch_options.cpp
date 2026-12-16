// launch_options.cpp：解析命令行、环境变量和持久化配置，形成只读的 LaunchOptions。
// 上游：进程入口传入的 argv、环境变量、config.toml/旧配置；下游：RunApplication、BackgroundServices 与各视频/网络组件。
// 线程与不变量：仅启动阶段由主线程调用；优先级为命令行显式值、环境变量、配置文件、内置默认值。
// 日志约束：读取 MQTT/雷达配置时日志系统可能尚未初始化，辅助函数不写日志；性能警告在配置加载后输出。
// launch_options.cpp：启动参数解析（MQTT 地址、视频端口、串口、codec 等）。
// 来源优先级：命令行显式参数 > 环境变量默认值 > config.toml > 内置默认值。
// 线程模型：仅在进程启动、日志初始化之前/期间由主线程调用一次；解析结果之后只读。
// 注意：本文件读取配置时日志系统可能尚未初始化，因此解析辅助函数内部不写日志。

#include "app/application.hpp"

// ParseInteger：视频端口等整数的严格解析。
#include "app/number_parser.hpp"
// TrimAscii：清理地址和端点两侧空白。
#include "app/string_utils.hpp"
// 配置文件读取：MQTT 地址、雷达格式与性能参数。
#include "config.hpp"
// SPDLOG_WARN：配置校验失败时输出警告。
#include "logging/logging.hpp"
// 雷达线上格式枚举与解析。
#include "protocol/radar_wire.hpp"
// CodecMode 与字符串转换。
#include "video/video_types.hpp"

// std::getenv：读取 ROBOGO_CAPTURE 环境变量。
#include <cstdlib>
// std::string：地址、端口与参数。
#include <string>
// std::vector：命令行参数列表。
#include <vector>

namespace {

// 启动选项类型别名，简化匿名命名空间内的函数签名。
using RoboGo::app::LaunchOptions;
// ASCII 去空白工具，用于规范化网络地址。
using RoboGo::app::TrimAscii;

// UDP 视频是否默认按 180° 方向显示（只改绘制 UV）
constexpr bool kDefaultInvertUdpVideo = false;

/**
 * @brief 返回默认的 MQTT 服务器地址。
 * @note 思路：优先用上次成功登录后保存到用户配置里的地址；没有配置时用 2027 赛季的裁判系统地址。联调本地 mock 时，在登录面板把地址改成 127.0.0.1:3333 即可，
 *        登录成功后会覆盖配置。
 */
// 返回 std::string 而非 string_view：调用方要存进 LaunchOptions 持有
std::string DefaultMqttServer() {
    // 读取持久化配置（可能为空）
    const std::string configured = RoboGo::app::LoadConfiguredMqttServer();
    // 有历史配置
    if (!configured.empty()) {
        // 注意：本函数在日志系统初始化之前被调用，这里不能写日志（会落到 spdlog 默认 logger 上、且进不了日志文件）。
        // 实际使用的地址由 RunApplication 的"解析启动参数"一行统一打印。
        // 统一补上 tcp:// 前缀，交给后面的解析
        return "tcp://" + configured;
    }
    // 2027 赛季裁判系统固定地址（自定义终端 IP 为 192.168.12.2）
    return "tcp://192.168.12.1:3333";
}

/**
 * @brief 从原始 MQTT 服务器字符串与视频端口字符串中解析出可用的网络端点。
 * @note 思路：兼容 "tcp://host:port" / "host:port" / "host"（端口缺省 3333）三种写法；原先只认带 tcp:// 的形式，写成 "192.168.12.1:3333"
 *        会静默回落到 127.0.0.1，现场极难排查。参数 options：启动选项(读入 mqtt_server/video_port，写出 mqtt_host/mqtt_port/parsed_video_port)
 *        。
 */
void ParseNetworkEndpoints(LaunchOptions &options) {
    // 主机默认值（2027 裁判系统）
    options.mqtt_host = "192.168.12.1";
    // 端口默认值
    options.mqtt_port = "3333";
    // 去掉首尾空白
    std::string address = TrimAscii(options.mqtt_server);
    // 剥离可选的协议前缀
    if (address.starts_with("tcp://")) {
        // 去掉 "tcp://" 并再次裁剪
        address = TrimAscii(address.substr(6));
    }
    // 地址为空（理论上不会，默认值非空）
    if (address.empty()) {
        // 保留默认端点；解析结果由 RunApplication 在日志初始化后统一打印，这里不写日志。
    // 地址非空
    } else {
        // 用最后一个冒号分隔端口（兼容 IPv6 的 [::1]:3333 写法）
        const std::size_t colon_pos = address.rfind(':');
        // 找到冒号才拆分
        if (colon_pos != std::string::npos) {
            // 冒号之前为主机
            const std::string host_part = TrimAscii(address.substr(0, colon_pos));
            // 冒号之后为端口
            const std::string port_part = TrimAscii(address.substr(colon_pos + 1));
            // 主机非空才采用
            if (!host_part.empty()) {
                // 写入主机
                options.mqtt_host = host_part;
            }
            // 端口非空才采用
            if (!port_part.empty()) {
                // 写入端口
                options.mqtt_port = port_part;
            }
        // 没有冒号：整串视为主机，端口用默认值
        } else {
            // 只改主机
            options.mqtt_host = address;
        }
    }

    // 视频端口：from_chars 不抛异常；非法、溢出、越界一律回落默认 3334。
    const auto parsed_port = RoboGo::app::ParseInteger<int>(options.video_port);
    // 仅当端口存在、为整数且位于 1~65535 时采用解析值。
    options.parsed_video_port =
            // 合法端口写回 parsed_video_port。
            (parsed_port.has_value() && *parsed_port > 0 && *parsed_port <= 65535)
                    // 非法、溢出或越界时使用协议默认 UDP 视频端口。
                    ? *parsed_port
                    // 使用协议默认端口（解析结果稍后由启动日志打印）
                    : 3334;
}

}  // namespace

// 应用层命名空间：ParseLaunchOptions 是对外启动参数入口。
namespace RoboGo::app {

// 视频模块短别名，供 CodecMode 与字符串解析使用。
namespace video = RoboGo::video;

/**
 * @brief 解析命令行参数，生成结构化的启动选项。
 * @note 思路：先填入默认值（默认 MQTT 地址、默认视频端口、默认旋转），
 *       再扫描命令行覆盖 MQTT、视频、codec、串口等开关，最后解析网络端点。
 *       性能/诊断参数不在此扫描，统一来自 config.toml。
 */
// 只读入参，返回按值构造的选项
LaunchOptions ParseLaunchOptions(const std::vector<std::string> &args) {
    // 初始化选项结构体
    LaunchOptions options;
    // 默认 MQTT 服务器地址（配置优先，其次 192.168.12.1）
    options.mqtt_server = DefaultMqttServer();
    // 默认 UDP 视频端口
    options.video_port = "3334";
    // 默认是否旋转
    options.invert_udp_video = kDefaultInvertUdpVideo;
    // 默认只抓 MQTT（图传全量抓包每场约 1GB，见 logging.hpp 的档位说明）
    options.capture_mode = "mqtt";
    // 2026/2027 官方图传默认 HEVC
    options.video_codec_mode = video::CodecMode::Hevc;
    // 默认注入内嵌 VPS/SPS/PPS，码流内参数仍优先
    options.hevc_param_sets = true;

    // 雷达线上格式：配置持久化优先，缺省 nested；命令行显式值在参数循环里覆盖。
    const std::string configured_radar_format = RoboGo::app::LoadConfiguredRadarWireFormat();
    // 尝试解析持久化的雷达线上格式；空值或非法值进入默认分支。
    if (!RoboGo::protocol::ParseRadarWireFormat(configured_radar_format, options.radar_wire_format)) {
        // 配置缺失或非法时固定使用 nested，避免保留不确定的枚举值。
        options.radar_wire_format = RoboGo::protocol::RadarWireFormat::Nested;
    }

    // 性能参数：只从 config.toml 加载；性能命令行覆盖入口已移除。
    auto configured_performance = RoboGo::app::LoadPerformanceSettings();
    // 采用经过范围修正的性能配置副本。
    options.performance = configured_performance.values;
    // 逐条输出配置解析或越界警告；此处日志系统应已可接收警告。
    for (const auto &warning : configured_performance.warnings) {
        // 每条警告对应一个被回退的配置项。
        SPDLOG_WARN("{}", warning);
    }

    // 抓包档位：环境变量先给一个默认值，命令行随后可覆盖（便于比赛现场临时切换）
    if (const char *capture_env = std::getenv("ROBOGO_CAPTURE"); capture_env != nullptr && capture_env[0] != '\0') {
        // 读取环境变量档位
        options.capture_mode = capture_env;
    }

    // 外接 RS232 手柄：也支持环境变量给默认值（现场用快捷方式启动时不必改命令行）
    if (const char *serial_env = std::getenv("ROBOGO_SERIAL"); serial_env != nullptr && serial_env[0] != '\0') {
        // 读取环境变量里的串口名
        options.serial_port = serial_env;
    }

    // --dev：本地联调快捷开关。客户端默认连 2027 裁判系统（192.168.12.1），
    // 而 tools/mock_rm_server.py 监听的是 127.0.0.1；加这个开关就不用每次手改地址。
    // 注意放在下面的参数循环之前：显式 --mqtt_server 仍然优先于 --dev。
    for (const auto &arg: args) {
        // 命中开发模式开关
        if (arg == "--dev") {
            // 指向本地模拟器
            options.mqtt_server = "tcp://127.0.0.1:3333";
            // 只需要命中一次
            break;
        }
    }

    // 遍历命令行参数，识别需要携带一个值的启动选项。
    // 顺序扫描，遇到带值选项时额外 ++i 跳过其值
    for (size_t i = 0; i < args.size(); ++i) {
        // --mqtt_server <addr>
        if (args[i] == "--mqtt_server" && i + 1 < args.size()) {
            // 取下一个参数作为地址
            options.mqtt_server = args[i + 1];
            // 跳过已消费的值
            ++i;
        // --video_port <port>
        } else if (args[i] == "--video_port" && i + 1 < args.size()) {
            // 取下一个参数作为端口
            options.video_port = args[i + 1];
            // 跳过已消费的值
            ++i;
        // --capture off|mqtt|all
        } else if (args[i] == "--capture" && i + 1 < args.size()) {
            // 取下一个参数作为抓包档位
            options.capture_mode = args[i + 1];
            // 跳过已消费的值
            ++i;
        // 下行订阅回退 QoS0，兼容只接受 QoS0 的现场 broker
        } else if (args[i] == "--mqtt-qos0") {
            // QoS0 开关：将下行订阅 QoS1 改为 QoS0，以兼容现场 broker。
            options.mqtt_subscribe_qos1 = false;
        // 视频编解码模式选项必须跟随一个取值参数。
        } else if (args[i] == "--video-codec" && i + 1 < args.size()) {
            // 尝试解析 hevc/h264/jpeg/auto；失败时不能把不确定枚举留给后续初始化。
            if (!video::ParseCodecMode(args[i + 1], options.video_codec_mode)) {
                // 记录非法取值及支持范围。
                SPDLOG_ERROR("未知 --video-codec={}，可选 hevc|h264|jpeg|auto；回退默认 hevc",
                             // 参数续行：命令行选项值。
                             args[i + 1]);
                // 非法 codec 显式回退 HEVC。
                options.video_codec_mode = video::CodecMode::Hevc;
            }
            // 跳过已消费的 codec 取值，避免下一轮把它误识别为选项。
            ++i;
        // --video-threads N：软解线程数
        // 软解线程数选项必须跟随一个整数参数。
        } else if (args[i] == "--video-threads" && i + 1 < args.size()) {
            // 严格解析线程数；解析失败按 0（自动）处理。
            const int threads = ParseInteger<int>(args[i + 1]).value_or(0);
            // 只允许 0~16；0 表示自动，负数和过大值均拒绝。
            if (threads < 0 || threads > 16) {
                // 记录越界值并提示回退结果。
                SPDLOG_WARN("--video-threads={} 超出 0~16，回退自动", threads);
                // 越界时恢复自动线程数。
                options.video_threads = 0;
            // 合法范围的另一半分支。
            } else {
                // 采用用户指定的软解线程数。
                options.video_threads = threads;
            }
            // 跳过已消费的线程数取值。
            ++i;
        // 外部 HEVC 参数集文件选项必须跟随路径。
        } else if (args[i] == "--hevc-param-sets" && i + 1 < args.size()) {
            // 保存参数集文件路径，供启动预检和解码器初始化读取。
            options.hevc_param_sets_file = args[i + 1];
            // 显式启用外部 HEVC 参数集。
            options.hevc_param_sets = true;
            // 跳过已消费的文件路径。
            ++i;
        // 关闭 HEVC 参数集注入的开关不需要额外取值。
        } else if (args[i] == "--no-hevc-param-sets") {
            // 禁用内置/外部参数集兜底。
            options.hevc_param_sets = false;
            // 清空外部路径，防止关闭后仍被其他逻辑读取。
            options.hevc_param_sets_file.clear();
        // --radar-wire-format nested|flat
        } else if (args[i] == "--radar-wire-format" && i + 1 < args.size()) {
            // 以当前配置值作为解析失败时的保留值。
            RoboGo::protocol::RadarWireFormat parsed_format = options.radar_wire_format;
            // 只有合法的 nested/flat 名称才覆盖当前格式。
            if (RoboGo::protocol::ParseRadarWireFormat(args[i + 1], parsed_format)) {
                // 保存命令行显式指定的雷达格式。
                options.radar_wire_format = parsed_format;
                // 标记该值来自命令行，RunApplication 据此持久化。
                options.radar_wire_format_explicit = true;
            }
            // 跳过已消费的值
            ++i;
        // --video-test：用合成画面替代图传
        } else if (args[i] == "--video-test") {
            // 打开合成视频源
            options.video_test = true;
        // --serial /dev/ttyUSB0：启用外接 RS232 手柄
        } else if (args[i] == "--serial" && i + 1 < args.size()) {
            // 取下一个参数作为串口设备名
            options.serial_port = args[i + 1];
            // 跳过已消费的值
            ++i;
        // --serial-baud 115200
        } else if (args[i] == "--serial-baud" && i + 1 < args.size()) {
            // 解析失败保留默认 115200
            options.serial_baud = ParseInteger<int>(args[i + 1]).value_or(115200);
            // 跳过已消费的值
            ++i;
        // --serial-raw：只打印原始帧，用于核对载荷布局
        } else if (args[i] == "--serial-raw") {
            // 打开原始帧日志
            options.serial_raw = true;
        // --serial-scale 900：满杆像素速度
        } else if (args[i] == "--serial-scale" && i + 1 < args.size()) {
            // 浮点解析
            const float scale = std::strtof(args[i + 1].c_str(), nullptr);
            // 只接受正数，避免除零/反向
            if (scale > 0.0f) {
                // 覆盖默认速度
                options.serial_scale = scale;
            }
            // 跳过已消费的值
            ++i;
        }  // if-else-if 结束(其它参数忽略)
    }

    // 将字符串端点解析为 host/port
    ParseNetworkEndpoints(options);
    // 返回最终选项
    return options;
}

}  // namespace RoboGo::app
