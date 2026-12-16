// 实现 VideoStreamReceiver 的构造、stop() 与接收主协程 receive_loop()。
// receive_loop() 在调用方提供的 Boost.Asio io_context 上以 detached 协程持续接收 UDP 数据报，
// 按 network_capture 格式记录原始负载后回调 on_receive_packet；正常下游只复制入分片队列。
// 异步模型：当前应用给视频接收使用独立 video_io_context_/video_io_thread_，并不强制与 MQTT 共用；
// 收包为 async_receive_from awaitable，stop() 关闭 socket 可促使挂起接收出错返回。
// 本层不解析包长字段、帧序号或分片号；length 就是 Asio 返回的本次数据报字节数。
// stop() 不 join，也不主动唤醒重绑定时器；析构前必须确保协程随 IO 线程退出。
// 容错策略（2027 赛场要求"图传断了 UI 仍可用"）：
// 1) open/bind 失败路径使用 error_code，端口被占用不会沿该路径抛出、不影响客户端启动；
//    成功日志中的 local_endpoint() 仍使用可能抛异常的重载；
// 2) 收包出错不退出协程，而是关闭 socket、退避 200ms 后重绑，网线抖动/图传发送端重启都能自愈；
// 3) 从未绑定成功时每 500ms 重试一次，等占用端口的进程退出后自动接上。
// 依赖：Boost.Asio（UDP + 协程）、spdlog、RoboGo::logging（网络抓包）。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <boost/asio.hpp>
#include <readerwriterqueue.h>
// [/pch-split]
// 本编译单元的主头文件(声明 VideoStreamReceiver)
#include "video_stream_receiver.hpp"
#ifndef RM2027_SDK_BUILD
// 网络报文抓包接口(log_network_payload)；独立 SDK 不启用抓包
#include "logging/logging.hpp"
#endif

// 进入网络 IO 命名空间
namespace RoboGo::io {

    // 匿名命名空间：本文件内部的常量
    namespace {
        // 收包出错后重绑前的退避时间：足够让瞬时抖动过去，又不会让操作手等太久
        constexpr auto kRebindDelay = std::chrono::milliseconds(200);
        // socket 尚未绑定成功时的重试间隔（端口被别的进程占用时走这条路径）
        constexpr auto kBindRetryDelay = std::chrono::milliseconds(500);
        // 请求的内核接收缓冲区大小：高码率图传下减少丢包
        constexpr std::size_t kReceiveBufferBytes = 20 * 1024 * 1024;
    }

    /**
     * @brief 构造视频流接收器并启动后台接收协程。
     * @note 思路：先用 error_code 版本打开并绑定 UDP socket（失败只记日志，绝不抛异常），再启动 detached 的 receive_loop 持续收包；绑定失败时由循环内部周期重试。
     */
    // 共用的 Asio 执行上下文，接收协程也跑在这里
    VideoStreamReceiver::VideoStreamReceiver(boost::asio::io_context &io_context,
                                             // 要绑定的本地地址(IP:端口)
                                             const boost::asio::ip::udp::endpoint &endpoint,
                                             // 每个数据报的消费回调
                                             const std::function<void(const uint8_t *data, size_t size)> &on_receive_packet)
        // 只绑定执行器：真正的 open/bind 放到 OpenAndBind 里做，便于失败重试
        : socket(io_context),
          // 记住目标端点，重绑时复用
          listen_endpoint(endpoint),
          // 拷贝保存回调(shared 语义由 std::function 持有，生命周期随本对象)
          on_receive_packet(on_receive_packet) {
        // 首次绑定失败（最常见原因是端口被上一个没退干净的实例占用）
        if (!OpenAndBind()) {
            SPDLOG_ERROR("视频流首次绑定失败，将在后台每 {}ms 重试一次 endpoint={}:{}",  // 首次绑定失败日志：说明后台仍会按固定间隔重试。
                         kBindRetryDelay.count(),  // 重试间隔，单位毫秒。
                         listen_endpoint.address().to_string(),  // 监听地址文本；下一行给出端口。
                         // 明确告诉现场：客户端仍会启动，只是暂时没有画面
                         listen_endpoint.port());
        }
        // 在 io_context 上分离式启动接收循环；即使当前未绑定成功也要启动，循环内部会重试
        // detached：协程自管理生命周期，不阻塞构造函数
        boost::asio::co_spawn(io_context, receive_loop(), boost::asio::detached);
    }

    /**
     * @brief 以 error_code 方式打开并绑定 UDP socket（可重复调用）。
     * @return true 表示已绑定成功，可以开始收包。
     */
    bool VideoStreamReceiver::OpenAndBind() {
        // 复用错误码，避免异常
        boost::system::error_code error_code;
        // 复用前先关掉旧句柄（重绑路径）
        if (socket.is_open()) {
            // 关闭失败也无所谓，下面会重新 open
            socket.close(error_code);
        }
        // 打开 IPv4 UDP socket
        socket.open(listen_endpoint.protocol(), error_code);
        // 打开失败（描述符耗尽等）
        if (error_code) {
            // 记录原因
            SPDLOG_ERROR("打开视频流socket失败 message={}", error_code.message());
            // 交给上层重试
            return false;
        }
        // 调大接收缓冲区；失败不致命（系统上限可能更低），仅提示实际请求值
        // set_option 是同步调用（底层一次 setsockopt），立即返回，不是异步操作；
        // 这里只是设置缓冲区大小，开销在微秒级，不用担心挡住 IO 线程。
        socket.set_option(boost::asio::socket_base::receive_buffer_size(kReceiveBufferBytes), error_code);
        // 缓冲区设置失败不阻断收包
        if (error_code) {
            SPDLOG_WARN("设置视频流接收缓冲区失败 message={} 请求值={}", error_code.message(), kReceiveBufferBytes);  // setsockopt 失败不致命；记录错误文本和请求的缓冲区字节数。
            // 清掉错误码，继续 bind
            error_code.clear();
        }
        // 绑定监听端口
        socket.bind(listen_endpoint, error_code);
        // 端口被占用/权限不足
        if (error_code) {
            SPDLOG_ERROR("绑定视频流端口失败 endpoint={}:{} message={}（端口可能被其它程序占用）",  // bind 失败日志：提示 endpoint、系统错误及端口占用可能。
                         listen_endpoint.address().to_string(),  // 监听地址文本。
                         listen_endpoint.port(),  // 监听端口。
                         // 现场最常见的原因：上一个 RoboGo 实例还没退干净
                         error_code.message());
            // 关掉半开的 socket，避免句柄泄漏
            socket.close(error_code);
            // 交给上层重试
            return false;
        }
        // 打印实际绑定成功的地址，便于确认端口是否被占用/重绑
        SPDLOG_INFO("视频流接收器已就绪 local_endpoint={} receive_buffer_bytes={}",
                    // 拼成 "ip:port" 便于阅读
                    socket.local_endpoint().address().to_string() + ":" + std::to_string(socket.local_endpoint().port()),
                    // 日志里同时记录请求的缓冲区大小
                    kReceiveBufferBytes);
        // 绑定成功
        return true;
    }

    /**
     * @brief 停止接收器。
     * @note 思路：置 is_running=false 并通过关闭 socket 使正在进行的 async_receive_from 立即返回错误，从而退出循环。
     */
    // 可从主线程调用：只做原子写 + 关闭文件描述符，不阻塞等待协程
    void VideoStreamReceiver::stop() {
        // 记录停止动作，便于排查"画面突然静止"的原因
        SPDLOG_INFO("收到视频流接收器停止请求");
        // relaxed 足够：此标志仅用于本协程的循环条件，不承担跨变量同步职责
        is_running.store(false, std::memory_order_relaxed);
        // 使用 error_code 版本，避免析构/停止路径抛异常
        boost::system::error_code error_code;
        // 关闭 socket 会让挂起中的 async_receive_from 以 operation_aborted 立刻返回
        socket.close(error_code);
        // 关闭失败一般说明 socket 早已关闭或描述符失效
        if (error_code) {
            // 记录失败原因但不向上抛，保证析构安全
            SPDLOG_ERROR("关闭视频流socket失败 message={}", error_code.message());
        }
    }

    /**
     * @brief UDP 接收主协程：循环接收图传数据包并投递给解码管线；出错时自愈重绑。
     * @note 思路：用 65535 字节复用缓冲接收每个 UDP 数据报，记录原始负载（rx）后回调；
     *        收包异常时区分“主动停止”与“运行异常”，后者关闭 socket、退避后重绑。
     *        as_tuple 只收口网络等待错误；日志、回调或内存分配抛出的异常没有在本协程捕获。
     */
    // co_spawn 时进入，直到 stop() 才返回
    boost::asio::awaitable<void> VideoStreamReceiver::receive_loop() {
        // 65535 字节缓冲，足以覆盖 IPv4 UDP 载荷的理论上限；不代表以太网 MTU。
        // 注意：该缓冲在循环内复用，每次迭代覆盖写入；on_receive_packet 必须在本次回调内完成拷贝/解析，
        //       不可跨迭代持有 data 指针，否则下一包到达后内容即被覆盖。
        // 若数据报超过缓冲容量，本层不检查 truncation，也不按私有协议长度字段裁剪。
        std::vector<uint8_t> buffer(65535);
        // 记录每个 UDP 数据报的发送方地址（IP:端口），用于日志与抓包溯源
        boost::asio::ip::udp::endpoint sender_endpoint;
        // 取当前执行器，用于退避定时器
        const auto executor = co_await boost::asio::this_coro::executor;

        // 每轮先检查停止标志，避免 stop 后再发起新的收包
        while (is_running.load(std::memory_order_relaxed)) {
            // 尚未绑定成功（首次失败，或刚被上一个错误路径关掉）
            if (!socket.is_open()) {
                // 重试绑定
                if (!OpenAndBind()) {
                    // 等一会儿再试，避免打满 CPU
                    boost::asio::steady_timer retry_timer(executor, kBindRetryDelay);
                    // 不抛异常
                    co_await retry_timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
                    // 回到循环顶部再试
                    continue;
                }
            }
            /*`async_receive_from` 本来就是回调风格函数。
            它的回调签名是：
            void callback(boost::system::error_code ec, std::size_t bytes_transferred);
            asio 收到数据之后，调用你的回调，塞两个东西给你：
            - `ec`：错误码
            - `bytes_transferred`：实际收到多少字节
             */
            // co_await 挂起当前协程，数据到达后由 IO 线程恢复
            auto [recv_ec, length] = co_await socket.async_receive_from(
                    // 接收缓冲区视图：把 vector 首地址+容量交给 Asio
                    boost::asio::buffer(buffer),
                    // 出参：Asio 回填发送方地址
                    sender_endpoint,
                    /*# 2. `as_tuple(use_awaitable)` 做的事情
                    前面讲过：
                    `use_awaitable`：把回调接口改成可以 `co_await` 的协程版本
                    `as_tuple(...)`：把回调的**一堆参数打包成一个 std::tuple 返回，不抛异常**
                    这个回调有两个参数：`ec`、`len`
                    所以打包出来的 tuple 类型就是：
                     */
                    // 不抛异常，错误码作为返回值
                    boost::asio::as_tuple(boost::asio::use_awaitable));

            // 收包失败：对端关闭 / 端口不可达 / socket 被 stop() 关闭
            if (recv_ec) {
                // stop() 触发的关闭属预期
                if (!is_running.load(std::memory_order_relaxed)) {
                    // 退出循环
                    break;
                }
                SPDLOG_WARN("视频流接收中断 code={} message={}，{}ms 后重绑",  // 接收中断日志：区分主动停止与运行期错误，并告知将退避重绑。
                            static_cast<long long>(recv_ec.value()),  // Asio 错误码数值。
                            recv_ec.message(),  // Asio 错误文本；下一行是重绑等待毫秒数。
                            // 记录原因，现场能凭这条日志区分"网线"与"图传端"
                            kRebindDelay.count());
                // 关闭时的错误码（忽略即可）
                boost::system::error_code close_ec;
                // 关掉当前 socket，下一轮 OpenAndBind 会重新建一个
                socket.close(close_ec);
                // 退避定时器
                boost::asio::steady_timer rebind_timer(executor, kRebindDelay);
                // 不抛异常
                co_await rebind_timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
                // 回到顶部重绑并继续收包
                continue;
            }

#ifndef RM2027_SDK_BUILD
            // 记录发送方地址，用于日志与抓包
            // 拼成 "ip:port" 字符串
            const std::string sender = sender_endpoint.address().to_string() + ":" + std::to_string(sender_endpoint.port());
            // 按 network_capture 格式记录原始视频报文（rx），供复盘
            // 注意：是否真正落盘由 logging 的抓包档位决定（默认只抓 MQTT），这里不做判断。
            // 通道名：标记这是 UDP 图传流量
            RoboGo::logging::log_network_payload("udp-video",
                                                 // 方向：rx 表示接收到的数据
                                                 "rx",
                                                 // 伪话题名：UDP 无 topic，用固定串占位
                                                 "video-stream",
                                                 /*`span` 就是一个轻量的视图，不拷贝数据，只记录：起始地址 + 长度。
                                                - 拿你的 `buffer`（一般是 `std::vector<uint8_t>`）构造一个 span
                                                - `const uint8_t`：代表这块内存只读，不能通过这个 span 去改里面的数据
                                                > 它不是复制 buffer，只是 “指向这块内存”。

                                                 2. `.first(length)`
                                                `span.first(N)`：截取这个 span 的前面 N 个字节，返回一个新的 span 视图。
                                                只取前 `length` 字节，同样不拷贝内存。
                                                  */
                                                 // 从整块缓冲区构造带边界的 span，再取本次实收的 length 字节
                                                 std::span<const uint8_t>(buffer).first(length),
                                                 // 发送方地址，便于多路流溯源
                                                 sender);
#endif
            // 把数据指针与长度交给解码管线
            // 回调内必须完成拷贝/解析，返回后 buffer 可能被下一包覆盖
            on_receive_packet(buffer.data(), length);
        }

        // 协程正常返回前的最后一条日志
        SPDLOG_INFO("视频流接收循环已退出");
    }

}  // namespace RoboGo::io

