// application.cpp：应用主循环——消费消息、更新状态、上传视频帧、绘制界面并提交渲染。

#include "app/application.hpp"

#include "app/background_services.hpp"
#include "config.hpp"
#include "custom_control_publisher.hpp"
#include "io/command_service.hpp"
#include "io/mqtt_client.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"
#include "main_window.hpp"
#include "metrics_writer.hpp"
#include "perf_stats.hpp"
#include "platform/platform_backend.hpp"
#include "protocol/radar_wire.hpp"
#include "resource/resources.hpp"
#include "video/video_decoder.hpp"
#include "video/video_types.hpp"
#include "video/zero_copy_status.hpp"

#include "imgui.h"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace {

using RoboGo::app::BackgroundServices;
using RoboGo::app::TextureSlot;
using RoboGo::app::TextureView;
namespace perf = RoboGo::app::perf;

/**
 * @brief 取出最新的 UDP 视频帧并上传为 GPU 纹理，同时记录最近出帧时间。
 * @param platform_backend 提供视频纹理上传能力的平台后端。
 * @param background_services 视频帧来源，上传后负责把缓冲归还帧池。
 * @param last_udp_frame_time 出参：成功取到视频帧时刷新，供断流超时判断。
 * @return 上传成功时返回该帧的重组时刻（可能为 epoch，表示缺少时标）；无新帧或上传失败返回 nullopt。
 * @note 2027 起只剩 UDP 一路图传（CustomByteBlock 解码链路已移除，其产物本就未上屏）。
 *       返回的时刻只代表“本帧上传了新画面”，是否计入显示 fps 由主循环在渲染提交后决定。
 */
// 负责实际上传纹理到 GPU
std::optional<std::chrono::steady_clock::time_point> UploadLatestVideoFrames(
        RoboGo::platform::PlatformBackend &platform_backend,
        // 帧来源
        BackgroundServices &background_services,
        // 出参：最近一次 UDP 出帧时刻
        std::chrono::steady_clock::time_point &last_udp_frame_time,
        // 时间线忙等待预算（毫秒），fence 回退不使用该值
        const double options_upload_wait_ms) {
    // 取最新 UDP 帧（非 const：上传完要把缓冲还回池）
    auto video_frame = background_services.TakeLatestVideoFrame();
    // 没有新画面：不刷新时间戳，也不产生显示计数候选
    if (!video_frame.has_value()) return std::nullopt;

    // 只要取到帧就说明接收链路仍在产出画面，刷新断流判断时间。
    last_udp_frame_time = std::chrono::steady_clock::now();
    // 保存重组时刻：video_frame 随后会被移动并归还，不能在函数外再访问它。
    const auto reassembled_at = video_frame->reassembled_at;
    RoboGo::platform::PlatformBackend::VideoUploadResult upload_result =
            RoboGo::platform::PlatformBackend::VideoUploadResult::Failed;
    {
        // 统计纹理上传耗时（不再含 GPU 等待）
        RoboGo::app::perf::ScopedTimer upload_timer(&RoboGo::app::perf::RecordUpload);
        // 上传到 UDP 视频纹理槽；时间线忙时会在配置预算内快速返回 Skipped。
        upload_result = platform_backend.UploadTexture(
                TextureSlot::UdpVideo, *video_frame, options_upload_wait_ms);
        if (upload_result == RoboGo::platform::PlatformBackend::VideoUploadResult::Failed) {
            // 上传失败记录尺寸，便于排查显存/尺寸问题
            SPDLOG_ERROR("创建UDP视频纹理失败 width={} height={}", video_frame->width, video_frame->height);
        }
    }
    // 像素缓冲归还帧池，下一帧直接复用；跳过的帧也必须归还。
    background_services.ReleaseUdpVideoFrame(std::move(*video_frame));
    if (upload_result == RoboGo::platform::PlatformBackend::VideoUploadResult::Skipped) {
        perf::AddUploadSkipped();
        return std::nullopt;
    }
    if (upload_result != RoboGo::platform::PlatformBackend::VideoUploadResult::Uploaded) {
        return std::nullopt;
    }
    return reassembled_at;
}

/**
 * @brief 判断某一路视频当前是否可正常显示。
 * @note 思路：纹理已就绪、曾收到过帧、且距最近一帧未超过超时阈值，三者同时满足才算"就绪"。
 */
// 纹理句柄与尺寸快照
[[nodiscard]] bool IsVideoDisplayReady(const TextureView &video_texture,
                                       // 最近出帧时刻(可能为 min() 表示从未收到)
                                       const std::chrono::steady_clock::time_point last_frame_time,
                                       // 无帧多久后判定不可用
                                       const std::chrono::steady_clock::duration fallback_timeout,
                                       // 本次判断的当前时刻
                                       const std::chrono::steady_clock::time_point now) {
    // 纹理句柄与尺寸有效
    return video_texture.IsReady()
           // 至少收到过一帧
           && last_frame_time != std::chrono::steady_clock::time_point::min()
           // 未超过无帧超时
           && (now - last_frame_time) <= fallback_timeout;
}

/**
 * @brief 切换 UDP 视频的 180° 显示方向，并记录日志。
 */
// 键鼠快捷键与界面按钮共用
void ToggleUdpVideoInversion(State &state, BackgroundServices &background_services) {
    // 取反当前开关
    const bool udp_video_inverted = !background_services.IsUdpVideoInverted();
    // 应用新开关
    background_services.SetUdpVideoInverted(udp_video_inverted);
    // 写系统日志
    AppendSystemLog(state,
                    // 0=普通信息
                    0,
                    // 按最终状态选择提示文案
                    udp_video_inverted
                            // 开启提示
                            ? "UDP 视频方向已切换为 180 度翻转显示。"
                            // 关闭提示
                            : "UDP 视频方向已切换为正常方向。");
}

}  // namespace

namespace RoboGo::app {

namespace video = RoboGo::video;

/**
 * @brief 应用主入口：初始化平台后端与后台服务，然后进入主渲染循环。
 * @note 执行顺序：打印/校验启动参数 -> 初始化窗口与图形设备 -> 注册输入捕获回调 -> 创建全局状态
 *       -> 上传静态纹理(小地图/地形层) -> 启动后台服务与键鼠上报线程 -> 每帧驱动主循环
 *       -> 退出后按"键鼠线程 -> 图形 -> 网络"的逆序清理。
 * @note 所有 GLFW/Vulkan/ImGui 调用都必须留在主线程，本函数即主线程的整个生命周期。
 * @return 0=正常退出；1=平台后端初始化失败；2=启动参数校验失败(codec/HEVC 参数集)。
 */
// 主线程：整个渲染循环都在此函数内
int RunApplication(platform::PlatformBackend &platform_backend, const LaunchOptions &options) {
    // 启动计时起点：后面用它统计"启动到后台服务就绪"的真实耗时。
    const auto main_start = std::chrono::steady_clock::now();
    // 整个进程的第一条日志，用于在日志文件里切分不同次启动。
    SPDLOG_INFO("程序启动");
    // 打印配置文件位置：配置与可执行文件同目录，现场找不到时直接看这一行。
    // 文件不存在属于正常情况（首次运行），随后会用默认值并预填登录面板。
    {
        const std::filesystem::path config_path = RoboGo::app::ConfigFilePath();
        SPDLOG_INFO("配置文件 {}（{}）", config_path.string(),
                    std::filesystem::exists(config_path) ? "已存在" : "不存在，将使用默认值或旧版 config.ini");
    }
    // 雷达线上格式必须在 MQTT 下发分发前确定（下行解析器按该格式解释字节）。
    // 命令行显式指定时持久化到配置，下次启动自动沿用；保存失败只告警，本次进程仍然生效。
    RoboGo::protocol::SetRadarWireFormat(options.radar_wire_format);
    if (options.radar_wire_format_explicit &&
        !RoboGo::app::SaveConfiguredRadarWireFormat(RoboGo::protocol::ToString(options.radar_wire_format))) {
        SPDLOG_WARN("雷达线上格式保存失败，本次仅生效于当前进程");
    }
    // 解码模式预检 ：确认启动参数里的 codec 组合在当前构建/硬件下可用。
    // 失败直接返回 2（参数错误），不进入图形初始化，避免起窗口后才在比赛现场黑屏。
    std::string codec_detail;
    if (!video::VideoDecoder::ValidateStartupMode(options.video_codec_mode, &codec_detail)) {
        SPDLOG_CRITICAL("启动 codec 检查失败：{}", codec_detail);
        return 2;
    }
    // HEVC 参数集文件预检：只在显式启用且给了路径时检查"能否读取并解析"。
    // 这里只验证可读性，真正的参数集在解码器初始化时再加载；失败同样按参数错误退出。
    if (options.hevc_param_sets && !options.hevc_param_sets_file.empty()) {
        std::vector<std::uint8_t> param_sets;
        std::string param_error;
        if (!video::VideoDecoder::ReadHevcParamSetsFile(
                options.hevc_param_sets_file, param_sets, param_error)) {
            SPDLOG_CRITICAL("{}", param_error);
            return 2;
        }
    }

    // 把最终生效的启动参数整体落一条日志：现场排障时先看这一行，能确认"到底以什么配置跑的"。
    SPDLOG_INFO("解析启动参数 mqtt_server={} video_port={} invert_udp_video={} capture={} "
                "video_codec={} video_threads={} hevc_param_sets={} hevc_param_sets_file={} radar_wire_format={}",
                options.mqtt_server, options.video_port, options.invert_udp_video,
                options.capture_mode, video::ToString(options.video_codec_mode),
                options.video_threads, options.hevc_param_sets,
                options.hevc_param_sets_file.empty() ? "(内嵌默认)" : options.hevc_param_sets_file,
                RoboGo::protocol::ToString(options.radar_wire_format));
    // 单独打印性能配置：现场对比不同机器时，必须能从日志确认槽数、水位和呈现模式。
    const auto &perf_config = options.performance;
    SPDLOG_INFO("性能配置 ring={} drop_watermark={} upload_wait_ms={} present={} min_images={} "
                "mqtt_capacity={} mqtt_frame_budget={} metrics_jsonl={} gpu_timestamps={} "
                "merge_upload={} zero_copy={}",
                perf_config.video_ring_size, perf_config.video_drop_watermark,
                perf_config.upload_wait_ms, perf_config.present_mode,
                perf_config.swapchain_min_images, perf_config.mqtt_queue_capacity,
                perf_config.mqtt_messages_per_frame, perf_config.metrics_jsonl,
                perf_config.gpu_timestamps, perf_config.merge_upload_render,
                perf_config.video_zero_copy);
    if (perf_config.merge_upload_render && !options.performance.gpu_timestamps) {
        SPDLOG_INFO("实验性上传合并已开启（fence 回退自动使用独立提交）");
    }
    // 打印拆分后的网络端点：mqtt_server 可能是一个整体字符串，这里展示实际连接用的 host/port。
    SPDLOG_INFO("网络端点已解析 mqtt_host={} mqtt_port={} video_port={}",
                // MQTT 服务器主机名
                options.mqtt_host,
                // MQTT 服务器端口
                options.mqtt_port,
                // 解析后的 UDP 视频端口
                options.parsed_video_port);
    // 串口（外接手柄）配置，便于现场核对波特率与缩放系数是否与手柄一致。
    SPDLOG_INFO("外接手柄 serial_port={} baud={} raw={} scale={}",
                // 空表示不启用
                options.serial_port.empty() ? "(未启用)" : options.serial_port,
                options.serial_baud,
                options.serial_raw,
                options.serial_scale);

    // 初始化平台后端：创建 GLFW 窗口、Vulkan 实例/设备/交换链与 ImGui 上下文。
    // 这一步失败说明环境（显示服务/驱动）不可用，没有继续的意义，直接返回 1。
    if (!platform_backend.Initialize(options.performance)) {
        // 初始化失败直接退出
        return 1;
    }
    // 当前版本只有 CPU RGBA 上传实现；明确发布回退原因，避免把“支持 CUDA 解码”误显示成零拷贝。
    video::ZeroCopyPolicy zero_copy_policy = video::ZeroCopyPolicy::Auto;
    if (!video::ParseZeroCopyPolicy(options.performance.video_zero_copy, zero_copy_policy)) {
        zero_copy_policy = video::ZeroCopyPolicy::Auto;
    }
    perf::RecordZeroCopyStatus(video::ZeroCopyFallbackStatus(zero_copy_policy));

    // 注册"游戏输入捕获"回调：UI 层只持有回调，不直接依赖平台后端。
    // 捕获后端引用是安全的——后端由调用方在栈上创建，生命周期覆盖整个 RunApplication。
    set_game_input_capture_handler([&platform_backend](const bool enabled) {
        // enabled=true：进入比赛模式，锁定键鼠给游戏；false：退出比赛/失焦，把鼠标还给 UI。
        platform_backend.SetGameInputCapture(enabled);
    });

    // 创建全局界面与业务状态（机器人状态、计时器、日志面板内容等），主循环内持续更新。
    State state = CreateInitialState();

    // 加载内嵌小地图 PNG 并上传为 GPU 纹理。
    // 返回 expected<DecodedImage, ImageDecodeError>：资源缺失或解码失败只告警，
    // 小地图会退化为纯色背景，不影响比赛主流程（图像资源问题不应阻断启动）。
    auto mini_map_image = RoboGo::resource::LoadEmbeddedMapImage();
    // 资源缺失/解码失败
    if (!mini_map_image.has_value()) {
        SPDLOG_WARN("未能加载内嵌小地图，将回退为纯色小地图背景 reason={}",
                    // 仅告警，不影响主流程
                    RoboGo::resource::ToString(mini_map_image.error()));
    // 解码成功：尝试上传为 MiniMap 槽位的静态纹理
    } else if (platform_backend.UploadTexture(TextureSlot::MiniMap, *mini_map_image)) {
        // 记录尺寸，便于确认内嵌资源版本正确
        SPDLOG_INFO("小地图纹理已上传 width={} height={}", mini_map_image->width, mini_map_image->height);
    // 加载成功但上传失败(显存不足/尺寸超限等)：同样只告警，界面回退纯色底图
    } else {
        // 记录失败时的尺寸，便于判断是否为显存/尺寸问题
        SPDLOG_ERROR("创建小地图纹理失败 width={} height={}", mini_map_image->width, mini_map_image->height);
    }

    // 地形分层叠加层：由 2027 场地高度掩膜上色而来（橙=高于 0.22m，蓝=0.15~0.22m，地面透明）。
    // 它只是显示增强，加载/上传失败都不影响主流程（小地图退化为纯底图）。
    auto terrain_image = RoboGo::resource::LoadEmbeddedMapTerrainImage();
    // 资源缺失/解码失败
    if (!terrain_image.has_value()) {
        SPDLOG_WARN("未能加载地形分层叠加层，小地图只显示底图 reason={}",
                    // 仅告警
                    RoboGo::resource::ToString(terrain_image.error()));
    // 解码成功：上传到 MiniMapTerrain 槽位
    } else if (platform_backend.UploadTexture(TextureSlot::MiniMapTerrain, *terrain_image)) {
        // 记录尺寸
        SPDLOG_INFO("地形分层纹理已上传 width={} height={}", terrain_image->width, terrain_image->height);
    // 上传失败：保持纯底图显示
    } else {
        // 记录失败
        SPDLOG_ERROR("创建地形分层纹理失败 width={} height={}", terrain_image->width, terrain_image->height);
    }

    // 用作用域包住后台服务：退出主循环后先停线程、再继续收尾，
    // 保证 MQTT/视频线程不会在 graphics 资源释放之后还活着。
    {
        // 启动 IO 线程、MQTT 客户端、视频接收与解码等后台服务
        BackgroundServices background_services(options);

        // 键鼠上报线程：与渲染帧率解耦，固定周期发送 KeyboardMouseControl（2027 协议上限 75Hz）。
        // 必须在这里启动（早于主循环），且在 background_services.Stop() 之前停止，
        // 否则线程可能访问已析构的 MQTT 客户端。
        start_keyboard_mouse_publisher(background_services.mqtt_client());

        // 指标落盘默认关闭；开启后由后台线程写文件，主线程每秒只复制一次快照。
        std::optional<perf::MetricsWriter> metrics_writer;
        if (options.performance.metrics_jsonl) {
            metrics_writer.emplace(perf::MetricsWriterConfig{
                    .path = options.performance.metrics_path,
                    .max_bytes = static_cast<std::uint64_t>(options.performance.metrics_max_bytes),
                    .backup_count = options.performance.metrics_backup_count});
            if (!metrics_writer->Start()) {
                SPDLOG_WARN("性能指标落盘未启用，继续运行应用");
            }
        }
        auto next_metrics_write = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(options.performance.metrics_interval_ms);

        // UDP 视频最近一次成功上传纹理的时刻；初值 min() 表示"本次运行尚未收到帧"，
        // 供 IsVideoDisplayReady 判断画面是否断流（超时后界面显示占位而非黑屏）。
        std::chrono::steady_clock::time_point last_udp_frame_time = std::chrono::steady_clock::time_point::min();

        // 统计从进程启动到后台服务就绪的真实耗时（毫秒），用于对比不同机器的启动开销。
        const auto startup_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - main_start)
                                        .count();
        // 记录启动耗时
        SPDLOG_INFO("程序启动完成 startup_ms={}", startup_ms);

        // 主循环：ProcessEvents 返回 false（窗口关闭）即退出。
        // 循环体顺序固定为"收消息 -> 推进状态 -> 上报 -> 上传纹理 -> 绘制 -> 呈现"，
        // 保证本帧界面看到的是本帧最新数据。
        while (platform_backend.ProcessEvents()) {  
            // 整帧计时起点（事件泵之前），供 CPU/整帧耗时统计使用。
            const auto frame_start = std::chrono::steady_clock::now();
            // 速率采样与 F12 是否打开无关：每帧推进一次，面板刚打开时也已有完整的 1s/5s 历史。
            perf::TickRates(frame_start);
            // F12 开关性能浮层：只在非文本输入时响应，避免在输入框里打字误触。
            if (ImGui::IsKeyPressed(ImGuiKey_F12, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转浮层显示状态
                perf::ToggleVisible();
            }
            // 消费 MQTT 下行消息：解析 protobuf 并写入 state（含事件日志、计时器等）。
            background_services.ProcessMessages(state);
            // 按时间推进界面/业务状态（计时器衰减、提示过期等）。
            UpdateState(state);
            // 到点则上报自定义控制：内部按 100ms 节流，避免每帧刷包。
            PublishCustomControlIfDue(state, background_services.mqtt_client());
            // 准备本帧：按需重建交换链；窗口最小化时返回 false，跳过渲染但仍继续主循环。
            if (!platform_backend.BeginFrame()) {
                // 跳过本帧渲染，下一轮继续
                continue;
            }

            // BeginFrame 成功后才取帧上传，避免窗口最小化时做无效转换/GPU 拷贝。
            // 返回本次成功上传帧的重组时刻；若上传跳过/失败则不产生显示计数。
            const auto uploaded_video_reassembled_at = UploadLatestVideoFrames(
                    platform_backend,
                    // 后台服务，用于获取视频帧
                    background_services,
                    // 最近一次 UDP 视频帧时间
                    last_udp_frame_time,
                    // 上传槽短等待预算
                    options.performance.upload_wait_ms);
            // 帧池借出量：长期接近队列上限说明解码/回收路径有积压，画面延迟会增大。
            perf::RecordVideoPool(background_services.VideoPoolInUse());

            // 获取三个纹理槽的视图（描述符句柄 + 像素尺寸），供界面直接绘制。
            // TextureView 是轻量快照：纹理未就绪时 IsReady() 为 false，界面据此显示占位。
            const TextureView udp_video_texture = platform_backend.GetTextureView(TextureSlot::UdpVideo);
            const TextureView mini_map_texture = platform_backend.GetTextureView(TextureSlot::MiniMap);
            const TextureView mini_map_terrain_texture = platform_backend.GetTextureView(TextureSlot::MiniMapTerrain);

            // 【2027 变更】英雄部署模式已删除，不再有"第二路主画面"的概念：主画面恒为 UDP 图传，
            // CustomByteBlock 解码链路已整体移除（产物本就未上屏），故现在只剩 UDP 一路。

            // I 键：切换 UDP 视频 180° 显示方向（键盘与界面按钮共用同一条处理路径）。
            // 输入框正在编辑时不抢键，避免打字误触发画面翻转。
            if (ImGui::IsKeyPressed(ImGuiKey_I, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转并写系统日志
                ToggleUdpVideoInversion(state, background_services);
            }
            // M 键：切换地图「地形分层」（小地图与指挥台地图共用同一份开关状态）。
            // M 不在键鼠上报的 16 个键里，不会误发给机器人；输入框编辑时不抢键。
            if (ImGui::IsKeyPressed(ImGuiKey_M, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转并记录日志
                toggle_terrain_overlay();
            }

            // 本帧统一时间基准：后续就绪判断、超时推进都用同一个 now，避免帧内多次取时导致判断不一致。
            const auto now = std::chrono::steady_clock::now();

            // 指令回执超时推进（按 now 检查未收到回执的指令）。
            // 断链时把已有实时数据统一标记为失效，恢复连接后由新消息自动转回实时，避免界面显示过期数据。
            RoboGo::io::CommandService::Default().Tick();
            if (background_services.mqtt_client().get_connection_state() !=
                RoboGo::io::MqttClient::ConnectionState::Connected) {
                state.timed.MarkAllLost();
            }

            // 重新计算 UDP 视频是否可显示：纹理就绪 + 收到过帧 + 未超时，三者同时满足。
            // 界面据此决定画实时画面还是"无信号"占位。
            const bool udp_video_display_ready = IsVideoDisplayReady(
                    // 纹理状态
                    udp_video_texture,
                    // 最近出帧时刻
                    last_udp_frame_time,
                    // 超时阈值
                    kUdpVideoFallbackTimeout,
                    // 当前时刻
                    now);
            // 绘制整个主界面；返回值表示界面内是否请求切换视频方向。
            // 注意：计时器必须包在独立作用域里，只覆盖 ShowMainWindow 本身。
            // 如果让它活到循环末尾，就会把 ImGui::Render 和 Present 的垂直同步等待也算进来（实测会虚高到 16.6ms）。
            // 界面是否请求切换视频方向
            bool toggle_udp_video_inversion_requested = false;
            {
                // 统计界面构建耗时
                RoboGo::app::perf::ScopedTimer ui_timer(&RoboGo::app::perf::RecordUi);
                // 构建主界面（纯 ImGui 调用，不涉及 GPU 提交）。
                // 返回 true 表示界面按钮请求切换 UDP 视频方向。
                toggle_udp_video_inversion_requested = ShowMainWindow(
                    // 全局状态
                    state,
                    // 供界面直接发送消息
                    background_services.mqtt_client(),
                    // UDP 纹理句柄
                    udp_video_texture.texture_ref,
                    // UDP 纹理尺寸
                    udp_video_texture.size,
                    // UDP 是否可显示
                    udp_video_display_ready,
                    // 当前显示方向开关
                    background_services.IsUdpVideoInverted(),
                    // 小地图纹理句柄
                    mini_map_texture.texture_ref,
                    // 小地图纹理尺寸
                    mini_map_texture.size,
                    // 地形分层叠加层句柄
                    mini_map_terrain_texture.texture_ref,
                    // 地形分层叠加层尺寸
                    mini_map_terrain_texture.size);
            }
            // 界面按钮请求切换方向：与 I 快捷键走同一条路径，保证日志与状态更新一致。
            if (toggle_udp_video_inversion_requested) {
                // 界面请求切换方向
                ToggleUdpVideoInversion(state, background_services);
            }

            // 采集本帧键鼠并写入原子状态；真正的 75Hz 限频发送由上报线程负责。
            update_keyboard_mouse_state(background_services.mqtt_client());

            // 把本帧所有 ImGui 绘制命令编译成绘制数据（此前的界面构建都只是记录命令）。
            ImGui::Render();
            // 主线程纯 CPU 耗时：事件泵 -> 绘制数据生成，排除 RenderFrame 里的 Present/垂直同步等待。
            perf::RecordMainCpu(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - frame_start).count());
            // 提交绘制数据到 GPU 并呈现到屏幕（内部含垂直同步等待）。
            platform_backend.RenderFrame(ImGui::GetDrawData());
            // 实测渲染帧率：每次 RenderFrame 调用返回后计一次。
            // 交换链过期时后端可能在内部跳过提交，因此该指标是主循环渲染调用帧率的近似值。
            perf::RecordRenderedFrame();
            // 视频显示计数与帧龄也以“本次上传的新帧走到 RenderFrame 之后”为准。
            // 同一纹理在后续帧重复绘制不重复计数；BeginFrame 跳过或上传失败时没有候选时刻。
            if (uploaded_video_reassembled_at.has_value()) {
                perf::RecordDisplayedFrame(*uploaded_video_reassembled_at);
            }

            // 整帧耗时 = 事件泵 -> Present 返回。这就是操作手实际感受到的"一帧有多久"。
            perf::RecordFrame(std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - frame_start).count());
            // 队列积压：持续 >2 说明解码侧产得比渲染侧消耗得快，画面延迟会越积越大。
            perf::RecordQueues(background_services.UdpVideoQueueDepth());
            // 按配置间隔提交指标；Snapshot 只在主线程读取速率窗口，不能放到后台线程。
            if (options.performance.metrics_jsonl && std::chrono::steady_clock::now() >= next_metrics_write) {
                metrics_writer->Submit(perf::Snapshot());
                next_metrics_write = std::chrono::steady_clock::now() +
                                     std::chrono::milliseconds(options.performance.metrics_interval_ms);
            }
        }  // 主循环结束

        // 进入收尾阶段：顺序很关键——先停会周期性访问 MQTT 的线程，再释放图形资源，最后停网络。
        SPDLOG_INFO("开始执行图形资源清理");
        // 先停键鼠上报线程：它每 14ms 调用一次 publish，必须早于 MQTT 停止与客户端析构。
        // 该函数幂等，重复调用安全。
        stop_keyboard_mouse_publisher();
        // 释放图形资源(纹理/设备/窗口)：此时已无渲染线程在使用它们。
        platform_backend.Shutdown();

        // 再停后台服务：纹理已释放，避免后台回调里再触发纹理上传。
        SPDLOG_INFO("开始关闭网络与后台线程");
        // 停止 IO 线程、MQTT 客户端与视频接收/解码线程
        background_services.Stop();
        // 后台服务即将在此作用域末尾析构，此后不再有任何后台线程访问平台后端。
        SPDLOG_INFO("程序退出完成");
    }  // 作用域结束(background_services 在此析构)

    // 解除输入捕获回调：清空 std::function，避免它继续持有已即将销毁的平台后端引用。
    set_game_input_capture_handler({});
    // 正常退出
    return 0;
}

}  // namespace RoboGo::app
