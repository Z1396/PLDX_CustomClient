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
#include "perf_stats.hpp"
#include "platform/platform_backend.hpp"
#include "protocol/radar_wire.hpp"
#include "resource/resources.hpp"
#include "video/video_decoder.hpp"
#include "video/video_types.hpp"

#include "imgui.h"

#include <chrono>
#include <string>
#include <vector>

namespace {

using RoboGo::app::BackgroundServices;
using RoboGo::app::TextureSlot;
using RoboGo::app::TextureView;
namespace perf = RoboGo::app::perf;

/**
 * @brief 取出最新的 UDP 视频帧并上传为 GPU 纹理，同时记录最近出帧时间。
 * @note 思路：2027 起只剩 UDP 一路图传（CustomByteBlock 解码链路已移除，其产物本就未上屏），故只需处理 UDP 帧；成功上传则刷新时间戳，供超时回退逻辑判断画面是否仍在刷新。
 */
// 负责实际上传纹理到 GPU
void UploadLatestVideoFrames(RoboGo::platform::PlatformBackend &platform_backend,
                             // 帧来源
                             BackgroundServices &background_services,
                             // 出参：最近一次 UDP 出帧时刻
                             std::chrono::steady_clock::time_point &last_udp_frame_time) {
    // 取最新 UDP 帧（非 const：上传完要把缓冲还回池）
    auto video_frame = background_services.TakeLatestVideoFrame();
    // 本帧有新画面才上传
    if (video_frame.has_value()) {
        // 刷新 UDP 出帧时间
        last_udp_frame_time = std::chrono::steady_clock::now();
        {
            // 统计纹理上传耗时（不再含 GPU 等待）
            RoboGo::app::perf::ScopedTimer upload_timer(&RoboGo::app::perf::RecordUpload);
            // 上传到 UDP 视频纹理槽
            if (!platform_backend.UploadTexture(TextureSlot::UdpVideo, *video_frame)) {
                // 上传失败记录尺寸，便于排查显存/尺寸问题
                SPDLOG_ERROR("创建UDP视频纹理失败 width={} height={}", video_frame->width, video_frame->height);
            }
        }
        // 像素缓冲归还帧池，下一帧直接复用
        background_services.ReleaseUdpVideoFrame(std::move(*video_frame));
    }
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
 * @brief 应用主入口，初始化平台后端与后台服务后进入主渲染循环。
 * @note 思路：初始化后端 -> 注册游戏输入捕获回调 -> 加载小地图纹理 -> 建立后台服务 ->每帧：消费消息/更新状态/上报控制/上传视频纹理 -> 绘制界面 -> 提交渲染；退出循环后清理图形与网络资源。
 * @return 0 表示正常退出，1 表示平台初始化失败。
 */
// 主线程：整个渲染循环都在此函数内
int RunApplication(platform::PlatformBackend &platform_backend, const LaunchOptions &options) {
    // 记录启动时刻(用于统计耗时)
    const auto main_start = std::chrono::steady_clock::now();
    // 第一条日志，便于在日志里定位一次启动
    SPDLOG_INFO("程序启动");
    // 雷达线上格式在 MQTT 下发分发前确定；命令行显式指定时持久化，方便下次启动沿用。
    RoboGo::protocol::SetRadarWireFormat(options.radar_wire_format);
    if (options.radar_wire_format_explicit &&
        !RoboGo::app::SaveConfiguredRadarWireFormat(RoboGo::protocol::ToString(options.radar_wire_format))) {
        SPDLOG_WARN("雷达线上格式保存失败，本次仅生效于当前进程");
    }
    // 打印解析后的启动参数，便于排查配置问题。
    std::string codec_detail;
    if (!video::VideoDecoder::ValidateStartupMode(options.video_codec_mode, &codec_detail)) {
        SPDLOG_CRITICAL("启动 codec 检查失败：{}", codec_detail);
        return 2;
    }
    if (options.hevc_param_sets && !options.hevc_param_sets_file.empty()) {
        std::vector<std::uint8_t> param_sets;
        std::string param_error;
        if (!video::VideoDecoder::ReadHevcParamSetsFile(
                options.hevc_param_sets_file, param_sets, param_error)) {
            SPDLOG_CRITICAL("{}", param_error);
            return 2;
        }
    }

    SPDLOG_INFO("解析启动参数 mqtt_server={} video_port={} invert_udp_video={} capture={} "
                "video_codec={} video_threads={} hevc_param_sets={} hevc_param_sets_file={} radar_wire_format={}",
                options.mqtt_server, options.video_port, options.invert_udp_video,
                options.capture_mode, video::ToString(options.video_codec_mode),
                options.video_threads, options.hevc_param_sets,
                options.hevc_param_sets_file.empty() ? "(内嵌默认)" : options.hevc_param_sets_file,
                RoboGo::protocol::ToString(options.radar_wire_format));
    // 解析后的端点
    SPDLOG_INFO("网络端点已解析 mqtt_host={} mqtt_port={} video_port={}",
                // MQTT 服务器主机名
                options.mqtt_host,
                // MQTT 服务器端口
                options.mqtt_port,
                // 解析后的 UDP 视频端口
                options.parsed_video_port);
    // 串口配置，便于现场核对
    SPDLOG_INFO("外接手柄 serial_port={} baud={} raw={} scale={}",
                // 空表示不启用
                options.serial_port.empty() ? "(未启用)" : options.serial_port,
                options.serial_baud,
                options.serial_raw,
                options.serial_scale);

    // 初始化窗口/图形设备/ImGui
    if (!platform_backend.Initialize()) {
        // 初始化失败直接退出
        return 1;
    }

    // 注册"游戏输入捕获"回调，使 UI 层可请求锁定/释放鼠标键盘。
    // 捕获后端引用：后端在主线程存活于整个函数作用域
    set_game_input_capture_handler([&platform_backend](const bool enabled) {
        // 调用平台后端设置游戏输入捕获状态
        // enabled=true 锁定输入给游戏，false 释放给 UI
        platform_backend.SetGameInputCapture(enabled);
    });

    // 创建全局界面/数据状态
    State state = CreateInitialState();

    // 加载内嵌小地图 PNG 并上传为纹理；失败时回退为纯色背景(不致命)。
    // expected<DecodedImage, ImageDecodeError>
    auto mini_map_image = RoboGo::resource::LoadEmbeddedMapImage();
    // 资源缺失/解码失败
    if (!mini_map_image.has_value()) {
        SPDLOG_WARN("未能加载内嵌小地图，将回退为纯色小地图背景 reason={}",
                    // 仅告警，不影响主流程
                    RoboGo::resource::ToString(mini_map_image.error()));
    } else if
    // 小地图加载成功：尝试上传纹理
    // 尝试上传小地图纹理
    // 如果上传成功，记录日志
    (platform_backend.UploadTexture(TextureSlot::MiniMap, *mini_map_image)) {
        // 记录尺寸，便于确认资源正确
        SPDLOG_INFO("小地图纹理已上传 width={} height={}", mini_map_image->width, mini_map_image->height);
    // 加载成功但上传失败(显存/尺寸超限等)
    } else {
        // 记录失败原因相关尺寸
        SPDLOG_ERROR("创建小地图纹理失败 width={} height={}", mini_map_image->width, mini_map_image->height);
    }

    // 地形分层叠加层：由 2027 场地高度掩膜上色而来（橙=高于 0.22m，蓝=0.15~0.22m，地面透明）。
    // 只是显示增强，加载失败不影响主流程（小地图退化为纯底图）。
    // 解码内嵌叠加层
    auto terrain_image = RoboGo::resource::LoadEmbeddedMapTerrainImage();
    // 资源缺失/解码失败
    if (!terrain_image.has_value()) {
        SPDLOG_WARN("未能加载地形分层叠加层，小地图只显示底图 reason={}",
                    // 仅告警
                    RoboGo::resource::ToString(terrain_image.error()));
    // 上传纹理
    } else if (platform_backend.UploadTexture(TextureSlot::MiniMapTerrain, *terrain_image)) {
        // 记录尺寸
        SPDLOG_INFO("地形分层纹理已上传 width={} height={}", terrain_image->width, terrain_image->height);
    // 上传失败
    } else {
        // 记录失败
        SPDLOG_ERROR("创建地形分层纹理失败 width={} height={}", terrain_image->width, terrain_image->height);
    }

    // 作用域块
    {
        // 用作用域包裹后台服务，保证退出时先析构(停止线程)再继续收尾
        // 启动 IO 线程、MQTT、视频流等
        BackgroundServices background_services(options);

        // 键鼠上报线程：与渲染帧率解耦，固定周期发送 KeyboardMouseControl（2027 协议上限 75Hz）。
        // 必须在这里启动（早于主循环）且在 background_services.Stop() 之前停止，保证线程不会用到已析构的客户端。
        start_keyboard_mouse_publisher(background_services.mqtt_client());

        // 记录 UDP 视频最近一次出帧的时间，初值 min() 表示"尚未收到帧"。
        // UDP 从未收到帧
        std::chrono::steady_clock::time_point last_udp_frame_time = std::chrono::steady_clock::time_point::min();

        // 统计从启动到后台服务就绪的耗时。
        // 转毫秒
        const auto startup_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        // 当前时刻减去启动时刻
                                        std::chrono::steady_clock::now() - main_start)
                                        // 取整数值
                                        .count();
        // 记录启动耗时
        SPDLOG_INFO("程序启动完成 startup_ms={}", startup_ms);

        // 主循环：如果遇到窗口关闭消息（比如用户点击关闭按钮），标记应关闭，退出循环。
        while (platform_backend.ProcessEvents()) {  
            // 整帧计时起点
            const auto frame_start = std::chrono::steady_clock::now();
            // F12 开关性能浮层：只在非文本输入时响应，避免在输入框里打字误触。
            if (ImGui::IsKeyPressed(ImGuiKey_F12, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转浮层显示状态
                perf::ToggleVisible();
            }
            // 消费 MQTT 下行消息
            background_services.ProcessMessages(state);
            // 按时间推进界面/业务状态
            UpdateState(state);
            // 到点则上报自定义控制
            PublishCustomControlIfDue(state, background_services.mqtt_client());
            // 上传 UDP 视频的最新帧
            UploadLatestVideoFrames(platform_backend,
                                    // 后台服务，用于获取视频帧
                                    background_services,
                                    // 最近一次 UDP 视频帧时间
                                    last_udp_frame_time);
            // 帧池借出量：长期接近队列上限说明回收路径有积压
            perf::RecordVideoPool(background_services.VideoPoolInUse());

            // 准备本帧(窗口最小化等可跳过)
            if (!platform_backend.BeginFrame()) {
                // 跳过本帧渲染，下一轮继续
                continue;
            }

            // 获取三个纹理槽的视图(句柄 + 尺寸)，交给界面绘制使用。
            // UDP 视频纹理视图
            const TextureView udp_video_texture = platform_backend.GetTextureView(TextureSlot::UdpVideo);
            // 小地图纹理视图
            const TextureView mini_map_texture = platform_backend.GetTextureView(TextureSlot::MiniMap);
            // 地形分层叠加层视图
            const TextureView mini_map_terrain_texture = platform_backend.GetTextureView(TextureSlot::MiniMapTerrain);

            // 【2027 变更】英雄部署模式已删除，不再有"第二路主画面"的概念：主画面恒为 UDP 图传，
            // CustomByteBlock 解码链路已整体移除（产物本就未上屏），故现在只剩 UDP 一路。

            // 按 I 键(且非文本输入)切换 UDP 视频 180° 显示方向。
            // 避免在输入框里打字时误触发
            if (ImGui::IsKeyPressed(ImGuiKey_I, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转并记录日志
                ToggleUdpVideoInversion(state, background_services);
            }
            // 按 M 键切换地图「地形分层」（小地图与指挥台共用）。M 不在键鼠上报的 16 个键里，不会误发给机器人。
            // 输入框打字时不抢键
            if (ImGui::IsKeyPressed(ImGuiKey_M, false) && !ImGui::GetIO().WantTextInput) {
                // 翻转并记录日志
                toggle_terrain_overlay();
            }

            // 本帧统一时间基准
            const auto now = std::chrono::steady_clock::now();

            // 指令回执超时推进；断链时把已有数据标记为失效，恢复后由新消息自动转回实时。
            RoboGo::io::CommandService::Default().Tick();
            if (background_services.mqtt_client().get_connection_state() !=
                RoboGo::io::MqttClient::ConnectionState::Connected) {
                state.timed.MarkAllLost();
            }

            // 为绘制重新计算 UDP 视频的就绪状态(供界面决定占位/提示)。
            // UDP 是否有画面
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
                // 返回 true 表示界面按钮点了"切换方向"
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
            // 界面请求切换
            if (toggle_udp_video_inversion_requested) {
                // 界面请求切换方向
                ToggleUdpVideoInversion(state, background_services);
            }

            // 采集并上报键鼠(75Hz 限频)
            update_keyboard_mouse_state(background_services.mqtt_client());

            // 生成 ImGui 绘制数据
            ImGui::Render();
            // 主线程纯 CPU 耗时：事件泵 -> 绘制数据生成，排除 RenderFrame 里的 Present/垂直同步等待。
            perf::RecordMainCpu(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - frame_start).count());
            // 提交到屏幕
            platform_backend.RenderFrame(ImGui::GetDrawData());

            // 整帧耗时 = 事件泵 -> Present 返回。这就是操作手实际感受到的"一帧有多久"。
            perf::RecordFrame(std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - frame_start).count());
            // 队列积压：持续 >2 说明解码侧产得比渲染侧消耗得快，画面延迟会越积越大。
            perf::RecordQueues(background_services.UdpVideoQueueDepth());
        }  // 主循环结束

        // 进入收尾阶段
        SPDLOG_INFO("开始执行图形资源清理");
        // 先停键鼠上报线程：它每 14ms 会调用一次 mqtt_client.publish，必须早于 MQTT 停止/客户端析构。
        // 幂等，重复调用安全
        stop_keyboard_mouse_publisher();
        // 先释放图形资源(纹理/设备/窗口)
        platform_backend.Shutdown();

        // 再停后台服务：此时纹理已释放，避免回调里再上传纹理
        SPDLOG_INFO("开始关闭网络与后台线程");
        // 停止网络与后台线程
        background_services.Stop();
        // 作用域即将结束，后台服务析构
        SPDLOG_INFO("程序退出完成");
    }  // 作用域结束(background_services 在此析构)

    // 解除输入捕获回调
    set_game_input_capture_handler({});
    // 正常退出
    return 0;
}

}  // namespace RoboGo::app
