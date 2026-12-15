// launch_options.cpp：启动参数解析（MQTT 地址、视频端口、串口、codec 等）。

#include "app/application.hpp"

#include "app/number_parser.hpp"
#include "app/string_utils.hpp"
#include "config.hpp"
#include "logging/logging.hpp"
#include "protocol/radar_wire.hpp"
#include "video/video_types.hpp"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

using RoboGo::app::LaunchOptions;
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
    options.parsed_video_port =
            (parsed_port.has_value() && *parsed_port > 0 && *parsed_port <= 65535)
                    ? *parsed_port
                    // 使用协议默认端口（解析结果稍后由启动日志打印）
                    : 3334;
}

}  // namespace

namespace RoboGo::app {

namespace video = RoboGo::video;

/**
 * @brief 解析命令行参数，生成结构化的启动选项。
 * @note 思路：先填入默认值(默认 MQTT 地址、默认视频端口、默认旋转)，再识别--mqtt_server 与 --video_port 两个参数覆盖默认值，最后解析网络端点。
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
    if (!RoboGo::protocol::ParseRadarWireFormat(configured_radar_format, options.radar_wire_format)) {
        options.radar_wire_format = RoboGo::protocol::RadarWireFormat::Nested;
    }

    // 性能参数：配置先加载，命令行在下面的扫描中覆盖。
    auto configured_performance = RoboGo::app::LoadPerformanceSettings();
    options.performance = configured_performance.values;
    for (const auto &warning : configured_performance.warnings) {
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
            options.mqtt_subscribe_qos1 = false;
        } else if (args[i] == "--video-codec" && i + 1 < args.size()) {
            if (!video::ParseCodecMode(args[i + 1], options.video_codec_mode)) {
                SPDLOG_ERROR("未知 --video-codec={}，可选 hevc|h264|jpeg|auto；回退默认 hevc",
                             args[i + 1]);
                options.video_codec_mode = video::CodecMode::Hevc;
            }
            ++i;
        // --video-threads N：软解线程数
        } else if (args[i] == "--video-threads" && i + 1 < args.size()) {
            const int threads = ParseInteger<int>(args[i + 1]).value_or(0);
            if (threads < 0 || threads > 16) {
                SPDLOG_WARN("--video-threads={} 超出 0~16，回退自动", threads);
                options.video_threads = 0;
            } else {
                options.video_threads = threads;
            }
            ++i;
        } else if (args[i] == "--hevc-param-sets" && i + 1 < args.size()) {
            options.hevc_param_sets_file = args[i + 1];
            options.hevc_param_sets = true;
            ++i;
        } else if (args[i] == "--no-hevc-param-sets") {
            options.hevc_param_sets = false;
            options.hevc_param_sets_file.clear();
        // --radar-wire-format nested|flat
        } else if (args[i] == "--radar-wire-format" && i + 1 < args.size()) {
            RoboGo::protocol::RadarWireFormat parsed_format = options.radar_wire_format;
            if (RoboGo::protocol::ParseRadarWireFormat(args[i + 1], parsed_format)) {
                options.radar_wire_format = parsed_format;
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
        } else {
            // 性能参数集中解析；命中带值选项时跳过下一个参数。
            bool consumed_value = false;
            if (RoboGo::app::ParsePerformanceCommandLine(args, i, options.performance,
                                                          consumed_value)) {
                if (consumed_value) ++i;
            }
        }  // if-else-if 结束(其它参数忽略)
    }

    // 将字符串端点解析为 host/port
    ParseNetworkEndpoints(options);
    // 命令行也可能给非法值：统一回退并记录，避免把越界参数传进图形/队列层。
    std::vector<std::string> cli_warnings;
    options.performance = RoboGo::app::SanitizePerformanceSettings(
            options.performance, &cli_warnings, "command-line");
    for (const auto &warning : cli_warnings) SPDLOG_WARN("{}", warning);
    // 返回最终选项
    return options;
}

}  // namespace RoboGo::app
