// background_services.cpp：IO 线程、MQTT、UDP 视频与串口手柄的启动/停止与数据搬运。

#include "app/background_services.hpp"

#include <boost/asio.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
}
#include <pthread.h>
#include <readerwriterqueue.h>

#include "app/serial_bridge.hpp"
#include "app/video_frame_converter.hpp"
#include "io/command_actions.hpp"
#include "io/command_service.hpp"
#include "io/mqtt_client.hpp"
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

// 视频帧队列上限：UI 线程每帧只取最新一帧，中间的全是垃圾。
// 留 4 帧是为了容忍渲染偶尔卡顿一两帧；再多就是纯粹的内存占用（每帧约 8MB）。
// 为什么必须有上限：拖窗口/切全屏时系统消息循环可能阻塞渲染循环好几秒，而解码线程仍在 60fps 产帧，
// 无界队列会以每秒 500MB 的速度涨上去（拖 3 秒就是 1.4GB）。
constexpr std::size_t kMaxQueuedVideoFrames = 4;

// BackgroundServices —— 汇总所有后台线程与网络/视频服务：
// IO 线程(Asio)、MQTT 客户端、UDP 视频流管理器，以及串口控制器；
// 主线程通过本类取出消息与最新视频帧。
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
            // UDP 帧转换器：YUV->RGBA 与像素缓冲池
            udp_frame_converter_(),
            // MQTT 客户端：连接裁判系统；收到消息时投递到主线程消息队列。
            // 共用本类的 io_context
            mqtt_client_(io_context_,
                        // 解析后的 broker 主机
                        options.mqtt_host,
                        // 解析后的 broker 端口
                        options.mqtt_port,
                        // 下行报文回调(在 IO 线程执行)
                        [this](const std::string &topic, const std::string &payload) {
                            // (topic, payload) 原样入队
                            message_queue_.emplace(topic, payload); },
                        // 下行订阅 QoS1；--mqtt-qos0 回退
                        options.mqtt_subscribe_qos1),
                        
            // UDP 视频流管理器：绑定 0.0.0.0:video_port 接收图传；每解出一帧调用回调。
            // 使用独立的 video_io_context_，避免图传突发占满 MQTT 的 IO 线程。
            // 视频专用执行器，与 MQTT 隔离
            video_stream_manager_(video_io_context_,
                                    boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v4(), options.parsed_video_port),
                                    [this](const AVFrame *frame,
                                           std::chrono::steady_clock::time_point reassembled_at) {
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
        // 消费前积压：持续 >0 说明下行到达快过主线程消化
        perf::RecordMqttQueue(message_queue_.size_approx());
        // 复用的出参，避免每条消息都构造新对象
        std::pair<std::string, std::string> message;
        // 直到队列取空
        while (message_queue_.try_dequeue(message)) {
            // 状态引用，避免拷贝
            HandleMqttMessage(state,
                            // 客户端引用，避免拷贝
                            mqtt_client_,
                            // 话题，避免拷贝
                            message.first,
                            // 消息，引用，避免拷贝
                            message.second);
        }
    }

    /**
     * @brief 取出最新的 UDP 视频帧(丢弃积压旧帧，只保留最后一帧)。
     */
    // 无新帧时返回 nullopt
    std::optional<VideoFrame> TakeLatestVideoFrame() {
        // 复用统一的"取最新"逻辑
        auto latest = TakeLatestFrame(video_frame_queue_);
        if (latest.has_value() && latest->reassembled_at.time_since_epoch().count() != 0) {
            perf::RecordDisplayedFrame(latest->reassembled_at);
        }
        return latest;
    }

    void ClearVideoFrameQueue() {
        VideoFrame discarded;
        while (video_frame_queue_.try_dequeue(discarded)) {
            udp_frame_converter_.ReleaseFrame(std::move(discarded));
        }
    }

    /**
     * @brief 把一帧 UDP 视频放进队列；队列已满时丢掉最旧的一帧并把它的缓冲还回池。
     */
    void PushUdpVideoFrame(VideoFrame frame) {
        // 到上限
        while (video_frame_queue_.size_approx() >= kMaxQueuedVideoFrames) {
            // 承载被丢弃的旧帧
            VideoFrame discarded;
            // size_approx 只是近似，可能实际已空
            if (!video_frame_queue_.try_dequeue(discarded)) {
                // 避免死循环
                break;
            }
            // 计入丢帧统计
            RoboGo::app::perf::AddDroppedFrame();
            // 缓冲回收，不浪费这次分配
            udp_frame_converter_.ReleaseFrame(std::move(discarded));
        }
        // 入队新帧
        video_frame_queue_.emplace(std::move(frame));
    }

    /**
     * @brief 把用完的 UDP 帧缓冲还给池（上传完成后调用）。
     */
    void ReleaseUdpVideoFrame(VideoFrame &&frame) { udp_frame_converter_.ReleaseFrame(std::move(frame)); }

    /**
     * @brief 查询 UDP 视频队列当前积压（供性能面板显示）。
     */
    [[nodiscard]] int UdpVideoQueueDepth() const { return video_frame_queue_.size_approx(); }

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
    /**
     * @brief 从队列中取出最后一帧(排空队列，仅保留最新)。
     */
    // 非静态：被顶掉的旧帧要归还帧池
    std::optional<VideoFrame> TakeLatestFrame(moodycamel::ReaderWriterQueue<VideoFrame> &queue) {
        // 为空表示队列本来就空
        std::optional<VideoFrame> latest_frame;
        // 复用的中转对象
        VideoFrame video_frame;
        // try_dequeue 是**非阻塞**接口：队列空时立即返回 false，不会卡住调用线程。
        // （要阻塞等新帧得用 wait_dequeue，这里是刻意不等的——渲染线程不能被视频饿死。）
        // 持续取，直到取空
        while (queue.try_dequeue(video_frame)) {
            // 还没上屏就被更新的帧顶掉
            if (latest_frame.has_value()) {
                // 归还缓冲，避免帧池借出计数虚增
                udp_frame_converter_.ReleaseFrame(std::move(*latest_frame));
            }
            // 始终用更新的帧覆盖
            latest_frame = std::move(video_frame);
        }
        // 返回最后一帧(可能为空)
        return latest_frame;
    }

    // Asio 事件循环（MQTT/串口）
    boost::asio::io_context io_context_;
    // 视频专用 Asio 事件循环（UDP 收包）
    boost::asio::io_context video_io_context_;
    // MQTT 消息队列
    moodycamel::ReaderWriterQueue<std::pair<std::string, std::string>> message_queue_;
    // UDP 视频帧队列
    moodycamel::ReaderWriterQueue<VideoFrame> video_frame_queue_;
    // UDP 视频是否按 180° 显示（只影响绘制 UV）
    std::atomic<bool> udp_video_inverted_{false};
    // YUV->RGBA 转换器
    VideoFrameConverter udp_frame_converter_;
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

BackgroundServices::BackgroundServices(const LaunchOptions &options)
    : impl_(std::make_unique<Impl>(options)) {}

BackgroundServices::~BackgroundServices() {
    impl_->Stop();
}

RoboGo::io::MqttClient &BackgroundServices::mqtt_client() {
    return impl_->mqtt_client();
}

void BackgroundServices::SetUdpVideoInverted(const bool enabled) {
    impl_->SetUdpVideoInverted(enabled);
}

bool BackgroundServices::IsUdpVideoInverted() const {
    return impl_->IsUdpVideoInverted();
}

void BackgroundServices::ProcessMessages(State &state) {
    impl_->ProcessMessages(state);
}

std::optional<VideoFrame> BackgroundServices::TakeLatestVideoFrame() {
    return impl_->TakeLatestVideoFrame();
}

void BackgroundServices::ReleaseUdpVideoFrame(VideoFrame &&frame) {
    impl_->ReleaseUdpVideoFrame(std::move(frame));
}

int BackgroundServices::UdpVideoQueueDepth() const {
    return impl_->UdpVideoQueueDepth();
}

int BackgroundServices::VideoPoolInUse() const {
    return impl_->VideoPoolInUse();
}

void BackgroundServices::Stop() {
    impl_->Stop();
}

}  // namespace RoboGo::app
