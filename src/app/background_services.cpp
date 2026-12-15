// background_services.cpp：IO 线程、MQTT、UDP 视频与串口手柄的启动/停止与数据搬运。

#include "app/background_services.hpp"

#include <boost/asio.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
}
#include <pthread.h>
#include <readerwriterqueue.h>

#include "app/serial_bridge.hpp"
#include "app/video_flow_policy.hpp"
#include "app/video_frame_converter.hpp"
#include "io/command_actions.hpp"
#include "io/command_service.hpp"
#include "io/mqtt_client.hpp"
#include "io/mqtt_message_queue.hpp"
#include "io/serial_controller.hpp"
#include "logging/logging.hpp"
#include "main_window.hpp"
#include "perf_stats.hpp"
#include "video/video_stream_manager.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace RoboGo::app {

// 无界 MQTT 队列已由 MqttMessageQueue 的有界容量替代；视频队列仍固定最多 4 帧。
// 视频每帧约 8MB，上限用于防止拖窗口时解码线程无限堆积。
constexpr std::size_t kMaxQueuedVideoFrames = 4;

// BackgroundServices —— 汇总所有后台线程与网络/视频服务：
// IO 线程(Asio)、MQTT 客户端、UDP 视频流管理器，以及串口控制器；
// 主线程通过本类取出消息与最新视频帧。
// 线程模型：
//   · 主线程：ProcessMessages / TakeLatestVideoFrame / ReleaseUdpVideoFrame / 查询类接口；
//   · IO 线程：MQTT 下行回调（只入队）、串口帧回调（解码成键鼠注入）；
//   · 视频 IO + 解码线程：UDP 收包、重组、解码与 RGBA 转换，结果入视频帧队列；
//   · 自测线程：仅 --video-test 时存在，按 60fps 向同一队列灌合成帧。
// 生命周期与 RunApplication 中的作用域块绑定，退出时析构即停服
struct BackgroundServices::Impl {
// 构造初始化各组件，之后由主循环调用 ProcessMessages / TakeLatestVideoFrame 等接口
public:
    /**
     * @brief 构造后台服务，按启动选项初始化各组件并启动 IO 线程。
     * @note 思路：成员初始化列表中依次构造转换器、MQTT 客户端、视频流管理器、串口控制器，最后创建一个专用线程运行 Asio io_context。
     */
    // explicit：防止 LaunchOptions 被隐式转换
    explicit Impl(const LaunchOptions &options)
        // 图传方向开关：从启动参数取初值，绘制时统一按它翻转 UV
        :
            udp_video_inverted_(options.invert_udp_video),
            video_drop_watermark_(static_cast<std::size_t>(options.performance.video_drop_watermark)),
            message_queue_(static_cast<std::size_t>(options.performance.mqtt_queue_capacity)),
            mqtt_messages_per_frame_(static_cast<std::size_t>(options.performance.mqtt_messages_per_frame)),
            // UDP 帧转换器：YUV->RGBA 与像素缓冲池
            udp_frame_converter_(),
            // 有界帧队列引用转换器回收缓冲，容量与旧队列上限一致。
            video_frame_queue_(udp_frame_converter_, kMaxQueuedVideoFrames),
            // MQTT 客户端：连接裁判系统；收到消息时投递到主线程消息队列。
            // 共用本类的 io_context
            mqtt_client_(io_context_,
                        // 解析后的 broker 主机
                        options.mqtt_host,
                        // 解析后的 broker 端口
                        options.mqtt_port,
                        // 下行报文回调(在 IO 线程执行)
                        [this](const std::string &topic, const std::string &payload) {
                            // RobotPathPlanInfo 是触发式完整路径，中间计划也可能有意义，不参与覆盖。
                            const bool coalescible = topic == "RobotPosition";
                            if (!message_queue_.Enqueue({topic, payload}, coalescible)) {
                                SPDLOG_DEBUG("MQTT 下行队列已停止，拒绝 topic={}", topic);
                            }
                        },
                        // 下行订阅 QoS1；--mqtt-qos0 回退
                        options.mqtt_subscribe_qos1),
                        
            // UDP 视频流管理器：绑定 0.0.0.0:video_port 接收图传；每解出一帧调用回调。
            // 使用独立的 video_io_context_，避免图传突发占满 MQTT 的 IO 线程。
            // 视频专用执行器，与 MQTT 隔离
            video_stream_manager_(video_io_context_,
                                    boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v4(), options.parsed_video_port),
                                    [this](const AVFrame *frame,
                                           std::chrono::steady_clock::time_point reassembled_at) {
                // 队列已经超过高水位时，后续帧大概率会在显示前被“只取最新”丢掉。
                // 在昂贵的 YUV→RGBA 与 8MB 拷贝之前丢帧；这里不触碰解码器状态或参数集。
                if (ShouldDropBeforeConvert(video_frame_queue_.depth(),
                                            video_drop_watermark_)) {
                    perf::AddPreconvertDropped();
                    perf::AddDroppedFrame();
                    return;
                }
                auto video_frame = udp_frame_converter_.Convert(frame);
                if (video_frame.has_value()) {
                    video_frame->reassembled_at = reassembled_at;
                    perf::RecordVideoSize(video_frame->width, video_frame->height);
                    PushUdpVideoFrame(std::move(*video_frame));
                } else {
                    perf::AddVideoCounter(video::VideoCounter::DecodeErrors);
                    SPDLOG_ERROR("UDP 视频帧转换失败 reason={} format={} width={} height={}",
                                ToString(video_frame.error()),
                                frame != nullptr ? frame->format : -1,
                                frame != nullptr ? frame->width : 0,
                                frame != nullptr ? frame->height : 0);
                }
            }, [&options]() {
                video::VideoDecoderConfig config;
                config.codec_mode = options.video_codec_mode;
                config.use_builtin_hevc_param_sets = options.hevc_param_sets;
                config.hevc_param_sets_file = options.hevc_param_sets_file;
                config.software_threads = options.video_threads;
                return config;
            }(), [this]() { ClearVideoFrameQueue(); }),

            // 外接 RS232 手柄：2027 规则下它只能作为本终端的输入外设，
            // 因此这里读的是队伍私有串口，不走官方任何控制器链路。
            // 端口为空时构造出来但不会 Start()，对未接手柄的现场零影响。
            // 与 MQTT/UDP 共用同一个执行上下文
            serial_controller_(io_context_,
                               // 端口名（空表示未配置）
                               options.serial_port,
                               // 波特率
                               options.serial_baud,
                               // 是否只打印原始帧
                               [serial_raw = options.serial_raw,
                                // 满杆像素速度
                                serial_scale = options.serial_scale](
                                       // IO 线程回调
                                       const RoboGo::io::referee::Frame &frame) {
                                   // 解码并注入键鼠
                                   HandleControllerFrame(frame, serial_raw, serial_scale);
                               }),

            // IO 线程：运行 Asio 事件循环，承接 MQTT 与串口的异步操作。
            // 新线程入口：整个 IO 线程都跑在 io_context_.run() 里
            io_thread_([this]() {
                // 便于 top -H / perf 定位线程
                (void)pthread_setname_np(pthread_self(), "robogo-io");
                char actual_name[16] = {};
                pthread_getname_np(pthread_self(), actual_name, sizeof(actual_name));
                // 标记后台线程就绪
                SPDLOG_INFO("IO线程已启动 name={}", actual_name);
                // 阻塞运行，直到 io_context_.stop()
                io_context_.run();
                // 说明 stop() 已生效，线程即将结束
                SPDLOG_INFO("IO线程已退出");
            // IO 线程 lambda 结束
            }),

            // 视频 IO 线程：独立运行 UDP 收包协程，隔离图传突发对 MQTT 的影响。
            video_io_thread_([this]() {
                // 线程名最长 15 字符
                (void)pthread_setname_np(pthread_self(), "robogo-video-io");
                char actual_name[16] = {};
                pthread_getname_np(pthread_self(), actual_name, sizeof(actual_name));
                SPDLOG_INFO("视频IO线程已启动 name={}", actual_name);
                video_io_context_.run();
                SPDLOG_INFO("视频IO线程已退出");
            }),

            // 初始化列表最后一项：是否启用合成视频源
            video_test_enabled_(options.video_test)
            {  
                // 开发自检模式：没有图传时用合成画面验证整条链路
                if (video_test_enabled_) {
                    SPDLOG_INFO("合成视频源已启用 --video-test（仅用于自检，比赛请勿开启）");
                    // 独立线程按 60fps 产帧
                    video_test_thread_ = std::thread([this]() { RunVideoTestSource(); });
                }
                // 配置了外接手柄才启动串口
                if (!options.serial_port.empty()) {
                    // --serial-raw：连传输层原始字节一起打出来
                    if (options.serial_raw) {
                        serial_controller_.EnableRawByteLog(true);
                    }
                    // 打开端口并投递第一次异步读
                    serial_controller_.Start();
                } else {
                    SPDLOG_INFO("未配置外接串口手柄（如需启用：--serial /dev/ttyUSB0）");
                }
                // 所有成员构造完成后再绑定指令服务与 UI 动作门面；退出时在 Stop() 中先 Unbind。
                RoboGo::io::CommandActions::Default().Bind(&mqtt_client_);
                RoboGo::io::CommandService::Default().Bind(
                        [this]() {
                            return mqtt_client_.get_connection_state() ==
                                   RoboGo::io::MqttClient::ConnectionState::Connected;
                        },
                        [this](std::string topic, std::string payload) {
                            mqtt_client_.publish(topic, payload);
                        });
            }  // 构造函数结束(全部工作在初始化列表中完成)

    /**
     * @brief 析构时确保后台服务全部停止、线程回收。
     */
    // 保证异常/提前 return 时也能停服，不残留线程
    ~Impl() {
        // 确保后台服务停止
        Stop();
    }

    // 禁止拷贝：本类持有线程与 socket 等不可复制资源。
    // 删除拷贝构造
    Impl(const Impl &) = delete;
    // 删除拷贝赋值
    Impl &operator=(const Impl &) = delete;

    /**
     * @brief 暴露 MQTT 客户端引用，供主循环发送消息。
     */
    // 返回引用，避免拷贝且允许外部调用 publish()
    RoboGo::io::MqttClient &mqtt_client() {
        // 成员长期存活于本对象
        return mqtt_client_;
    }

    /**
     * @brief 设置 UDP 视频显示方向（180°）。
     */
    // UI 线程写入、主线程绘制时读取
    void SetUdpVideoInverted(const bool enabled) {
        // 下一帧绘制起生效
        udp_video_inverted_.store(enabled, std::memory_order_relaxed);
    }

    /**
     * @brief 查询 UDP 视频是否 180° 显示。
     */
    // const：查询不改状态
    [[nodiscard]] bool IsUdpVideoInverted() const {
        // 读取原子开关
        return udp_video_inverted_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 在主线程中消费所有已到达的 MQTT 消息。
     * @note 思路：循环从无锁队列取出消息交给 HandleMqttMessage 分发（只做解析与写 State，不在这里做重活）。
     */
    // 每帧调用一次，必须取空以免积压
    void ProcessMessages(State &state) {
        const auto before = message_queue_.stats();
        perf::RecordMqttQueue(static_cast<int>(before.depth));
        perf::RecordMqttQueueStats(before.merged, before.backpressure_waits,
                                   before.stopped_enqueue);
        // 每帧设置解析预算，避免异常流量导致一次 ProcessMessages 长时间占用主线程。
        // 未处理的可靠/状态消息保留在有界队列中，后续帧继续消费。
        const auto messages = message_queue_.Drain(mqtt_messages_per_frame_);
        for (const auto &message : messages) {
            HandleMqttMessage(state, mqtt_client_, message.first, message.second);
        }
        const auto after = message_queue_.stats();
        perf::RecordMqttQueue(static_cast<int>(after.depth));
        perf::RecordMqttQueueStats(after.merged, after.backpressure_waits,
                                   after.stopped_enqueue);
    }

    /**
     * @brief 取出最新的 UDP 视频帧(丢弃积压旧帧，只保留最后一帧)。
     */
    // 无新帧时返回 nullopt
    std::optional<VideoFrame> TakeLatestVideoFrame() {
        // 复用统一的"取最新"逻辑。
        // 注意：这里不再记录 DisplayedFrames——取帧后可能因 BeginFrame 跳过/上传失败而未上屏，
        // 显示计数由应用层在本次上传帧走完 RenderFrame 调用后记录。
        return video_frame_queue_.TakeLatest();
    }

    /**
     * @brief 丢弃队列中所有待显示的 UDP 帧，并把缓冲归还帧池。
     * @note 由视频流管理器在"重置流状态"时回调（断流重建/切换解码器）。
     *       回调在解码线程执行，而主线程也会出队；ReaderWriterQueue 只支持单消费者，
     *       因此所有出队/清空必须共用 video_queue_mutex_，不能假定主线程正在取帧。
     */
    void ClearVideoFrameQueue() { video_frame_queue_.Clear(); }

    /**
     * @brief 把一帧 UDP 视频放进队列；队列已满时丢掉最旧的一帧并把它的缓冲还回池。
     */
    void PushUdpVideoFrame(VideoFrame frame) {
        const std::size_t dropped = video_frame_queue_.Push(std::move(frame));
        if (dropped > 0) RoboGo::app::perf::AddDroppedFrame();
    }

    /**
     * @brief 把用完的 UDP 帧缓冲还给池（上传完成后调用）。
     */
    void ReleaseUdpVideoFrame(VideoFrame &&frame) { udp_frame_converter_.ReleaseFrame(std::move(frame)); }

    /**
     * @brief 查询 UDP 视频队列当前积压（供性能面板显示）。
     */
    [[nodiscard]] int UdpVideoQueueDepth() const { return video_frame_queue_.depth(); }

    /**
     * @brief 查询视频帧池当前借出的缓冲数（供性能面板显示）。
     */
    [[nodiscard]] int VideoPoolInUse() const { return udp_frame_converter_.PoolInUse(); }

    /**
     * @brief 合成视频源——按 60fps 往 UDP 队列灌入渐变画面。为什么需要：没有图传/没有机器人时，解码、帧池、上传、渲染这几段代码根本走不到，改了视频链路却无法验证。加一个开关就能纯本地把整条管线跑起来。
     *        画面设计：横向彩虹渐变 + 纵向亮度渐变 + 每帧轻微色相偏移，肉眼即可判断是否在动、有没有撕裂。
     */
    void RunVideoTestSource() {
        // 与真实图传一致的分辨率
        constexpr int width = 1920;
        constexpr int height = 1080;
        // 帧序号
        std::uint32_t frame_index = 0;
        // 收到停止信号就退出
        while (!video_test_stop_.load(std::memory_order_relaxed)) {
            // 从池里取缓冲（走真实路径）
            VideoFrame frame = udp_frame_converter_.AcquireFrame(width, height);
            // RGBA 起始地址
            auto *pixels = frame.buffer.data();
            // 每帧整体偏移，肉眼可见在动
            const std::uint32_t hue_shift = frame_index * 5u;
            // 逐行填充
            for (int y = 0; y < height; ++y) {
                auto *row = pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
                // 纵向亮度渐变
                const std::uint8_t green = static_cast<std::uint8_t>((y * 255) / height);
                // 逐像素填充
                for (int x = 0; x < width; ++x) {
                    // R 横向渐变
                    row[x * 4 + 0] = static_cast<std::uint8_t>(((x * 255) / width + hue_shift) & 0xFF);
                    // G 纵向渐变
                    row[x * 4 + 1] = green;
                    // B 随时间变化
                    row[x * 4 + 2] = static_cast<std::uint8_t>((frame_index * 3u) & 0xFF);
                    // A 不透明
                    row[x * 4 + 3] = 255;
                }
            }
            // 走与真实图传完全相同的入队路径
            PushUdpVideoFrame(std::move(frame));
            // 下一帧
            ++frame_index;
            // 60fps
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    /**
     * @brief 按顺序停止各服务并回收 IO 线程。
     * @note 思路：置停止标志 -> 停自检线程/串口 -> 停 MQTT/视频流 -> stop io_context -> join IO 线程。
     */
    // 幂等：析构与显式调用都可安全触发
    void Stop() {
        // 保证只执行一次
        if (stopped_) {
            // 已停过则直接返回
            return;
        }
        // 标记已停止
        stopped_ = true;
        // 解除 UI 动作门面
        RoboGo::io::CommandActions::Default().Unbind();
        // 先解除指令服务对本客户端的引用
        RoboGo::io::CommandService::Default().Unbind();
        // 先让合成视频源停下，避免它继续入队
        video_test_stop_.store(true, std::memory_order_relaxed);
        // 自检线程可能从未启动
        if (video_test_thread_.joinable()) {
            // 等它退出
            video_test_thread_.join();
        }  // 结束自检线程回收
        // 停串口：关端口即可，挂起的异步读会立刻以 operation_aborted 返回
        serial_controller_.Stop();
        // 先停止 MQTT 入队并唤醒可能因满队列阻塞的 IO 回调，再停止客户端和 IO 线程。
        message_queue_.Stop();
        // 停止 MQTT
        mqtt_client_.stop();
        // 停止 UDP 视频接收与解码线程
        video_stream_manager_.stop();
        // 让视频 IO 线程的 run() 返回
        video_io_context_.stop();
        if (video_io_thread_.joinable()) {
            // 等待视频 IO 线程退出
            video_io_thread_.join();
        }
        // 让 io_context.run() 返回
        io_context_.stop();
        // 线程可能已被回收
        if (io_thread_.joinable()) {
            // 等待 IO 线程退出
            io_thread_.join();
        }
    }

// 内部工具与成员
private:
    // Asio 事件循环（MQTT/串口）
    boost::asio::io_context io_context_;
    // 视频专用 Asio 事件循环（UDP 收包）
    boost::asio::io_context video_io_context_;
    // MQTT 消息队列在下方性能参数区声明，确保与构造初始化顺序一致。
    // UDP 视频是否按 180° 显示（只影响绘制 UV）
    std::atomic<bool> udp_video_inverted_{false};
    // Convert 前队列高水位；MQTT 队列与每帧消费预算均由启动配置固定。
    std::size_t video_drop_watermark_ = 2;
    RoboGo::io::MqttMessageQueue message_queue_;
    std::size_t mqtt_messages_per_frame_ = 2048;
    // YUV->RGBA 转换器；必须先于下面的帧队列构造、后于帧队列析构。
    VideoFrameConverter udp_frame_converter_;
    // UDP 帧队列有上限，取帧只保留最新；入队、取最新和 codec 切换清空共用同一互斥边界。
    VideoFrameQueue video_frame_queue_{udp_frame_converter_, kMaxQueuedVideoFrames};
    // MQTT 客户端
    RoboGo::io::MqttClient mqtt_client_;
    // UDP 视频流管理器
    RoboGo::video::VideoStreamManager video_stream_manager_;
    // 外接 RS232 手柄（自定义终端的输入外设）
    RoboGo::io::SerialController serial_controller_;
    // IO 线程
    std::thread io_thread_;
    // 视频 IO 线程
    std::thread video_io_thread_;
    // 合成视频源线程（仅 --video-test 时启动）
    std::thread video_test_thread_;
    // 合成视频源停止标志
    std::atomic<bool> video_test_stop_{false};
    // 是否启用合成视频源
    const bool video_test_enabled_ = false;
    // 是否已停止
    bool stopped_ = false;
};

/**
 * @brief 构造后台服务：按启动选项创建 MQTT 客户端、UDP 视频链路、可选串口与两条 IO 线程。
 * @param options 解析后的启动参数；串口名为空/端口为 0 等缺省值表示不启用对应服务。
 * @note 具体工作在 Impl 的初始化列表中完成；构造本身不抛异常，单个组件失败会降级（只记日志）。
 */
BackgroundServices::BackgroundServices(const LaunchOptions &options)
    : impl_(std::make_unique<Impl>(options)) {}

/**
 * @brief 析构：停止全部后台服务并回收线程（内部 Stop 幂等，重复调用安全）。
 * @note 必须早于 Graphics/PlatformBackend 销毁，避免后台回调再访问已释放的图形资源。
 */
BackgroundServices::~BackgroundServices() {
    impl_->Stop();
}

/**
 * @brief 返回 MQTT 客户端引用，供主线程发布指令、查询连接状态。
 * @return 引用在 BackgroundServices 生命周期内始终有效。
 * @note 不要在后台线程持有该引用跨越 Stop()；Stop 后客户端不再可用。
 */
RoboGo::io::MqttClient &BackgroundServices::mqtt_client() {
    return impl_->mqtt_client();
}

/**
 * @brief 设置 UDP 视频是否按 180° 方向显示（写原子开关，下一帧绘制生效）。
 * @param enabled true=翻转显示，false=正常方向；只影响绘制 UV，不改视频数据。
 * @note 线程安全：可在 UI 线程调用，绘制线程读。
 */
void BackgroundServices::SetUdpVideoInverted(const bool enabled) {
    impl_->SetUdpVideoInverted(enabled);
}

/**
 * @brief 查询 UDP 视频当前是否按 180° 方向显示。
 */
bool BackgroundServices::IsUdpVideoInverted() const {
    return impl_->IsUdpVideoInverted();
}

/**
 * @brief 消费所有已到达的 MQTT 下行消息并写入 State。
 * @param state 主线程的全局状态；本函数只做解析与字段写入，不做重活。
 * @note 必须由主线程每帧调用一次并取空队列，否则消息会持续积压（队列无界）。
 */
void BackgroundServices::ProcessMessages(State &state) {
    impl_->ProcessMessages(state);
}

/**
 * @brief 取出最新一帧 UDP 视频；队列为空时返回 nullopt。
 * @return 最新帧（持有像素缓冲，用完必须调用 ReleaseUdpVideoFrame 归还）。
 * @note 主线程调用；内部会丢弃积压的旧帧并归还其缓冲，同时记录出帧延迟。
 */
std::optional<VideoFrame> BackgroundServices::TakeLatestVideoFrame() {
    return impl_->TakeLatestVideoFrame();
}

/**
 * @brief 把用完的 UDP 帧缓冲归还帧池。
 * @param frame 由 TakeLatestVideoFrame 取出的帧（右值移动，调用后不应再使用）。
 * @note 必须与 TakeLatestVideoFrame 成对调用，否则帧池借出计数会持续增长、最终退化为每帧新分配。
 */
void BackgroundServices::ReleaseUdpVideoFrame(VideoFrame &&frame) {
    impl_->ReleaseUdpVideoFrame(std::move(frame));
}

/**
 * @brief 查询 UDP 视频队列当前积压帧数（近似值，供性能面板显示）。
 * @note 只读快照，不代表精确值；持续大于 2 说明解码产出快于渲染消费。
 */
int BackgroundServices::UdpVideoQueueDepth() const {
    return impl_->UdpVideoQueueDepth();
}

/**
 * @brief 查询视频帧池当前借出的缓冲数（供性能面板观察是否有泄漏）。
 */
int BackgroundServices::VideoPoolInUse() const {
    return impl_->VideoPoolInUse();
}

/**
 * @brief 停止所有后台服务与线程；幂等，可重复调用。
 * @note 顺序：解绑指令门面 → 停自检线程 → 停串口 → 停 MQTT → 停视频链路 → join 两条 IO 线程。
 *       顺序不可随意调换，否则线程可能访问已析构的客户端或执行器。
 */
void BackgroundServices::Stop() {
    impl_->Stop();
}

}  // namespace RoboGo::app
