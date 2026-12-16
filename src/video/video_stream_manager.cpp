// video_stream_manager.cpp：视频管线装配 —— 收包回调 → 分片队列 → 解码线程 → 帧回调。
//
// 线程边界：构造函数注册 UDP 回调（IO 线程执行，仅拷贝入队）并启动唯一的解码线程；
// 该线程串行执行重置请求、handle_once 与 HandleCompleteFrame，因此解码器状态无竞争。
// 生命周期：stop() 幂等，先停接收器再置标志、wake() 唤醒阻塞的队列等待，最后 join。
// asio 完整定义：构造 UDP receiver 时需要 io_context/endpoint 的实现。
#include <boost/asio.hpp>

// 本类声明及视频管线成员。
#include "video_stream_manager.hpp"
// 关键帧等待、解码错误等性能计数。
#include "app/perf_stats.hpp"
// 视频模块命名空间。
namespace RoboGo::video {
// 性能统计命名空间别名。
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
                                       boost::asio::ip::udp::endpoint endpoint,  // UDP 监听端点按值传入接收器。
                                       FrameCallback frame_callback,  // 解码输出回调随后移动给 VideoDecoder。
                                       const VideoDecoderConfig &decoder_config,  // 解码器配置以常量引用传入并复制保存。
                                       ResetCallback display_reset_callback)  // 显示重置回调按值传入，随后移动保存。
    : video_stream_receiver(io_context, endpoint,  // 首先构造 UDP 接收器并注册收包 lambda。
                            [this](const uint8_t *data, size_t size) {  // lambda 在 asio IO 线程执行，捕获管理器指针。
                                // IO 线程只把数据报复制入重组队列，不在此解析或解码。
                                video_shards_manager.on_receive_shard(data, size);
                            }),  // 结束接收器构造参数与收包回调。
      // frame_callback 移动进解码器；decoder_config 仍按值传入并由解码器复制。
      video_decoder(std::move(frame_callback), decoder_config),
      // 保存可选的显示重置通知。
      display_reset_callback_(std::move(display_reset_callback)) {
    // 记录监听地址、端口和启动 codec 模式。
    SPDLOG_INFO("创建视频流管理器 endpoint={}:{} codec={}",
                endpoint.address().to_string(), endpoint.port(),  // 日志输出监听 IP 与端口。
                ToString(decoder_config.codec_mode));  // 日志输出启动 codec 模式。
    // 固定模式构造失败时无法靠运行时探测其他格式，明确记录本次无 UDP 画面。
    // Auto 模式在探测前不可用属于预期状态，因此不在这里报启动错误。
    if (!video_decoder.is_available() && decoder_config.codec_mode != CodecMode::Auto) {
        SPDLOG_ERROR("视频解码器不可用：{}；本次运行无 UDP 画面，其余界面功能正常",  // 固定模式不可用时记录启动错误。
                     video_decoder.last_error());  // 把解码器保存的具体原因写入日志。
    }

    // 注册带重组完成时刻的 AU 回调；此时解码线程尚未启动，不存在并发访问回调。
    video_shards_manager.set_timed_frame_callback(
        [this](const std::vector<uint8_t> &frame, TimePoint completed_at) {  // 重组完成回调在解码线程同步执行。
            // 回调同步发生在 handle_once 内部，仍属解码线程，可直接使用 this 的成员。
            HandleCompleteFrame(frame, completed_at);
        });  // 完成带时间戳帧回调的注册。

    // 启动唯一的重组/解码线程；lambda 捕获 this，stop() 必须在对象析构前 join。
    decode_thread = std::thread([this]() {
        // 线程入口日志。
        SPDLOG_INFO("视频解码线程已启动");
        // relaxed 足以读取停止标志；线程唤醒与队列同步由无锁队列及 wake 哨兵负责。
        while (is_running.load(std::memory_order_relaxed)) {
            // 重置请求在当前实现里由解码线程自身在格式切换时置位；这里是唯一的执行点：
            // exchange 原子取走并清除请求，保证一次请求只执行一次 reset。
            if (reset_shards_requested_.exchange(false, std::memory_order_acq_rel)) {
                // 清空旧格式未完成帧、帧号窗口和队列中的残余数据报。
                video_shards_manager.reset();
                // 新格式需要重新经过恢复点门槛，旧的 stream_ready 不再有效。
                stream_ready = false;
                // 通知显示侧丢弃旧格式图像；回调可选。
                if (display_reset_callback_) display_reset_callback_();
            }
            // 阻塞等待下一个数据报；返回 false 仅表示收到 wake() 哨兵，即需要退出循环。
            if (!video_shards_manager.handle_once()) break;
        }
        // 线程正常退出日志；stop() 随后 join 并返回。
        SPDLOG_INFO("视频解码线程已退出");
    });  // 完成解码线程 lambda 与 std::thread 构造。
}

VideoStreamManager::~VideoStreamManager() {  // 析构函数定义：先停止并 join 解码线程。
    // 幂等停止接收并 join 解码线程，避免成员析构后线程仍访问 this。
    stop();
}

/**
 * @brief 处理一个重组完成的 AU：codec 判定、流就绪门槛与解码派发。
 * @param frame 完整 AU 字节；引用重组器的复用缓冲，仅本次调用内有效。
 * @param completed_at 该 AU 的重组完成时刻，透传给解码器用于帧龄统计。
 * @note 只在解码线程调用，内部不持锁。
 * @note 失败分支统一“丢弃当前 AU 并等下一个恢复点”，不做原地重试，
 *       避免坏帧反复污染参考链，同时保证解码线程不被卡住。
 */
void VideoStreamManager::HandleCompleteFrame(const std::vector<uint8_t> &frame,
                                             const TimePoint completed_at) {  // completed_at 由重组器生成并透传给解码器。
    // 对完整 AU 做无状态格式探测；证据不足时返回 Unknown。
    const VideoCodec detected = DetectCodec(frame);
    // 读取启动模式；固定模式不会因探测结果自动改变。
    const CodecMode mode = video_decoder.codec_mode();

    // Auto 模式负责首次选择与后续格式切换。
    if (mode == CodecMode::Auto) {
        // 每帧都探测，但只有结果确定（非 Unknown）且与当前 codec 不同才切换；
        // Unknown 一律维持现状，避免单帧误判导致解码器反复重建。
        if (detected != VideoCodec::Unknown && detected != video_decoder.codec()) {
            // 记录即将进行的解码器重建；分片/显示重置在确认非首次打开后执行。
            SPDLOG_INFO("探测到视频 codec={}，重置 parser/decoder/分片与显示队列",
                        ToString(detected));  // 日志输出本次探测到的目标 codec。
            // 区分“Auto 首次打开”和“已有解码器后的真实格式切换”。
            const bool was_unavailable = !video_decoder.is_available();
            // 尝试按探测结果打开解码器；失败时不改变 codec_mode，也不自动尝试其他猜测。
            if (!video_decoder.SetCodec(detected)) {
                // 记录具体能力或打开错误。
                SPDLOG_ERROR("探测到的 codec={} 无法启用：{}", ToString(detected),
                             video_decoder.last_error());  // 输出目标 codec 无法启用的具体原因。
                // 保持未就绪，后续 AU 仍可重新探测/尝试。
                stream_ready = false;
                // 累计一次解码流程错误。
                perf::AddVideoCounter(VideoCounter::DecodeErrors);
                // 当前 AU 不送入旧/空解码器。
                return;
            }
            // 此前已有可用解码器，现在探测到不同格式：需要清理旧格式残余。
            if (!was_unavailable) {
                // 真正的格式切换才清空分片；首个解码器打开时不能清掉正在处理的 AU。
                // 重置请求由解码线程在下一轮循环头部执行，避免在当前回调中清空正在遍历的 map。
                reset_shards_requested_.store(true, std::memory_order_release);
                // 新格式必须重新满足恢复点条件。
                stream_ready = false;
                // 立即通知显示侧清空旧格式帧；实际重组队列 reset 在下一轮执行。
                if (display_reset_callback_) display_reset_callback_();
                // 旧格式的缓存/参考链已失效，当前 AU 也不解码，从下一完整 AU 开始。
                return;
            }
        // 没有发生切换时，如果仍不知道格式或解码器不可用，本帧无法处理。
        } else if (video_decoder.codec() == VideoCodec::Unknown ||
                   !video_decoder.is_available()) {  // 或解码器仍不可用时，当前 AU 无法处理。
            // 探测不出结果且解码器还没打开：本帧无法解码，等下一帧重新判断。
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            // 丢弃当前 AU，不向 Unknown/不可用 context 发送。
            return;
        }
    }

    // 取得当前实际选择的 codec；Auto 成功首次打开后应等于 detected。
    const VideoCodec active = video_decoder.codec();
    // 固定模式下，只有探测结果明确且与配置不一致才拒绝；Unknown 不阻断，交给 decoder/parser。
    if (detected != VideoCodec::Unknown && detected != active && mode != CodecMode::Auto) {
        // 固定模式不自动切换；明确计数并等待用户/配置纠正，避免把 H264 当 HEVC 喂入。
        SPDLOG_WARN("码流疑似 {}，但当前固定 codec={}；丢弃该 AU（可用 --video-codec auto）",
                    ToString(detected), ToString(active));  // 日志同时给出疑似格式与当前固定格式。
        // 累计格式不匹配导致的解码错误。
        perf::AddVideoCounter(VideoCounter::DecodeErrors);
        // 标记等待恢复点，直到配置或码流恢复一致。
        video_decoder.SetWaitingKeyframe(true);
        // 不把当前 AU 送入错误的解码器。
        return;
    }

    // 先把码流内参数集交给解码器缓存：即使本 AU 随后因未就绪被丢弃，
    // 这些 VPS/SPS/PPS 仍可在后续解码器重建时复用。
    video_decoder.ObserveInBandParameterSets(frame);
    // 判断 AU 是否含可恢复起点（如 IDR/CRA、HEVC 参数集或 JPEG）。
    const bool random_access = IsRandomAccessPoint(frame, active);
    // stream_ready=false 时执行启动/重置后的恢复点门槛。
    if (!stream_ready) {
        // 晚启动时首个 AU 往往不是随机访问点（IDR/CRA）：即使有内嵌/外部参数集兜底，
        // 参考链也是断的，硬件解码会先输出若干垃圾帧（表现为启动瞬间整屏绿色）。
        // 因此统一等到第一个随机访问点再开始解码，宁可晚一个 GOP，也不显示错帧。
        if (!random_access) {
            perf::AddVideoCounter(VideoCounter::KeyframeWaits);
            // 同步解码器等待标志，供性能状态/UI 显示。
            video_decoder.SetWaitingKeyframe(true);
            // 当前 AU 不送入解码器。
            return;
        }
        // 找到恢复点：允许后续 AU 进入解码。
        const bool has_hevc_fallback = active == VideoCodec::Hevc &&
                                       video_decoder.has_hevc_fallback();
        stream_ready = true;
        // 清除解码器等待标志。
        video_decoder.SetWaitingKeyframe(false);
        // 记录就绪依据和 AU 大小，便于判断是关键帧起解还是参数集兜底起解。
        SPDLOG_INFO("视频流已就绪 codec={} frame_bytes={} random_access={} fallback_extradata={}",
                    ToString(active), frame.size(), random_access, has_hevc_fallback);  // 输出 codec、AU 大小及就绪判定依据。
    }

    // 派发完整 AU；completed_at 会透传给每个输出 AVFrame，作为解码/显示帧龄起点。
    video_decoder.decode_frame_at(frame, completed_at);
}

/**
 * @brief 停止视频管线：关闭接收器、唤醒并 join 解码线程。
 * @note 幂等；关闭 socket 会让接收协程以错误返回，因此无需额外通知机制。
 * @note 顺序不可调换：先停接收器防止继续入队，再置标志，最后 wake() 才能让阻塞在
 *       wait_dequeue 上的解码线程立即返回并退出循环。
 */
void VideoStreamManager::stop() {
    // 每次调用都记录停止请求；函数本身通过 joinable 检查保证重复调用安全。
    SPDLOG_INFO("收到视频流管理器停止请求");
    // 先关闭 UDP socket/接收协程，阻止停止过程中继续从 IO 线程入队新数据报。
    video_stream_receiver.stop();
    // 清除循环运行标志；即使线程刚完成一次 handle_once，也会在下一轮看到 false。
    is_running.store(false, std::memory_order_relaxed);
    // 投递空哨兵，把可能阻塞在 wait_dequeue 的解码线程立即唤醒。
    video_shards_manager.wake();
    // 仅在线程尚未 join 时等待其退出；join 返回后线程资源被回收。
    if (decode_thread.joinable()) decode_thread.join();
    // 停止完成；此后对象成员才可由析构流程安全销毁。
    SPDLOG_INFO("视频流管理器已停止");
}

}  // namespace RoboGo::video
