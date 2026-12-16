// video_stream_manager.hpp：串联 UDP、重组、codec 探测/解码，并独占解码线程。
//
// 线程模型：UDP 收包在 IO 线程（asio io_context），重组与解码在本类创建的单条
// decode_thread 上串行执行，因此 VideoDecoder/VideoShardsManager 的内部状态无需加锁。
// 跨线程入口只有 IO 线程的收包回调与 stop()；stop() 置标志后用 wake() 哨兵唤醒并 join。
// 所有权：解码出的 AVFrame 由解码器持有，仅在帧回调内有效，回调返回即 unref。
#pragma once

// UDP 接收器：绑定 asio endpoint，并把收到的数据报交给本类注册的回调。
#include "io/video_stream_receiver.hpp"
// FFmpeg 解码器、codec 配置及参数集管理。
#include "video/video_decoder.hpp"
// UDP 分片重组器、完成帧回调和队列唤醒机制。
#include "video/video_shards_manager.hpp"
// 预编译头：标准库、线程、原子变量、spdlog 等。
#include <pch.hpp>
// boost::asio::io_context 与 ip::udp::endpoint 的完整定义。
#include <boost/asio.hpp>

namespace RoboGo::video {

/**
 * @brief 视频管线门面：构造即开始收包并启动解码线程，析构等价于 stop()。
 * @note FrameCallback 在解码线程内同步调用，不能长时间阻塞，也不能跨回调保存 AVFrame。
 *       诊断 getter 可能被其他线程无锁调用，只用于 UI 展示，不能作为同步依据。
 */
class VideoStreamManager {
public:  // 公开生命周期、停止与诊断接口。
    // 复用重组器的稳态时钟时间点；该时刻表示 AU 重组完成，不是采集或编码时间。
    using TimePoint = VideoShardsManager::TimePoint;
    /**
     * @brief 解码帧回调类型。
     * @param frame 解码器内部 AVFrame，仅在回调期间有效；需要留存必须自行拷贝。
     * @param reassembled_at 对应压缩 AU 的重组完成时刻，用于端到端帧龄统计。
     */
    using FrameCallback = std::function<void(const AVFrame *frame, TimePoint reassembled_at)>;
    // 显示重置通知：codec 切换或分片窗口重置时回调，让显示侧丢弃旧帧、避免混用格式。
    using ResetCallback = std::function<void()>;

    /**
     * @brief 装配接收器、解码器和重组器，并启动唯一解码线程。
     * @param io_context 外部持有的 asio 执行上下文，UDP 接收协程在其 IO 线程运行。
     * @param endpoint 图传监听地址与端口，按值传入接收器。
     * @param frame_callback 解码输出回调，在解码线程同步执行。
     * @param decoder_config codec 模式、HEVC 参数集兜底和软解线程配置。
     * @param display_reset_callback 格式切换/重组重置时通知显示侧；可为空。
     * @note 解码器不可用不会抛异常，只记录错误；UDP 接收和解码线程仍会按构造流程启动。
     */
    explicit VideoStreamManager(boost::asio::io_context &io_context,
                                boost::asio::ip::udp::endpoint endpoint,  // UDP 监听端点按值传入。
                                FrameCallback frame_callback,  // 解码帧回调按值传入并移动给解码器。
                                const VideoDecoderConfig &decoder_config = {},  // 默认解码器配置由 {} 构造。
                                ResetCallback display_reset_callback = {});  // 显示重置回调默认为空。
    // 析构调用 stop()；必须保证 io_context/接收器回调不会在对象销毁后继续访问 this。
    ~VideoStreamManager();

    /**
     * @brief 幂等停止：关闭接收器 → 置运行标志 → wake() → join 解码线程。
     * @note 可重复调用；join 前检查 joinable，避免对已 join 的 std::thread 再次 join。
     */
    void stop();

    // 返回解码器当前是否可用；跨线程读取的是普通 bool，仅作近似诊断。
    [[nodiscard]] bool decoder_available() const { return video_decoder.is_available(); }
    // 返回最近解码错误文本引用；跨线程只应用于日志/UI 近似展示。
    [[nodiscard]] const std::string &decoder_error() const { return video_decoder.last_error(); }
    // 返回当前选择的 codec；Auto 探测前可能为 Unknown。
    [[nodiscard]] VideoCodec active_codec() const { return video_decoder.codec(); }
    // 返回启动配置中的 codec 模式，不随探测结果改变。
    [[nodiscard]] CodecMode codec_mode() const { return video_decoder.codec_mode(); }

private:  // 私有实现区：AU 处理与线程/管线成员。
    /**
     * @brief 处理一个重组完成的 AU：codec 探测、固定模式校验、恢复点门槛与解码派发。
     * @param frame 完整 AU，引用重组器的复用 full_frame，仅本次调用有效。
     * @param completed_at AU 重组完成时刻，透传给解码器和输出帧回调。
     * @note 只在解码线程调用；失败分支通常丢弃当前 AU 并等待恢复点，不做原地重试。
     */
    void HandleCompleteFrame(const std::vector<uint8_t> &frame, TimePoint completed_at);

    // 成员按声明顺序构造：接收器最先创建并注册捕获 this 的收包回调，因此回调应在
    // io_context 开始分发后才可能触发；随后构造 decoder、重组器和显示重置回调。
    io::VideoStreamReceiver video_stream_receiver;
    // FFmpeg 解码器；其状态只在解码线程（及构造/析构）访问。
    VideoDecoder video_decoder;
    // UDP 分片重组器；IO 线程只调用 on_receive_shard，重组状态由解码线程维护。
    VideoShardsManager video_shards_manager;
    // 唯一解码线程；由 stop() join，析构前必须已退出，否则 std::thread 析构会 terminate。
    std::thread decode_thread;
    // 是否已允许把后续 AU 送入解码器；只在解码线程读写，因此不需要原子。
    bool stream_ready = false;
    // 解码线程循环运行标志；stop() 置 false，线程在每轮开头以 relaxed 顺序读取。
    std::atomic<bool> is_running = true;
    // 重置请求标志：目前由解码线程在 Auto 格式切换时置位，回到循环头部 exchange 取走。
    std::atomic<bool> reset_shards_requested_ = false;
    // 显示重置回调，可为空；调用前必须判空，避免 std::bad_function_call。
    ResetCallback display_reset_callback_;
};

}  // namespace RoboGo::video
