// background_services.cpp：IO 线程、MQTT、UDP 视频与串口手柄的启动/停止与数据搬运。
// 职责：装配并持有 MQTT、UDP 视频流、串口控制器、视频帧转换器/队列和可选合成视频源；
//   把后台回调产生的消息与 RGBA 帧转交给主线程，并统一停止服务、回收线程。
// 线程模型：
//   · 主线程：ProcessMessages / TakeLatestVideoFrame / ReleaseUdpVideoFrame / 查询与 Stop；
//   · IO 线程：运行 io_context_，执行 MQTT 下行回调与串口异步事件；MQTT 回调只入消息队列，
//     串口完整帧在回调中经 HandleControllerFrame 处理；
//   · 视频 IO 线程：运行独立 video_io_context_，承接 UDP 收包；
//   · 视频解码线程：由 VideoStreamManager 持有，完成重组后的解码、转换前丢帧判断、
//     YUV→RGBA 转换、Push 入队，并在流重置时调用 ClearVideoFrameQueue；
//   · 自测线程：仅 --video-test 时存在，生成合成 RGBA 帧并走同一 Push 路径。
// 关键不变量：
//   · 后台线程不直接修改主线程 State；MQTT 与视频分别经各自队列传递数据；
//   · 每个视频帧的所有权沿 Acquire → Convert → Push → 队列/主线程移动，
//     队列淘汰、清空、TakeLatest 丢弃与主线程上传后释放是互斥的出口；
//   · Stop 必须先停可能产生回调的服务并 join 相关线程，再返回或析构成员；
//   · video_frame_queue_ 先于 udp_frame_converter_ 析构（ converter 先构造、队列后构造），
//     因此队列析构 Clear 时回收器仍有效。
// 生命周期：与 RunApplication 中的作用域块绑定；主线程先停止其他 MQTT 使用方和图形资源，
//   再显式 Stop，作用域结束时析构会幂等再次 Stop。

// 对应的公共门面与 LaunchOptions 定义。
// 上下游：上游为启动选项、平台主线程和 Asio/解码回调；下游为 State 消息分发、主线程 RGBA 帧消费及性能统计。

#include "app/background_services.hpp"

// Boost.Asio：两个 io_context_ 及 UDP endpoint 类型。
#include <boost/asio.hpp>
// FFmpeg C 头按 C 链接约定引入；这里使用 AVFrame 的尺寸、格式字段。
extern "C" {
#include <libavcodec/avcodec.h>
}
// pthread_setname_np / pthread_getname_np：给后台线程命名并读回实际名称。
#include <pthread.h>
// moodycamel 队列相关定义由视频帧队列间接使用；保留此 include 以维持原有编译依赖。
#include <readerwriterqueue.h>

// HandleControllerFrame：把串口手柄完整帧解码为键鼠输入。
#include "app/serial_bridge.hpp"
// ShouldDropBeforeConvert：转换前高水位丢帧判定。
#include "app/video_flow_policy.hpp"
// VideoFrameConverter：YUV→RGBA、帧池借出与归还。
#include "app/video_frame_converter.hpp"
// CommandActions：把 UI 动作绑定到 MQTT 客户端。
#include "io/command_actions.hpp"
// CommandService：向指令处理层提供连接状态查询与发布能力。
#include "io/command_service.hpp"
// MqttClient：裁判系统连接、订阅与发布。
#include "io/mqtt_client.hpp"
// MqttMessageQueue：IO 线程到主线程的有界下行消息队列。
#include "io/mqtt_message_queue.hpp"
// SerialController：私有串口手柄的打开、异步读取、重连与停止。
#include "io/serial_controller.hpp"
// SPDLOG 日志接口。
#include "logging/logging.hpp"
// HandleMqttMessage：主线程消息解析与 State 分发。
#include "main_window.hpp"
// 视频队列、转换、丢弃与性能统计接口。
#include "perf_stats.hpp"
// VideoStreamManager：UDP 接收、重组、解码线程及流重置回调。
#include "video/video_stream_manager.hpp"

// std::chrono：视频回调的重组时间点与自测线程的 16ms 休眠。
#include <chrono>
// std::uint32_t：合成画面的帧序号与颜色计算。
#include <cstdint>
// std::string：MQTT topic/payload 与日志字符串。
#include <string>
// std::thread：IO、视频 IO 与自测线程。
#include <thread>
// std::move：跨回调、队列和回收接口转移所有权。
#include <utility>
// std::vector：本文件通过消息队列间接使用其消息集合类型。
#include <vector>

namespace RoboGo::app {

// 无界 MQTT 队列已由 MqttMessageQueue 的有界容量替代；视频队列的目标容量固定为 4 帧，
// 通过入队前淘汰旧帧控制积压。视频每帧约 8MB，该策略用于防止拖窗口时解码线程无限堆积。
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
/**
 * @brief BackgroundServices 的完整内部实现。
 * @note 成员按声明顺序构造、按相反顺序析构；stopped_ 只应由调用 Stop 的主线程访问，
 *       不用于让多个线程并发调用 Stop。其他跨线程状态由队列、原子变量或组件自身保护。
 */
struct BackgroundServices::Impl {
// 构造初始化各组件，之后由主循环调用 ProcessMessages / TakeLatestVideoFrame 等接口
public:
    /**
     * @brief 构造后台服务，按启动选项初始化各组件并启动 IO 线程。
     * @param options 已解析的启动配置，包括 MQTT 地址、视频端口/编解码选项、串口和性能参数。
     * @note 成员实际按类内声明顺序初始化。视频流管理器构造时启动解码线程，随后两个 Asio IO
     *       线程在初始化列表末尾创建；函数体再按条件启动自测线程与串口，最后绑定指令门面。
     *       本函数不捕获构造异常；解码器不可用等组件级降级由相应组件自行记录。
     */
    // explicit：防止 LaunchOptions 被隐式转换
    explicit Impl(const LaunchOptions &options)
        // 图传方向开关：从启动参数取初值，绘制时统一按它翻转 UV
        :
            // 原子显示方向初值；只影响后续 UV 绘制，不修改已转换的像素。
            udp_video_inverted_(options.invert_udp_video),
            // Convert 前丢帧高水位；int 经配置校验后转为队列使用的 size_t。
            video_drop_watermark_(static_cast<std::size_t>(options.performance.video_drop_watermark)),
            // MQTT 有界队列容量，由性能配置固定；容量非法时队列构造可能抛异常。
            message_queue_(static_cast<std::size_t>(options.performance.mqtt_queue_capacity)),
            // 主线程每次 ProcessMessages 最多 Drain 的消息条数。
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
                        /**
                         * @brief MQTT 下行消息入队回调。
                         * @param topic 消息主题，用于判断是否允许同主题合并。
                         * @param payload 消息内容，按 const 引用接收，入队时复制/移动进队列消息。
                         * @note 在 IO 线程同步调用；只做主题判定和 Enqueue，不解析业务、不写 State。
                         *       队列停止或满队列等待被停止唤醒时 Enqueue 返回 false。
                         */
                        [this](const std::string &topic, const std::string &payload) {
                            // RobotPathPlanInfo 是触发式完整路径，中间计划也可能有意义，不参与覆盖。
                            // 当前只有 RobotPosition 标记为可合并，避免最新位置状态积压。
                            const bool coalescible = topic == "RobotPosition";
                            // 尝试入队；队列满时普通消息可能阻塞 IO 线程，直到主线程消费或 Stop。
                            if (!message_queue_.Enqueue({topic, payload}, coalescible)) {
                                // 停止后拒绝属于预期关闭路径；记录 debug 便于定位残留回调。
                                SPDLOG_DEBUG("MQTT 下行队列已停止，拒绝 topic={}", topic);
                            }
                        // lambda 结束：串口采集回调。
                        },
                        // 下行订阅 QoS1；--mqtt-qos0 回退
                        options.mqtt_subscribe_qos1),
                        
            // UDP 视频流管理器：绑定 0.0.0.0:video_port 接收图传；每解出一帧调用回调。
            // 使用独立的 video_io_context_，避免图传突发占满 MQTT 的 IO 线程。
            // 视频专用执行器，与 MQTT 隔离
            video_stream_manager_(video_io_context_,
                                    // UDP 接收端参数续行：本地 IPv4 地址。
                                    boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v4(), options.parsed_video_port),
                                    /**
                                     * @brief 解码线程收到 AVFrame 后的转换与入队回调。
                                     * @param frame 解码器输出的 YUV 帧，仅在本次回调期间有效；允许为空。
                                     * @param reassembled_at 该帧对应压缩 AU 的重组完成时刻。
                                     * @note 先按队列近似深度做转换前丢帧；通过高水位后才 Convert。
                                     *       成功时写入时间戳、记录尺寸并 Push；失败时记录解码/转换错误。
                                     */
                                    [this](const AVFrame *frame,
                                           // 参数续行：重组完成时间戳。
                                           std::chrono::steady_clock::time_point reassembled_at) {
                // 队列已经超过高水位时，后续帧大概率会在显示前被“只取最新”丢掉。
                // 在昂贵的 YUV→RGBA 与 8MB 拷贝之前丢帧；这里不触碰解码器状态或参数集。
                if (ShouldDropBeforeConvert(video_frame_queue_.depth(),
                                            // 条件续行：超过丢帧水位判定。
                                            video_drop_watermark_)) {
                    // 计入“转换前主动丢弃”统计。
                    perf::AddPreconvertDropped();
                    // 同时计入总丢帧统计；本帧没有进入转换器或帧队列。
                    perf::AddDroppedFrame();
                    // 提前结束回调，不 Acquire 像素缓冲，也不改变解码器状态。
                    return;
                }
                // 执行 YUV→RGBA；成功时返回已借出的帧，失败时返回具体错误。
                auto video_frame = udp_frame_converter_.Convert(frame);
                // 只有 expected 含值才访问帧并推入显示队列。
                if (video_frame.has_value()) {
                    // 保存 AU 重组完成时刻，供主线程上传后计算端到端帧龄。
                    video_frame->reassembled_at = reassembled_at;
                    // 记录实际视频宽高，供性能统计与诊断使用。
                    perf::RecordVideoSize(video_frame->width, video_frame->height);
                    // 移动帧入队；若顶掉旧帧，队列负责回收旧缓冲。
                    PushUdpVideoFrame(std::move(*video_frame));
                // 转换失败分支：不把无效帧放入显示队列，下面记录错误计数与诊断日志。
                } else {
                    // 转换失败计入 DecodeErrors 计数器；此处不区分具体错误类型。
                    perf::AddVideoCounter(video::VideoCounter::DecodeErrors);
                    // 输出错误原因和源帧信息；空指针时使用安全的 -1/0 占位值。
                    SPDLOG_ERROR("UDP 视频帧转换失败 reason={} format={} width={} height={}",
                                // 日志参数：视频帧错误文本。
                                ToString(video_frame.error()),
                                // 日志参数：帧像素格式。
                                frame != nullptr ? frame->format : -1,
                                // 日志参数：帧宽度。
                                frame != nullptr ? frame->width : 0,
                                // 日志参数：帧高度。
                                frame != nullptr ? frame->height : 0);
                }
            // 参数续行：启动前校验 lambda。
            }, [&options]() {
                // 构造解码器配置并按启动选项逐项填充，返回值用于初始化 VideoStreamManager。
                video::VideoDecoderConfig config;
                // 选择 auto/h264/hevc/jpeg 等编解码模式。
                config.codec_mode = options.video_codec_mode;
                // 是否使用内置 HEVC 参数集兜底。
                config.use_builtin_hevc_param_sets = options.hevc_param_sets;
                // 外部 HEVC 参数集文件路径（如配置）。
                config.hevc_param_sets_file = options.hevc_param_sets_file;
                // 软件解码线程数。
                config.software_threads = options.video_threads;
                // 返回完整配置；lambda 立即调用，不保存 options 引用。
                return config;
            // 参数续行：停止时清理视频帧队列的回调。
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
                               /**
                                * @brief 串口完整帧回调，在 IO 线程执行。
                                * @param frame 已通过传输层校验并重组的裁判系统/私有协议帧。
                                * @note 捕获启动时的 raw 模式与缩放参数；实际解码和键鼠注入委托给桥接层。
                                */
                               [serial_raw = options.serial_raw,
                                // 满杆像素速度
                                serial_scale = options.serial_scale](
                                       // IO 线程回调
                                       const RoboGo::io::referee::Frame &frame) {
                                   // 解码并注入键鼠；raw 模式下桥接层只记录原始内容。
                                   HandleControllerFrame(frame, serial_raw, serial_scale);
                               // lambda 参数续行。
                               }),

            // IO 线程：运行 Asio 事件循环，承接 MQTT 与串口的异步操作。
            // 新线程入口：整个 IO 线程都跑在 io_context_.run() 里
            io_thread_([this]() {
                // 便于 top -H / perf 定位线程；返回值被显式忽略，命名失败不影响服务。
                (void)pthread_setname_np(pthread_self(), "robogo-io");
                // 16 字节线程名缓冲区，零初始化以保证字符串终止。
                char actual_name[16] = {};
                // 读回线程名用于启动日志；不检查返回值，失败时可能记录空字符串。
                pthread_getname_np(pthread_self(), actual_name, sizeof(actual_name));
                // 标记后台线程就绪
                SPDLOG_INFO("IO线程已启动 name={}", actual_name);
                // 阻塞运行，直到 io_context_.stop() 或没有剩余工作并返回。
                io_context_.run();
                // 说明 run() 已返回，线程即将结束；不一定只能由 stop() 触发。
                SPDLOG_INFO("IO线程已退出");
            // IO 线程 lambda 结束
            }),

            // 视频 IO 线程：独立运行 UDP 收包协程，隔离图传突发对 MQTT 的影响。
            video_io_thread_([this]() {
                // 线程名最长 15 字符；忽略设置结果，命名不是功能正确性条件。
                (void)pthread_setname_np(pthread_self(), "robogo-video-io");
                // 保存读回的实际线程名，供日志输出。
                char actual_name[16] = {};
                // 查询当前线程名；缓冲区大小与 pthread 命名限制匹配。
                pthread_getname_np(pthread_self(), actual_name, sizeof(actual_name));
                // 输出视频 IO 线程启动日志。
                SPDLOG_INFO("视频IO线程已启动 name={}", actual_name);
                // 运行视频专用执行器，处理 UDP 接收异步事件直至停止或无剩余工作。
                video_io_context_.run();
                // run() 已返回，视频 IO 线程即将退出。
                SPDLOG_INFO("视频IO线程已退出");
            // lambda 结束：MQTT 服务配置回调。
            }),

            // 初始化列表最后一项：是否启用合成视频源
            video_test_enabled_(options.video_test)
            {  
                // 开发自检模式：没有图传时用合成画面验证整条链路
                if (video_test_enabled_) {
                    // 明确警告该入口仅用于本地自检，不应在正式比赛开启。
                    SPDLOG_INFO("合成视频源已启用 --video-test（仅用于自检，比赛请勿开启）");
                    // 独立线程按固定间隔产帧；lambda 捕获 this，Stop 必须先 join 再销毁成员。
                    video_test_thread_ = std::thread([this]() { RunVideoTestSource(); });
                }
                // 配置了外接手柄才启动串口
                if (!options.serial_port.empty()) {
                    // --serial-raw：连传输层原始字节一起打出来
                    if (options.serial_raw) {
                        // 在 Start 前开启原始字节日志，使后续打开/读取过程可诊断。
                        serial_controller_.EnableRawByteLog(true);
                    }
                    // 打开端口并投递第一次异步读；失败时由控制器按自身重连策略处理。
                    serial_controller_.Start();
                // 未配置串口：保持控制器关闭，仅记录一条启用提示。
                } else {
                    // 未配置串口不是错误，只提示启用参数。
                    SPDLOG_INFO("未配置外接串口手柄（如需启用：--serial /dev/ttyUSB0）");
                }
                // 所有成员构造完成后再绑定指令服务与 UI 动作门面；退出时在 Stop() 中先 Unbind。
                // 把 UI 动作发布目标绑定到当前 MQTT 客户端单例。
                RoboGo::io::CommandActions::Default().Bind(&mqtt_client_);
                // 绑定指令服务的连接状态查询与发布回调。
                RoboGo::io::CommandService::Default().Bind(
                        /**
                         * @brief 查询 MQTT 是否已连接。
                         * @return true 仅表示客户端当前状态为 Connected。
                         * @note 可能由指令服务调用；读取 MqttClient 自身的连接状态。
                         */
                        [this]() {
                            // 与显式 Connected 枚举比较，Connecting/Disconnected 均为 false。
                            return mqtt_client_.get_connection_state() ==
                                   // 条件续行：MQTT 连接状态枚举。
                                   RoboGo::io::MqttClient::ConnectionState::Connected;
                        // lambda 结束：连接状态判定。
                        },
                        /**
                         * @brief 通过当前 MQTT 客户端发布指令。
                         * @param topic 目标主题，按值传入并继续移动给 publish。
                         * @param payload 消息内容，按值传入并继续移动给 publish。
                         * @note 回调捕获 this，必须在 Stop 解绑后确保不会再被调用。
                         */
                        [this](std::string topic, std::string payload) {
                            // 转交 MQTT 客户端；不在此处等待发布完成。
                            mqtt_client_.publish(topic, payload);
                        // 回调注册结束。
                        });
            }  // 构造函数结束(全部工作在初始化列表中完成)

    /**
     * @brief 析构时确保后台服务全部停止、线程回收。
     * @note 调用幂等 Stop；若外部已停止则立即返回。函数返回后成员才开始逆序析构。
     */
    // 对已完成构造的对象，正常离开作用域或提前 return 时都经析构停服；
    // 若 Impl 构造函数自身抛异常，则不会执行这个析构函数。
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
     * @return 当前 Impl 持有的 MqttClient 引用。
     * @note 引用不转移所有权，只在本对象及后台服务有效期内可用。
     */
    // 返回引用，避免拷贝且允许外部调用 publish()
    RoboGo::io::MqttClient &mqtt_client() {
        // 成员长期存活于本对象
        return mqtt_client_;
    }

    /**
     * @brief 设置 UDP 视频显示方向（180°）。
     * @param enabled true 为翻转，false 为正常方向。
     * @note 使用 relaxed 原子写；只影响绘制 UV，不等待正在进行的帧处理。
     */
    // UI 线程写入、主线程绘制时读取
    void SetUdpVideoInverted(const bool enabled) {
        // 下一帧读取该开关的绘制起生效。
        udp_video_inverted_.store(enabled, std::memory_order_relaxed);
    }

    /**
     * @brief 查询 UDP 视频是否 180° 显示。
     * @return true 表示启用翻转；false 表示正常方向。
     */
    // const：查询不改状态
    [[nodiscard]] bool IsUdpVideoInverted() const {
        // 原子 relaxed 读取，与写入不建立像素数据同步关系。
        return udp_video_inverted_.load(std::memory_order_relaxed);
    }

    /**
     * @brief 在主线程中按帧预算消费 MQTT 消息。
     * @param state 主线程全局状态，传给具体消息处理器更新。
     * @note 先记录 Drain 前队列深度和累计统计，再最多取出 mqtt_messages_per_frame_ 条，
     *       逐条同步分发，最后记录 Drain 后快照。未取出的消息留在有界队列中后续继续处理。
     */
    // 每帧调用一次；这里是有界预算，并非一次取空整个队列。
    void ProcessMessages(State &state) {
        // 取出本批消费前的统计快照，包含当前深度、合并与背压计数。
        const auto before = message_queue_.stats();
        // 记录处理前 MQTT 队列深度。
        perf::RecordMqttQueue(static_cast<int>(before.depth));
        // 记录处理前的累计合并、满队列等待和停止拒绝计数。
        perf::RecordMqttQueueStats(before.merged, before.backpressure_waits,
                                   // 日志参数：停止前入队计数。
                                   before.stopped_enqueue);
        // 每帧设置解析预算，避免异常流量导致一次 ProcessMessages 长时间占用主线程。
        // 未处理的可靠/状态消息保留在有界队列中，后续帧继续消费。
        const auto messages = message_queue_.Drain(mqtt_messages_per_frame_);
        // 顺序处理本批消息；保持队列 FIFO，不在此循环中额外跳批或并发分发。
        for (const auto &message : messages) {
            // message.first 为 topic，second 为 payload；mqtt_client_ 供处理器发送响应。
            HandleMqttMessage(state, mqtt_client_, message.first, message.second);
        }
        // 本批处理完成后再次取统计快照，反映剩余深度与队列累计计数。
        const auto after = message_queue_.stats();
        // 记录处理后队列深度。
        perf::RecordMqttQueue(static_cast<int>(after.depth));
        // 记录处理后的累计统计，供性能面板计算增量。
        perf::RecordMqttQueueStats(after.merged, after.backpressure_waits,
                                   // 日志参数：停止后入队计数。
                                   after.stopped_enqueue);
    }

    /**
     * @brief 取出最新的 UDP/合成视频帧，丢弃积压旧帧，只保留最后一帧。
     * @return 最新帧；无可用帧时为空 optional。
     * @note 实际互斥、旧帧回收均由 VideoFrameQueue::TakeLatest 完成。
     *       返回帧已离开队列，调用方上传或跳过后必须 ReleaseUdpVideoFrame。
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
     * @note 由视频流管理器的显示重置回调触发；当前实现中，codec 格式切换会直接调用它，
     *       解码线程处理挂起的分片重置请求时也会调用它。
     *       回调在解码线程执行，而主线程也会出队；ReaderWriterQueue 只支持单消费者，
     *       因此所有出队/清空都通过 video_frame_queue_ 内部的 mutex_ 串行化，
     *       不能假定主线程正在取帧。
     */
    void ClearVideoFrameQueue() { video_frame_queue_.Clear(); }

    /**
     * @brief 把一帧 UDP/合成视频放进队列；达到容量时由队列先丢最旧帧并归还缓冲。
     * @param frame 按值接收已经转换好的帧，函数内部移动入队。
     * @note dropped 是本次 Push 实际顶掉的旧帧数；只要大于 0，就调用一次 AddDroppedFrame，
     *       而不是按 dropped 数量累加。TakeLatest 内部淘汰的旧帧也不计入这里的返回值。
     */
    void PushUdpVideoFrame(VideoFrame frame) {
        // 移动传入队列并取得本次被顶掉的旧帧数量。
        const std::size_t dropped = video_frame_queue_.Push(std::move(frame));
        // 至少发生一次顶帧时记录一次 Push 丢弃事件。
        if (dropped > 0) RoboGo::app::perf::AddDroppedFrame();
    }

    /**
     * @brief 把用完的 UDP 帧缓冲还给池（上传完成后调用）。
     * @param frame 主线程已取出的帧，以右值移动给转换器。
     * @note 只用于已经脱离队列的最新帧；队列内部淘汰的帧由 Recycler 自动回收，
     *       不能再对同一帧调用本函数。
     */
    void ReleaseUdpVideoFrame(VideoFrame &&frame) { udp_frame_converter_.ReleaseFrame(std::move(frame)); }

    /**
     * @brief 查询 UDP 视频队列当前积压（供性能面板显示）。
     * @return 近似队列深度转换为 int。
     */
    [[nodiscard]] int UdpVideoQueueDepth() const { return video_frame_queue_.depth(); }

    /**
     * @brief 查询视频帧池当前借出的缓冲数（供性能面板显示）。
     * @return 尚未完成 Release 的缓冲计数快照。
     */
    [[nodiscard]] int VideoPoolInUse() const { return udp_frame_converter_.PoolInUse(); }

    /**
     * @brief 合成视频源——按固定间隔往视频队列灌渐变画面。
     * @note 仅在 --video-test 时由独立线程运行；宽高固定 1920×1080，像素格式为 RGBA。
     *       画面由横向 R 渐变、纵向 G 渐变和随帧变化的 B 分量组成，用于肉眼判断管线是否在动。
     *       每帧通过真实 Acquire/Push 路径；收到 video_test_stop_ 后退出，休眠约 16ms，
     *       因此停止时 join 可能需要等待当前休眠结束。
     */
    void RunVideoTestSource() {
        // 与真实图传一致的分辨率
        constexpr int width = 1920;
        // 输出图像高度（像素）。
        constexpr int height = 1080;
        // 帧序号：驱动整体色相偏移和蓝色分量。
        std::uint32_t frame_index = 0;
        // 收到停止信号就退出；relaxed 读取只需看到最终布尔值，不用于同步像素内存。
        while (!video_test_stop_.load(std::memory_order_relaxed)) {
            // 从池里取缓冲（走真实路径）；尺寸固定，首次分配后通常直接复用。
            VideoFrame frame = udp_frame_converter_.AcquireFrame(width, height);
            // RGBA 起始地址；frame 在本次填充和 Push 前由测试线程独占。
            auto *pixels = frame.buffer.data();
            // 每帧整体偏移，肉眼可见在动；乘法使用 uint32_t 并在后续按位截断。
            const std::uint32_t hue_shift = frame_index * 5u;
            // 逐行填充全部像素。
            for (int y = 0; y < height; ++y) {
                // 当前行首地址：y × width × 4，转为 size_t 后计算以避免窄类型索引。
                auto *row = pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
                // 纵向亮度渐变；y 最大为 height-1，因此绿色分量从 0 到略小于 255。
                const std::uint8_t green = static_cast<std::uint8_t>((y * 255) / height);
                // 逐像素写入 RGBA 四个分量。
                for (int x = 0; x < width; ++x) {
                    // R 横向渐变并叠加随帧变化的偏移，&0xFF 将结果限制在一个字节。
                    row[x * 4 + 0] = static_cast<std::uint8_t>(((x * 255) / width + hue_shift) & 0xFF);
                    // G 只随纵向位置变化。
                    row[x * 4 + 1] = green;
                    // B 随帧序号变化，&0xFF 形成周期性颜色变化。
                    row[x * 4 + 2] = static_cast<std::uint8_t>((frame_index * 3u) & 0xFF);
                    // A 设为 255，画面完全不透明。
                    row[x * 4 + 3] = 255;
                }
            }
            // 走与真实图传完全相同的入队路径；frame 移动后测试线程不再访问它。
            PushUdpVideoFrame(std::move(frame));
            // 下一帧序号加一。
            ++frame_index;
            // 休眠约 16ms；实际周期还包括生成和入队耗时，不是精确的 60fps 定时器。
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    /**
     * @brief 按顺序停止各服务并回收自测、视频 IO 与主 IO 线程。
     * @note 顺序：幂等检查 → 解绑指令门面 → 停自测线程 → 停串口 → 停 MQTT 队列与客户端 →
     *       停视频接收/解码并 join → 停视频 IO 并 join → 停主 IO 并 join。
     *       message_queue_.Stop 会唤醒阻塞的 MQTT 生产者；已入队消息不清空。
     *       视频队列不在此处主动 Clear，残留帧在成员析构时由队列自行回收。
     */
    // 幂等：析构与显式调用都可安全触发
    void Stop() {
        // 保证只执行一次；普通 bool 依赖 Stop 的主调用线程串行进入。
        if (stopped_) {
            // 已停过则直接返回，不重复 Unbind、stop 或 join。
            return;
        }
        // 在任何可能提前返回之前标记已停止。
        stopped_ = true;
        // 先解除 UI 动作到本 MQTT 客户端的绑定，避免关闭过程中继续发起动作。
        RoboGo::io::CommandActions::Default().Unbind();
        // 再解除指令服务对本客户端连接查询和 publish 回调的引用。
        RoboGo::io::CommandService::Default().Unbind();
        // 先让合成视频源停下，避免它继续入队；线程可能仍在休眠或生成当前帧。
        video_test_stop_.store(true, std::memory_order_relaxed);
        // 自检线程可能从未启动
        if (video_test_thread_.joinable()) {
            // 等待自测线程观察停止标志并退出，确保之后成员可安全析构。
            video_test_thread_.join();
        }  // 结束自检线程回收
        // 停串口：关端口并取消重连定时器，挂起的异步读会以 operation_aborted 返回。
        serial_controller_.Stop();
        // 先停止 MQTT 入队并唤醒可能因满队列阻塞的 IO 回调，再停止客户端和 IO 线程。
        message_queue_.Stop();
        // 停止 MQTT 客户端及其网络/重连活动。
        mqtt_client_.stop();
        // 停止 UDP 视频接收与解码线程；内部会 wake 并 join 解码线程，返回后不再有解码回调入队。
        video_stream_manager_.stop();
        // 让视频 IO 线程的 run() 返回；接收协程已由视频管理器停止。
        video_io_context_.stop();
        // 仅当视频 IO 线程对象仍可 join 时等待回收。
        if (video_io_thread_.joinable()) {
            // 等待视频 IO 线程退出，避免 io_context_ 在线程仍使用时析构。
            video_io_thread_.join();
        }
        // 让 io_context.run() 返回，结束 MQTT/串口共用的主 IO 事件循环。
        io_context_.stop();
        // 线程可能已自行退出但尚未 join，joinable 仍为 true；此检查防止对不可 join 线程调用 join。
        if (io_thread_.joinable()) {
            // 等待 IO 线程退出，确保 MQTT/串口回调不再访问成员。
            io_thread_.join();
        }
    }

// 内部工具与成员
private:
    // Asio 事件循环（MQTT/串口）；由 io_thread_ 运行。
    boost::asio::io_context io_context_;
    // 视频专用 Asio 事件循环（UDP 收包）；由 video_io_thread_ 运行。
    boost::asio::io_context video_io_context_;
    // MQTT 消息队列在下方性能参数区声明，确保与构造初始化顺序一致。
    // UDP 视频是否按 180° 显示（只影响绘制 UV）；原子量允许 UI 写、主线程读。
    std::atomic<bool> udp_video_inverted_{false};
    // Convert 前队列高水位；MQTT 队列与每帧消费预算均由启动配置固定。
    std::size_t video_drop_watermark_ = 2;
    // MQTT 消息队列：IO 线程生产、主线程 Drain，内部有界并支持停止唤醒。
    RoboGo::io::MqttMessageQueue message_queue_;
    // MQTT 每帧处理条数；0 是否允许取决于上层配置校验，Drain 本身将 0 解释为不取。
    std::size_t mqtt_messages_per_frame_ = 2048;
    // YUV->RGBA 转换器；必须先于下面的帧队列构造、后于帧队列析构。
    VideoFrameConverter udp_frame_converter_;
    // UDP 帧队列有上限，取帧只保留最新；入队、取最新和 codec 切换清空共用同一互斥边界。
    VideoFrameQueue video_frame_queue_{udp_frame_converter_, kMaxQueuedVideoFrames};
    // MQTT 客户端：使用 io_context_，由主线程发布、IO 线程执行网络回调。
    RoboGo::io::MqttClient mqtt_client_;
    // UDP 视频流管理器：拥有解码线程，使用 video_io_context_ 接收 UDP。
    RoboGo::video::VideoStreamManager video_stream_manager_;
    // 外接 RS232 手柄（自定义终端的输入外设），与 MQTT 共用 io_context_。
    RoboGo::io::SerialController serial_controller_;
    // 主 IO 线程入口，运行 io_context_。
    std::thread io_thread_;
    // 视频 IO 线程入口，运行 video_io_context_。
    std::thread video_io_thread_;
    // 合成视频源线程（仅 --video-test 时启动）。
    std::thread video_test_thread_;
    // 合成视频源停止标志；Stop 写入，自测线程轮询读取。
    std::atomic<bool> video_test_stop_{false};
    // 是否启用合成视频源；由 options.video_test 在构造时固定。
    const bool video_test_enabled_ = false;
    // Stop 幂等标志；只由主线程的 Stop/析构路径访问。
    bool stopped_ = false;
};

/**
 * @brief 构造后台服务：按启动选项创建 MQTT 客户端、UDP 视频链路、可选串口与两条 IO 线程。
 * @param options 解析后的启动参数；串口名为空表示不启用串口，视频端口等参数由上层解析。
 * @note 实际工作在 Impl 的成员初始化和构造函数体中完成。此处不额外捕获或降级所有异常；
 *       视频解码器不可用时的无画面降级由 VideoStreamManager/VideoDecoder 负责。
 */
BackgroundServices::BackgroundServices(const LaunchOptions &options)
    // 独占创建 Impl；make_unique 可能抛 bad_alloc，组件构造异常也会继续向调用方传播。
    : impl_(std::make_unique<Impl>(options)) {}

/**
 * @brief 析构：停止全部后台服务并回收线程（内部 Stop 幂等，重复调用安全）。
 * @note 必须早于 Graphics/PlatformBackend 销毁，避免后台回调再访问已释放的图形资源；
 *       Impl 成员随后析构，视频队列会在转换器仍然存活时清空剩余帧。
 */
BackgroundServices::~BackgroundServices() {
    // 转发停止；若主循环退出前已显式 Stop，这里直接返回。
    impl_->Stop();
}

/**
 * @brief 返回 MQTT 客户端引用，供主线程发布指令、查询连接状态。
 * @return 客户端引用，在 BackgroundServices 生命周期内有效。
 * @note 不要在后台线程持有该引用跨越 Stop()；Stop 后客户端不再可用。
 */
RoboGo::io::MqttClient &BackgroundServices::mqtt_client() {
    // 转发到 Impl 的引用访问器。
    return impl_->mqtt_client();
}

/**
 * @brief 设置 UDP 视频是否按 180° 方向显示（写原子开关，后续绘制生效）。
 * @param enabled true=翻转显示，false=正常方向；只影响绘制 UV，不改视频数据。
 * @note 线程安全：可在 UI 线程调用，绘制线程读；实际使用 relaxed 原子操作。
 */
void BackgroundServices::SetUdpVideoInverted(const bool enabled) {
    // 转发给 Impl 写入原子显示方向。
    impl_->SetUdpVideoInverted(enabled);
}

/**
 * @brief 查询 UDP 视频当前是否按 180° 方向显示。
 * @return true=当前启用翻转；false=正常方向。
 * @note 返回原子开关快照，不代表已经有视频帧按该方向完成绘制。
 */
bool BackgroundServices::IsUdpVideoInverted() const {
    // 转发读取；const 方法通过 impl_ 指针调用非 const 访问器是现有实现。
    return impl_->IsUdpVideoInverted();
}

/**
 * @brief 按每帧预算消费已到达的 MQTT 下行消息并写入 State。
 * @param state 主线程的全局状态；具体消息由 HandleMqttMessage 解析和写入。
 * @note 必须由主线程调用。每次最多处理配置的 messages_per_frame 条，超出本次预算的消息继续留在
 *       有界队列中；前后两次统计都会写入性能监控，因此这里不是无预算地一次取空。
 */
void BackgroundServices::ProcessMessages(State &state) {
    // 转发到 Impl，使用其队列、预算和 MQTT 客户端完成本帧消费。
    impl_->ProcessMessages(state);
}

/**
 * @brief 取出最新一帧 UDP/合成视频；队列为空时返回 nullopt。
 * @return 最新帧（持有像素缓冲，用完必须调用 ReleaseUdpVideoFrame 归还）。
 * @note 主线程调用；内部会丢弃积压的旧帧并立即归还其缓冲。
 *       本层不记录 DisplayedFrames，是否真正显示由后续上传与渲染结果决定。
 */
std::optional<VideoFrame> BackgroundServices::TakeLatestVideoFrame() {
    // 转发给统一的最新帧队列接口。
    return impl_->TakeLatestVideoFrame();
}

/**
 * @brief 把用完的 UDP 帧缓冲归还帧池。
 * @param frame 由 TakeLatestVideoFrame 取出的帧（右值移动，调用后不应再使用）。
 * @note 必须与每次成功的 TakeLatestVideoFrame 成对调用，否则帧池借出计数会持续增长；
 *       队列内部淘汰的帧不经过本接口，而是自动调用 Recycler。
 */
void BackgroundServices::ReleaseUdpVideoFrame(VideoFrame &&frame) {
    // 继续以右值移动到 Impl，最终进入转换器的 ReleaseFrame。
    impl_->ReleaseUdpVideoFrame(std::move(frame));
}

/**
 * @brief 查询 UDP 视频队列当前积压帧数（近似值，供性能面板显示）。
 * @return 队列近似深度；不是跨线程严格一致的精确快照。
 * @note 持续大于高水位说明解码产出快于渲染消费；转换前丢帧使用同一近似深度。
 */
int BackgroundServices::UdpVideoQueueDepth() const {
    // 转发队列深度查询。
    return impl_->UdpVideoQueueDepth();
}

/**
 * @brief 查询视频帧池当前借出的缓冲数（供性能面板观察是否有泄漏）。
 * @return 已 Acquire 但尚未 Release 的缓冲数量快照。
 * @note 转换器中 sws 提前失败的两条路径不会回退该计数，排查持续增长时需结合这一实现细节。
 */
int BackgroundServices::VideoPoolInUse() const {
    // 转发原子借出计数。
    return impl_->VideoPoolInUse();
}

/**
 * @brief 停止所有后台服务与线程；幂等，可重复调用。
 * @note 顺序：解绑指令门面 → 停自测线程 → 停串口 → 停 MQTT 队列/客户端 →
 *       停视频接收与解码并 join → 停视频 IO 并 join → 停主 IO 并 join。
 *       顺序不可随意调换，否则线程可能访问已析构的客户端或执行器。
 *       调用方还应先停止键盘鼠标上报等其他 MQTT 使用方，并先释放图形资源。
 */
void BackgroundServices::Stop() {
    // 转发到 Impl 的一次性停止实现。
    impl_->Stop();
}

}  // namespace RoboGo::app
