// video_stream_manager.cpp：视频管线装配 —— 收包回调 → 分片队列 → 解码线程 → 帧回调。
//
// 线程边界：构造函数注册 UDP 回调（IO 线程执行，仅拷贝入队）并启动唯一的解码线程；
// 该线程串行执行重置请求、handle_once 与 HandleCompleteFrame，因此解码器状态无竞争。
// 生命周期：stop() 幂等，先停接收器再置标志、wake() 唤醒阻塞的队列等待，最后 join。
#include <boost/asio.hpp>

#include "video_stream_manager.hpp"
#include "app/perf_stats.hpp"
namespace RoboGo::video {
namespace perf = RoboGo::app::perf;

/**
 * @brief 装配 UDP 接收器、分片重组器与解码器，并启动解码线程。
 * @param io_context 外部持有的 asio 执行上下文（与 MQTT 等共用 IO 线程）。
 * @param endpoint 图传监听地址与端口。
 * @param frame_callback 解码成功后的帧回调，在解码线程内同步调用。
 * @param decoder_config codec 模式、参数集兜底与软解线程数等启动配置。
 * @param display_reset_callback 格式切换/重组重置时通知显示侧丢弃旧帧；可为空。
 * @note 解码器不可用只记日志不抛异常：界面其余功能照常运行，只是没有 UDP 画面。
 */
VideoStreamManager::VideoStreamManager(boost::asio::io_context &io_context,
                                       boost::asio::ip::udp::endpoint endpoint,
                                       FrameCallback frame_callback,
                                       const VideoDecoderConfig &decoder_config,
                                       ResetCallback display_reset_callback)
    : video_stream_receiver(io_context, endpoint,
                            [this](const uint8_t *data, size_t size) {
                                video_shards_manager.on_receive_shard(data, size);
                            }),
      video_decoder(std::move(frame_callback), decoder_config),
      display_reset_callback_(std::move(display_reset_callback)) {
    SPDLOG_INFO("创建视频流管理器 endpoint={}:{} codec={}",
                endpoint.address().to_string(), endpoint.port(),
                ToString(decoder_config.codec_mode));
    if (!video_decoder.is_available() && decoder_config.codec_mode != CodecMode::Auto) {
        SPDLOG_ERROR("视频解码器不可用：{}；本次运行无 UDP 画面，其余界面功能正常",
                     video_decoder.last_error());
    }

    video_shards_manager.set_timed_frame_callback(
        [this](const std::vector<uint8_t> &frame, TimePoint completed_at) {
            // 回调同步发生在 handle_once 内部，仍属解码线程，可直接使用 this 的成员。
            HandleCompleteFrame(frame, completed_at);
        });

    decode_thread = std::thread([this]() {
        SPDLOG_INFO("视频解码线程已启动");
        while (is_running.load(std::memory_order_relaxed)) {
            // 重置请求在当前实现里由解码线程自身在格式切换时置位；这里是唯一的执行点：
            // 先清空待重组数据与显示侧状态，再继续消费队列，避免旧格式分片拼进新格式的 AU。
            if (reset_shards_requested_.exchange(false, std::memory_order_acq_rel)) {
                video_shards_manager.reset();
                stream_ready = false;
                if (display_reset_callback_) display_reset_callback_();
            }
            // 阻塞等待下一个数据报；返回 false 仅表示收到 wake() 哨兵，即需要退出循环。
            if (!video_shards_manager.handle_once()) break;
        }
        SPDLOG_INFO("视频解码线程已退出");
    });
}

VideoStreamManager::~VideoStreamManager() { stop(); }

/**
 * @brief 处理一个重组完成的 AU：codec 判定、流就绪门槛与解码派发。
 * @param frame 完整 AU 字节；引用重组器的复用缓冲，仅本次调用内有效。
 * @param completed_at 该 AU 的重组完成时刻，透传给解码器用于帧龄统计。
 * @note 只在解码线程调用，内部不持锁。
 * @note 失败分支统一“丢弃当前 AU 并等下一个恢复点”，不做原地重试，
 *       避免坏帧反复污染参考链，同时保证解码线程不被卡住。
 */
void VideoStreamManager::HandleCompleteFrame(const std::vector<uint8_t> &frame,
                                             const TimePoint completed_at) {
    const VideoCodec detected = DetectCodec(frame);
    const CodecMode mode = video_decoder.codec_mode();

    if (mode == CodecMode::Auto) {
        // 每帧都探测，但只有结果确定（非 Unknown）且与当前 codec 不同才切换；
        // Unknown 一律维持现状，避免单帧误判导致解码器反复重建。
        if (detected != VideoCodec::Unknown && detected != video_decoder.codec()) {
            SPDLOG_INFO("探测到视频 codec={}，重置 parser/decoder/分片与显示队列",
                        ToString(detected));
            const bool was_unavailable = !video_decoder.is_available();
            if (!video_decoder.SetCodec(detected)) {
                SPDLOG_ERROR("探测到的 codec={} 无法启用：{}", ToString(detected),
                             video_decoder.last_error());
                stream_ready = false;
                perf::AddVideoCounter(VideoCounter::DecodeErrors);
                return;
            }
            if (!was_unavailable) {
                // 真正的格式切换才清空分片；首个解码器打开时不能清掉正在处理的 AU。
                reset_shards_requested_.store(true, std::memory_order_release);
                stream_ready = false;
                if (display_reset_callback_) display_reset_callback_();
                // 旧格式的缓存/参考链已失效，从下一完整 AU 开始。
                return;
            }
        } else if (video_decoder.codec() == VideoCodec::Unknown ||
                   !video_decoder.is_available()) {
            // 探测不出结果且解码器还没打开：本帧无法解码，等下一帧重新判断。
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            return;
        }
    }

    const VideoCodec active = video_decoder.codec();
    if (detected != VideoCodec::Unknown && detected != active && mode != CodecMode::Auto) {
        // 固定模式不自动切换；明确计数并等待用户/配置纠正，避免把 H264 当 HEVC 喂入。
        SPDLOG_WARN("码流疑似 {}，但当前固定 codec={}；丢弃该 AU（可用 --video-codec auto）",
                    ToString(detected), ToString(active));
        perf::AddVideoCounter(VideoCounter::DecodeErrors);
        video_decoder.SetWaitingKeyframe(true);
        return;
    }

    // 先把码流内参数集交给解码器缓存：即使本 AU 随后因未就绪被丢弃，
    // 这些 VPS/SPS/PPS 仍可在后续解码器重建时复用。
    video_decoder.ObserveInBandParameterSets(frame);
    const bool random_access = IsRandomAccessPoint(frame, active);
    if (!stream_ready) {
        // 晚启动时首个 AU 往往不是随机访问点（IDR/CRA）：即使有内嵌/外部参数集兜底，
        // 参考链也是断的，硬件解码会先输出若干垃圾帧（表现为启动瞬间整屏绿色）。
        // 因此统一等到第一个随机访问点再开始解码，宁可晚一个 GOP，也不显示错帧。
        if (!random_access) {
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            video_decoder.SetWaitingKeyframe(true);
            return;
        }
        const bool has_hevc_fallback = active == VideoCodec::Hevc &&
                                       video_decoder.has_hevc_fallback();
        stream_ready = true;
        video_decoder.SetWaitingKeyframe(false);
        SPDLOG_INFO("视频流已就绪 codec={} frame_bytes={} random_access={} fallback_extradata={}",
                    ToString(active), frame.size(), random_access, has_hevc_fallback);
    }

    video_decoder.decode_frame_at(frame, completed_at);
}

/**
 * @brief 停止视频管线：关闭接收器、唤醒并 join 解码线程。
 * @note 幂等；关闭 socket 会让接收协程以错误返回，因此无需额外通知机制。
 * @note 顺序不可调换：先停接收器防止继续入队，再置标志，最后 wake() 才能让阻塞在
 *       wait_dequeue 上的解码线程立即返回并退出循环。
 */
void VideoStreamManager::stop() {
    SPDLOG_INFO("收到视频流管理器停止请求");
    video_stream_receiver.stop();
    is_running.store(false, std::memory_order_relaxed);
    video_shards_manager.wake();
    if (decode_thread.joinable()) decode_thread.join();
    SPDLOG_INFO("视频流管理器已停止");
}

}  // namespace RoboGo::video
