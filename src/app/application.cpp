// application.cpp：应用主入口与主循环——启动参数自检、静态贴图、后台服务、逐帧渲染与有序收尾。
// 阅读顺序建议：先看文件末尾的 RunApplication()（它把整个生命周期串起来），
// 再回到上面的匿名命名空间看四个只在启动/帧内用到的小工具。
// 模块边界：上游是平台事件、启动参数、MQTT/视频后台服务与内嵌资源；下游是 ImGui 界面、平台渲染后端、性能统计和指标写入。
// 线程与不变量：RunApplication 及其主循环只在主线程运行，图形调用不得迁移到后台线程；后台服务通过队列和原子状态交付数据。
// 退出顺序不变量：先停键鼠等 MQTT 使用方并释放图形资源，再停后台网络/解码线程，最后清空捕获回调，避免悬空引用。

// 本模块对外接口：RunApplication 的声明。
#include "app/application.hpp"

// 后台服务：MQTT 客户端、UDP 视频接收/解码、帧池与队列的聚合入口。
#include "app/background_services.hpp"
// 配置读写：配置文件路径与雷达格式持久化。
#include "config.hpp"
// 自定义控制包的下发节流（100ms 一次）。
#include "custom_control_publisher.hpp"
// 指令回执超时服务（每帧 Tick）。
#include "io/command_service.hpp"
// MQTT 客户端类型与连接状态枚举。
#include "io/mqtt_client.hpp"
// 键鼠采集（每帧写原子状态）与地形分层开关。
#include "keyboard_mouse_state_manager.hpp"
// 日志封装（SPDLOG_INFO/WARN/ERROR/CRITICAL）。
#include "logging/logging.hpp"
// 主界面绘制入口 ShowMainWindow、全局 State 与断流阈值。
#include "main_window.hpp"
// 指标落盘（JSONL）写入器与配置结构。
#include "metrics_writer.hpp"
// 性能统计（速率窗口、耗时、帧龄、队列与提交计数）。
#include "perf_stats.hpp"
// 平台后端：窗口/交换链/纹理上传/呈现全部由它实现。
#include "platform/platform_backend.hpp"
// 雷达线上格式的全局设置与字符串化。
#include "protocol/radar_wire.hpp"
// 内嵌小地图与地形分层贴图的解码入口。
#include "resource/resources.hpp"
// 解码模式预检与 HEVC 参数集读取。
#include "video/video_decoder.hpp"
// 视频上传结果类型等公共定义。
#include "video/video_types.hpp"
// 零拷贝策略解析与回退原因上报。
#include "video/zero_copy_status.hpp"

// ImGui：主循环里读快捷键、取 IO 状态、生成绘制数据。
#include "imgui.h"

// 计时（整帧/主线程耗时、指标写入间隔）。
#include <chrono>
// 固定宽度整数（指标配置里的字节数）。
#include <cstdint>
// std::expected：静态贴图解码结果。
#include <expected>
// 配置文件路径存在性判断。
#include <filesystem>
// 可选的指标写入器。
#include <optional>
// std::string：codec 检查详情与参数集错误文本。
#include <string>
// std::vector：HEVC 参数集字节缓冲。
#include <vector>

// 匿名命名空间：本文件私有的工具函数与类型别名，不导出符号。
namespace {

// 后台服务聚合类型，帧内要频繁用到。
using RoboGo::app::BackgroundServices;
// 启动参数结构，多个工具函数都要读它。
using RoboGo::app::LaunchOptions;
// 纹理槽枚举（UDP 视频 / 小地图 / 地形分层）。
using RoboGo::app::TextureSlot;
// 纹理视图：描述符句柄 + 像素尺寸的轻量快照。
using RoboGo::app::TextureView;
// perf 命名空间别名，避免每处都写 RoboGo::app::perf。
namespace perf = RoboGo::app::perf;

// 稳态时钟别名：全文件的时间点/时长都基于它，不受系统时间调整影响。
using SteadyClock = std::chrono::steady_clock;
// 内嵌贴图解码结果类型：成功给 DecodedImage，失败给 ImageDecodeError。
using StaticImage = std::expected<RoboGo::resource::DecodedImage, RoboGo::resource::ImageDecodeError>;
// 视频上传结果类型：Uploaded（成功）/ Skipped（槽位忙跳过）/ Failed（失败）。
using VideoUploadResult = RoboGo::platform::PlatformBackend::VideoUploadResult;

// ======================= 帧内工具 =======================

/**
 * @brief 取出最新 UDP 视频帧并上传为 GPU 纹理。
 * @param platform_backend 提供视频纹理上传能力的平台后端。
 * @param background_services 视频帧来源，上传后负责把缓冲归还帧池。
 * @param last_udp_frame_time 出参：取到帧就刷新，供断流超时判断。
 * @param upload_wait_ms 上传槽忙时的短等待预算（毫秒）。
 * @return 上传成功返回该帧的重组时刻；无新帧、槽位忙（Skipped）或失败返回 nullopt。
 * @note 跳过的像素缓冲同样必须归还帧池，否则两帧之后就没缓冲可用了。
 */
std::optional<SteadyClock::time_point> UploadLatestVideoFrames(
        // 参数续行：平台后端引用。
        RoboGo::platform::PlatformBackend &platform_backend,
        // 参数续行：后台服务集合引用。
        BackgroundServices &background_services,
        // 参数续行：最近一次 UDP 帧时间戳引用。
        SteadyClock::time_point &last_udp_frame_time,
        // 参数续行：上传等待超时（毫秒）。
        const double upload_wait_ms) {
    // 从帧队列取最新一帧；队列为空说明这一拍没有新画面。
    auto video_frame = background_services.TakeLatestVideoFrame();
    // 没有新帧：不刷新时间戳，也不产生显示计数候选，直接返回。
    if (!video_frame.has_value()) return std::nullopt;

    // 取到帧即说明接收链路仍在产出画面，先刷新断流判断时间。
    last_udp_frame_time = SteadyClock::now();
    // 帧随后会被移动并归还，重组时刻必须在归还前取走。
    const auto reassembled_at = video_frame->reassembled_at;

    // 上传结果先按失败初始化，确保任何异常分支都不会被当成成功。
    VideoUploadResult result = VideoUploadResult::Failed;
    // 单独作用域：让上传耗时的 ScopedTimer 只覆盖 UploadTexture 这一句。
    {
        // 统计纹理上传耗时（不含 GPU 等待），退出作用域时自动记录。
        perf::ScopedTimer upload_timer(&perf::RecordUpload);
        // 上传到 UDP 视频纹理槽；时间线忙时会在配置预算内快速返回 Skipped。
        result = platform_backend.UploadTexture(TextureSlot::UdpVideo, *video_frame, upload_wait_ms);
        // 只在真正失败时打日志；Skipped 属于正常背压，不算错误。
        if (result == VideoUploadResult::Failed) {
            // 带上尺寸，便于判断是显存不足还是尺寸超限。
            SPDLOG_ERROR("创建UDP视频纹理失败 width={} height={}", video_frame->width, video_frame->height);
        }
    }
    // 无论成功、跳过还是失败，像素缓冲都要还回帧池，下一帧才能复用。
    background_services.ReleaseUdpVideoFrame(std::move(*video_frame));

    // 槽位忙导致跳过：计入"上传跳过"计数后按无新帧处理。
    if (result == VideoUploadResult::Skipped) {
        // 累计上传跳过次数，供 F12 判断上传槽是否成为瓶颈。
        perf::AddUploadSkipped();
        // 该帧没有上屏，不产生显示计数候选。
        return std::nullopt;
    }
    // 既不是 Uploaded 也不是 Skipped，只剩 Failed：同样不产生显示计数。
    if (result != VideoUploadResult::Uploaded) return std::nullopt;
    // 上传成功：把重组时刻交给调用方，渲染提交后用它统计显示帧龄。
    return reassembled_at;
}

/**
 * @brief 判断某一路视频当前是否可正常显示。
 * @return 纹理就绪 + 收到过帧 + 未超过断流超时，三者同时满足才返回 true。
 */
[[nodiscard]] bool IsVideoDisplayReady(const TextureView &video_texture,
                                       // 参数续行：上一帧时间戳。
                                       const SteadyClock::time_point last_frame_time,
                                       // 参数续行：回退超时时长。
                                       const SteadyClock::duration fallback_timeout,
                                       // 参数续行：当前时间点。
                                       const SteadyClock::time_point now) {
    // 纹理句柄有效（描述符集已创建、尺寸非零）。
    return video_texture.IsReady()
           // 至少收到过一帧：min() 表示本次运行从未收到画面。
           && last_frame_time != SteadyClock::time_point::min()
           // 距最近一帧未超过阈值，超过即视为断流，界面显示占位而非黑屏。
           && (now - last_frame_time) <= fallback_timeout;
}

/**
 * @brief 切换 UDP 视频的 180° 显示方向。
 * @note I 快捷键与界面按钮共用同一条路径，保证日志与状态更新一致。
 */
void ToggleUdpVideoInversion(State &state, BackgroundServices &background_services) {
    // 取反当前开关，得到切换后的目标状态。
    const bool inverted = !background_services.IsUdpVideoInverted();
    // 把新状态写回后台服务，主界面下一帧即按新方向取 UV。
    background_services.SetUdpVideoInverted(inverted);
    // 追加一条系统日志：0=普通信息，文案按最终状态选择。
    AppendSystemLog(state, 0,
                    // 方向翻转时的日志文本。
                    inverted ? "UDP 视频方向已切换为 180 度翻转显示。"
                             // 正常方向时的日志文本。
                             : "UDP 视频方向已切换为正常方向。");
}

// ======================= 启动阶段 =======================

/**
 * @brief 解码模式与 HEVC 参数集预检。
 * @return 通过返回 true；失败已打日志，调用方按参数错误退出。
 * @note 这里只验证可读性与可解析性，真正的参数集在解码器初始化时加载。
 */
bool ValidateVideoStartup(const LaunchOptions &options) {
    // 失败详情：ValidateStartupMode 会把"缺哪个库/哪种硬件"写进来。
    std::string codec_detail;
    // 预检 codec 组合在当前构建与硬件下是否可用。
    if (!RoboGo::video::VideoDecoder::ValidateStartupMode(options.video_codec_mode, &codec_detail)) {
        // 参数错误按 CRITICAL 记录，便于现场直接定位。
        SPDLOG_CRITICAL("启动 codec 检查失败：{}", codec_detail);
        // 交给调用方返回 2，不进入图形初始化。
        return false;
    }
    // 只有在显式启用参数集且给了文件路径时才做文件预检。
    if (options.hevc_param_sets && !options.hevc_param_sets_file.empty()) {
        // 读出来的字节仅用于验证可解析，解析结果在这里不需要保留。
        std::vector<std::uint8_t> param_sets;
        // 失败原因：文件不存在、格式不对等。
        std::string param_error;
        // 尝试读取并解析参数集文件。
        if (!RoboGo::video::VideoDecoder::ReadHevcParamSetsFile(
                    // 参数续行：HEVC 参数集文件路径与解析结果/错误输出。
                    options.hevc_param_sets_file, param_sets, param_error)) {
            // 读取失败同样按参数错误处理。
            SPDLOG_CRITICAL("{}", param_error);
            // 通知调用方提前退出。
            return false;
        }
    }
    // 两项预检都通过。
    return true;
}

/**
 * @brief 把最终生效的启动参数整体落日志。
 * @note 现场排障先看这几行，确认"到底以什么配置跑的"。
 */
void LogLaunchOptions(const LaunchOptions &options) {
    // 第一行：命令与网络相关参数，外加雷达线上格式。
    SPDLOG_INFO("解析启动参数 mqtt_server={} video_port={} invert_udp_video={} capture={} "
                // 日志格式串续行：视频与雷达配置字段。
                "video_codec={} video_threads={} hevc_param_sets={} hevc_param_sets_file={} radar_wire_format={}",
                // 日志参数：MQTT 地址、视频端口与 UDP 方向翻转。
                options.mqtt_server, options.video_port, options.invert_udp_video,
                // 日志参数：采集模式与视频编码器。
                options.capture_mode, RoboGo::video::ToString(options.video_codec_mode),
                // 日志参数：视频线程数与 HEVC 参数集。
                options.video_threads, options.hevc_param_sets,
                // 日志参数：参数集文件路径（空则显示内嵌默认）。
                options.hevc_param_sets_file.empty() ? "(内嵌默认)" : options.hevc_param_sets_file,
                // 日志参数：雷达线上格式文本。
                RoboGo::protocol::ToString(options.radar_wire_format));

    // 性能配置单独一行：对比不同机器时必须能从日志确认槽数、水位与呈现模式。
    const auto &perf_config = options.performance;
    // 逐一打印所有会影响帧率与延迟的开关。
    SPDLOG_INFO("性能配置 ring={} drop_watermark={} upload_wait_ms={} present={} min_images={} "
                // 日志格式串续行：性能配置字段。
                "mqtt_capacity={} mqtt_frame_budget={} metrics_jsonl={} gpu_timestamps={} "
                // 日志格式串结束：合并上传与零拷贝。
                "merge_upload={} zero_copy={}",
                // 日志参数：纹理环容量与丢帧水位。
                perf_config.video_ring_size, perf_config.video_drop_watermark,
                // 日志参数：上传等待与呈现模式。
                perf_config.upload_wait_ms, perf_config.present_mode,
                // 日志参数：交换链最小图像数与 MQTT 队列容量。
                perf_config.swapchain_min_images, perf_config.mqtt_queue_capacity,
                // 日志参数：每帧 MQTT 预算与指标 JSONL 开关。
                perf_config.mqtt_messages_per_frame, perf_config.metrics_jsonl,
                // 日志参数：GPU 时间戳与合并上传渲染。
                perf_config.gpu_timestamps, perf_config.merge_upload_render,
                // 日志参数：零拷贝策略。
                perf_config.video_zero_copy);
    // 合并上传依赖 GPU 时间戳才能拿到上传耗时，缺一个就提示会走 fence 回退。
    if (perf_config.merge_upload_render && !perf_config.gpu_timestamps) {
        // 只是提示，不改变行为。
        SPDLOG_INFO("实验性上传合并已开启（fence 回退自动使用独立提交）");
    }

    // 网络端点拆分结果：mqtt_server 可能是一个整体字符串，这里展示实际连接用的 host/port。
    SPDLOG_INFO("网络端点已解析 mqtt_host={} mqtt_port={} video_port={}",
                // 日志参数：MQTT 主机、端口与视频端口。
                options.mqtt_host, options.mqtt_port, options.parsed_video_port);
    // 串口（外接手柄）配置：现场核对波特率与缩放系数是否与手柄一致。
    SPDLOG_INFO("外接手柄 serial_port={} baud={} raw={} scale={}",
                // 日志参数：串口设备（空则显示未启用）。
                options.serial_port.empty() ? "(未启用)" : options.serial_port,
                // 日志参数：波特率、原始模式与缩放系数。
                options.serial_baud, options.serial_raw, options.serial_scale);
}

/**
 * @brief 上传一张内嵌静态贴图。
 * @param label 日志里的贴图名称（"小地图" / "地形分层"）。
 * @note 资源缺失或上传失败都只告警，界面回退纯色背景，不阻断启动。
 */
void UploadStaticTexture(RoboGo::platform::PlatformBackend &platform_backend, const TextureSlot slot,
                         // 参数续行：静态图像结构与标签。
                         const StaticImage &image, const char *label) {
    // 解码失败（资源缺失/stb 解码失败）：告警后直接返回，界面用纯色兜底。
    if (!image.has_value()) {
        // 带上具体失败原因，便于判断是打包漏资源还是资源损坏。
        SPDLOG_WARN("未能加载{}，界面回退纯色背景 reason={}", label,
                    // 日志参数：图像错误枚举文本。
                    RoboGo::resource::ToString(image.error()));
        // 不继续上传。
        return;
    }
    // 解码成功但上传失败（显存不足/尺寸超限）：同样只告警。
    if (!platform_backend.UploadTexture(slot, *image)) {
        // 记录尺寸，便于排查是否为显存/尺寸问题。
        SPDLOG_ERROR("创建{}纹理失败 width={} height={}", label, image->width, image->height);
        // 不重试，界面保持纯色。
        return;
    }
    // 成功：记录尺寸，便于确认内嵌资源版本正确。
    SPDLOG_INFO("{}纹理已上传 width={} height={}", label, image->width, image->height);
}

}  // namespace

// 应用层命名空间：RunApplication 与它用到的类型都在这里。
namespace RoboGo::app {

// 视频模块别名，避免每处都写 RoboGo::video。
namespace video = RoboGo::video;

/**
 * @brief 应用主入口：启动自检 -> 初始化图形 -> 静态贴图 -> 后台服务 -> 主循环 -> 逆序清理。
 * @note 所有 GLFW/Vulkan/ImGui 调用都必须留在主线程，本函数即主线程的整个生命周期。
 * @return 0=正常退出；1=平台后端初始化失败；2=启动参数校验失败(codec/HEVC 参数集)。
 */
int RunApplication(platform::PlatformBackend &platform_backend, const LaunchOptions &options) {
    // 启动计时起点：后面用它统计"启动到后台服务就绪"的真实耗时。
    const auto main_start = SteadyClock::now();
    // 整个进程的第一条日志，用于在日志文件里切分不同次启动。
    SPDLOG_INFO("程序启动");
    // 独立作用域：只为了不把临时的 config_path 留在函数体里。
    {
        // 配置文件与可执行文件同目录；不存在属于正常情况（首次运行）。
        const std::filesystem::path config_path = RoboGo::app::ConfigFilePath();
        // 打印路径并标明是否存在，现场找不到配置时直接看这一行。
        SPDLOG_INFO("配置文件 {}（{}）", config_path.string(),
                    // 日志参数：配置文件状态描述文本。
                    std::filesystem::exists(config_path) ? "已存在" : "不存在，将使用默认值或旧版 config.ini");
    }

    // 雷达线上格式必须在 MQTT 分发前确定（下行解析器按该格式解释字节）。
    RoboGo::protocol::SetRadarWireFormat(options.radar_wire_format);
    // 命令行显式指定过格式时，把它持久化到配置，下次启动自动沿用。
    if (options.radar_wire_format_explicit &&
        // 保存失败只告警：本次进程仍按命令行值运行。
        !RoboGo::app::SaveConfiguredRadarWireFormat(RoboGo::protocol::ToString(options.radar_wire_format))) {
        // 提示"只对本次生效"，避免下次启动发现格式又变回去。
        SPDLOG_WARN("雷达线上格式保存失败，本次仅生效于当前进程");
    }

    // 解码模式与参数集预检失败属于参数错误，直接返回 2（不起窗口，避免现场黑屏）。
    if (!ValidateVideoStartup(options)) return 2;
    // 把最终生效的全部启动参数落一条日志。
    LogLaunchOptions(options);

    // 初始化平台后端：创建 GLFW 窗口、Vulkan 实例/设备/交换链与 ImGui 上下文。
    // 失败说明环境（显示服务/驱动）不可用，没有继续的意义。
    if (!platform_backend.Initialize(options.performance)) return 1;

    // 零拷贝策略默认 Auto：解析失败时也退回 Auto，不因配置写错而拒绝启动。
    video::ZeroCopyPolicy zero_copy_policy = video::ZeroCopyPolicy::Auto;
    // 解析配置文件/命令行里的字符串策略。
    if (!video::ParseZeroCopyPolicy(options.performance.video_zero_copy, zero_copy_policy)) {
        // 非法值按 Auto 处理，启动继续。
        zero_copy_policy = video::ZeroCopyPolicy::Auto;
    }
    // 当前版本只有 CPU RGBA 上传实现；明确发布回退原因，避免把"支持 CUDA 解码"误显示成零拷贝。
    perf::RecordZeroCopyStatus(video::ZeroCopyFallbackStatus(zero_copy_policy));

    // 注册"游戏输入捕获"回调：UI 层只持有回调，不直接依赖平台后端。
    // 捕获后端引用是安全的——后端由调用方在栈上创建，生命周期覆盖整个 RunApplication。
    set_game_input_capture_handler([&platform_backend](const bool enabled) {
        // enabled=true 锁定键鼠给游戏；false 退出比赛/失焦时把鼠标还给 UI。
        platform_backend.SetGameInputCapture(enabled);
    // lambda 结束：主程序订阅/发布适配闭包。
    });

    // 创建全局界面与业务状态（机器人状态、计时器、日志面板内容等），主循环内持续更新。
    State state = CreateInitialState();

    // 两张内嵌贴图都只是显示增强，任何一张失败都不影响比赛主流程。
    // 小地图底图：资源缺失或上传失败时界面回退纯色背景。
    UploadStaticTexture(platform_backend, TextureSlot::MiniMap,
                        // 注册嵌入资源：小地图纹理。
                        RoboGo::resource::LoadEmbeddedMapImage(), "小地图");
    // 地形分层叠加层：由场地高度掩膜上色而来，加载失败时只显示底图。
    UploadStaticTexture(platform_backend, TextureSlot::MiniMapTerrain,
                        // 注册嵌入资源：地形分层叠加纹理。
                        RoboGo::resource::LoadEmbeddedMapTerrainImage(), "地形分层");

    // 用作用域包住后台服务：退出主循环后先停线程再收尾，
    // 保证 MQTT/视频线程不会在图形资源释放之后还活着。
    {
        // 启动 IO 线程、MQTT 客户端、UDP 视频接收与解码等后台服务。
        BackgroundServices background_services(options);

        // 键鼠上报与渲染帧率解耦，固定周期发送（2027 协议上限 75Hz）。
        // 必须早于主循环启动、早于 background_services.Stop() 停止，否则会访问已析构的 MQTT 客户端。
        start_keyboard_mouse_publisher(background_services.mqtt_client());

        // 指标落盘默认关闭；开启后由后台线程写文件，主线程只按间隔提交快照。
        std::optional<perf::MetricsWriter> metrics_writer;
        // 只有配置显式开启时才创建写入器。
        if (options.performance.metrics_jsonl) {
            // 就地构造写入器：路径、单文件上限、轮转备份数都来自性能配置。
            metrics_writer.emplace(perf::MetricsWriterConfig{
                    // 指标配置字段：输出路径。
                    .path = options.performance.metrics_path,
                    // 指标配置字段：单文件字节上限。
                    .max_bytes = static_cast<std::uint64_t>(options.performance.metrics_max_bytes),
                    // 指标配置字段：备份文件数。
                    .backup_count = options.performance.metrics_backup_count});
            // 启动失败（目录不可写等）只告警，主流程照常跑。
            if (!metrics_writer->Start()) SPDLOG_WARN("性能指标落盘未启用，继续运行应用");
        }
        // 下一次写指标的绝对时刻：按配置间隔滚动推进。
        auto next_metrics_write = SteadyClock::now() +
                                  // 指标间隔配置参数。
                                  std::chrono::milliseconds(options.performance.metrics_interval_ms);

        // 最近一次成功上传纹理的时刻；min() 表示本次运行尚未收到帧，供断流判断使用。
        auto last_udp_frame_time = SteadyClock::time_point::min();

        // 统计从进程启动到后台服务就绪的真实耗时，用于对比不同机器的启动开销。
        SPDLOG_INFO("程序启动完成 startup_ms={}",
                    // 耗时计算参数续行：转为毫秒。
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                            // 耗时计算续行：主循环开始时刻。
                            SteadyClock::now() - main_start)
                            // 耗时计算续行：取整数计数。
                            .count());

        // 主循环顺序固定：收消息 -> 推进状态 -> 上报 -> 上传纹理 -> 绘制 -> 呈现，
        // 保证本帧界面看到的是本帧最新数据。ProcessEvents 返回 false（窗口关闭）即退出。
        while (platform_backend.ProcessEvents()) {
            // 整帧计时起点（事件泵之前），CPU/整帧耗时都以它为基准。
            const auto frame_start = SteadyClock::now();
            // 速率窗口每帧推进，与 F12 是否打开无关：面板刚打开时也已有完整的 1s/5s 历史。
            perf::TickRates(frame_start);
            // F12 性能浮层：只在非文本输入时响应，避免在输入框里打字误触。
            if (ImGui::IsKeyPressed(ImGuiKey_F12, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转浮层显示状态（下一次构建界面时生效）。
                perf::ToggleVisible();
            }

            // 消费 MQTT 下行消息：解析 protobuf 并写入 state（含事件日志、计时器等）。
            background_services.ProcessMessages(state);
            // 按时间推进界面/业务状态（计时器衰减、提示过期等）。
            UpdateState(state);
            // 刷新 CustomControl 待发快照；实际发送由键鼠上报线程按 ~71Hz 完成。
            RefreshCustomControlPayload(state);

            // 准备本帧：按需重建交换链；窗口最小化时返回 false，跳过渲染但仍继续主循环。
            if (!platform_backend.BeginFrame()) {
                // 跳过本帧渲染，下一轮继续
                continue;
            }


            // 取帧并上传；返回值是该帧的重组时刻，作为显示计数与帧龄的起点。
            const auto uploaded_video_reassembled_at = UploadLatestVideoFrames(
                    // 上传能力由平台后端提供。
                    platform_backend,
                    // 帧来源，同时负责把缓冲归还帧池。
                    background_services,
                    // 出参：成功取到帧时刷新，供断流判断。
                    last_udp_frame_time,
                    // 上传槽忙时的短等待预算（毫秒）。
                    options.performance.upload_wait_ms);
            // 帧池借出量长期接近上限说明解码/回收有积压，画面延迟会增大。
            perf::RecordVideoPool(background_services.VideoPoolInUse());

            // UDP 图传纹理句柄与原始像素尺寸。
            const TextureView udp_video_texture = platform_backend.GetTextureView(TextureSlot::UdpVideo);
            // 小地图底图纹理。
            const TextureView mini_map_texture = platform_backend.GetTextureView(TextureSlot::MiniMap);
            // 地形分层叠加层纹理。
            const TextureView terrain_texture = platform_backend.GetTextureView(TextureSlot::MiniMapTerrain);

            // I 键翻转 UDP 视频方向。TextureView 是轻量快照，纹理未就绪时界面据此显示占位。
            if (ImGui::IsKeyPressed(ImGuiKey_I, false) && !ImGui::GetIO().WantTextInput) {
                // 与界面按钮共用同一条处理路径。
                ToggleUdpVideoInversion(state, background_services);
            }
            // M 键切换地形分层。M 不在键鼠上报的 16 个键里，不会误发给机器人。
            if (ImGui::IsKeyPressed(ImGuiKey_M, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转小地图与指挥台地图共用的开关状态。
                toggle_terrain_overlay();
            }

            // 本帧统一时间基准：就绪判断与超时推进共用同一个 now，避免帧内多次取时导致判断不一致。
            const auto now = SteadyClock::now();

            // 指令回执超时推进（按 now 检查未收到回执的指令）。
            RoboGo::io::CommandService::Default().Tick();
            // 断链时把已有实时数据统一标记为失效，恢复连接后由新消息自动转回实时。
            if (background_services.mqtt_client().get_connection_state() !=
                // 参数续行：连接状态判断对象。
                RoboGo::io::MqttClient::ConnectionState::Connected) {
                // 标记所有实时字段失效，界面不再展示过期数据。
                state.timed.MarkAllLost();
            }

            // 重新计算 UDP 视频是否可显示：纹理就绪 + 收到过帧 + 未超时。
            const bool udp_video_display_ready = IsVideoDisplayReady(
                    // 纹理句柄与尺寸快照。
                    udp_video_texture,
                    // 最近一次成功出帧的时刻。
                    last_udp_frame_time,
                    // 断流判定阈值（250ms）。
                    kUdpVideoFallbackTimeout,
                    // 本帧统一时间基准。
                    now);

            // 界面是否请求切换视频方向（由按钮触发）。
            bool toggle_udp_video_inversion_requested = false;
            // 计时器只覆盖 ShowMainWindow 本身：若活到循环末尾会把 ImGui::Render 与
            // Present 的垂直同步等待一起算进来（实测虚高到 16.6ms）。
            {
                // 统计界面构建耗时（纯 CPU，不含 GPU 提交）。
                perf::ScopedTimer ui_timer(&perf::RecordUi);
                // 构建主界面：返回 true 表示界面按钮请求切换 UDP 视频方向。
                toggle_udp_video_inversion_requested = ShowMainWindow(
                        // 全局状态。
                        state,
                        // 供界面直接下发消息的 MQTT 客户端。
                        background_services.mqtt_client(),
                        // UDP 视频纹理句柄。
                        udp_video_texture.texture_ref,
                        // UDP 视频原始像素尺寸。
                        udp_video_texture.size,
                        // UDP 视频当前是否有可显示帧。
                        udp_video_display_ready,
                        // 当前是否按 180° 方向显示（用于按钮勾选态）。
                        background_services.IsUdpVideoInverted(),
                        // 小地图底图句柄。
                        mini_map_texture.texture_ref,
                        // 小地图底图尺寸。
                        mini_map_texture.size,
                        // 地形分层叠加层句柄。
                        terrain_texture.texture_ref,
                        // 地形分层叠加层尺寸。
                        terrain_texture.size);
            }
            // 界面按钮与 I 快捷键走同一条路径，保证日志与状态更新一致。
            if (toggle_udp_video_inversion_requested) {
                // 执行翻转并写系统日志。
                ToggleUdpVideoInversion(state, background_services);
            }

            // 采集本帧键鼠并写入原子状态；真正的 75Hz 限频发送由上报线程负责。
            update_keyboard_mouse_state(background_services.mqtt_client());

            // 把本帧记录的绘制命令编译成绘制数据（此前的界面构建都只是记录命令）。
            ImGui::Render();
            // 主线程纯 CPU 耗时：事件泵 -> 绘制数据生成，排除 RenderFrame 里的呈现等待。
            perf::RecordMainCpu(std::chrono::duration<double, std::milli>(
                                        // 参数续行：本帧耗时（毫秒计数值）。
                                        SteadyClock::now() - frame_start).count());

            // 提交绘制数据到 GPU 并呈现（内部含垂直同步等待）。
            platform_backend.RenderFrame(ImGui::GetDrawData());
            // 实测渲染帧率：RenderFrame 返回一次计一次；交换链过期时后端可能内部跳过提交。
            perf::RecordRenderedFrame();
            // 视频显示计数与帧龄以"本次上传的新帧走到 RenderFrame 之后"为准。
            if (uploaded_video_reassembled_at.has_value()) {
                // 同一纹理在后续帧重复绘制不重复计数；BeginFrame 跳过或上传失败时没有候选时刻。
                perf::RecordDisplayedFrame(*uploaded_video_reassembled_at);
            }

            // 整帧耗时 = 事件泵 -> Present 返回，即操作手实际感受到的"一帧有多久"。
            perf::RecordFrame(std::chrono::duration<double, std::milli>(
                                      // 参数续行：本帧耗时（毫秒计数值）。
                                      SteadyClock::now() - frame_start).count());
            // 队列积压持续 >2 说明解码侧产得比渲染侧消耗得快，画面延迟会越积越大。
            perf::RecordQueues(background_services.UdpVideoQueueDepth());
            // 按配置间隔提交指标快照；Snapshot 只在主线程读速率窗口，不能放到后台线程。
            if (options.performance.metrics_jsonl && SteadyClock::now() >= next_metrics_write) {
                // 提交当前快照，写入工作由 MetricsWriter 的后台线程完成。
                metrics_writer->Submit(perf::Snapshot());
                // 推进下一次写入时刻。
                next_metrics_write = SteadyClock::now() +
                                     // 指标间隔参数续行。
                                     std::chrono::milliseconds(options.performance.metrics_interval_ms);
            }
        }

        // 收尾顺序很关键：先停会周期性访问 MQTT 的线程，再释放图形资源，最后停网络。
        SPDLOG_INFO("开始执行图形资源清理");
        // 先停键鼠上报线程：它每 14ms 调用一次 publish，必须早于 MQTT 停止与客户端析构；该函数幂等。
        stop_keyboard_mouse_publisher();
        // 释放图形资源（纹理/设备/窗口）：此时已无渲染线程在使用它们。
        platform_backend.Shutdown();

        // 再停后台服务：纹理已释放，避免后台回调里再触发纹理上传。
        SPDLOG_INFO("开始关闭网络与后台线程");
        // 停止 IO 线程、MQTT 客户端与视频接收/解码线程。
        background_services.Stop();
        // 后台服务即将在本作用域末尾析构，此后不再有任何后台线程访问平台后端。
        SPDLOG_INFO("程序退出完成");
    }

    // 解除输入捕获回调：清空 std::function，避免它继续持有即将销毁的平台后端引用。
    set_game_input_capture_handler({});
    // 正常退出。
    return 0;
}

}  // namespace RoboGo::app
