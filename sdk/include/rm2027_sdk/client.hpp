// client.hpp：RM2027 独立 C++ 通信客户端（pimpl，仅暴露原生结构体与类型回调）。
//
// 线程与生命周期契约：
// - start() 非阻塞：内部创建 IO 线程并立即返回；stop() 可重复调用，析构时自动 stop()。
// - 所有消息回调（on<T>/on_any）都在 SDK 的 IO 线程执行。回调内禁止阻塞、禁止长时间持锁；
//   如回调内调用 stop()，当前实现会 detach 该 IO 线程，请避免在回调中销毁 Client。
// - send(std::unique_ptr<Message>) 取得消息所有权，完成序列化/投递后由 SDK 释放。
// - 断线自动重连：100ms 起指数退避，上限 5s；重连成功后恢复全部下行订阅。
// - 公共头不依赖 protobuf/MQTT 头文件，内部实现通过 pimpl 完全隐藏。
#pragma once

// 固定宽度整数：keep_alive_seconds。
#include <cstdint>
// std::function：类型擦除的消息回调。
#include <functional>
// std::unique_ptr：pimpl 与消息所有权转移。
#include <memory>
// std::string：地址、client id、错误文本。
#include <string>
// std::string_view：on_any 的零拷贝 topic/payload 切片。
#include <string_view>
// std::is_base_of：回调消息类型的编译期检查。
#include <type_traits>
// std::vector：订阅状态列表。
#include <vector>
#include "rm2027_sdk/messages.hpp"

namespace rm2027 {

// 单条下行 topic 的 SUBACK 结果（granted_qos=-1 表示尚未收到确认）。
struct SubscriptionResult {
    // 订阅 topic / proto 消息名。
    std::string topic;
    // 是否订阅成功（SUBACK 返回的 QoS 非失败值）。
    bool ok = false;
    // 服务器授予的 QoS：0/1；-1 表示尚未收到或订阅失败。
    int granted_qos = -1;
};

// MQTT 客户端主类（PIMPL 封装）。
class Client {
// 公共接口。
public:
    // 连接参数。host/port 直接对应 MQTT broker 的地址与端口。
    struct Options {
        // broker 主机名或 IP。
        std::string host = "127.0.0.1";
        // broker 端口，字符串形式以兼容 URL/配置读取。
        std::string port = "3333";
        // MQTT client id；同一 broker 上重复 id 可能互踢，调用方应保证唯一。
        std::string client_id = "rm2027_sdk";
        // true=请求 QoS1 订阅；false=QoS0。
        bool subscribe_qos1 = true;
        // MQTT keep alive 秒数，断线检测依赖该周期。
        std::uint16_t keep_alive_seconds = 5;
    };

    // 按给定选项构造客户端；此时不建立连接。
    explicit Client(Options options);
    // 析构前自动 stop；不应在 IO 回调中销毁对象。
    ~Client();

    // pimpl 持有唯一资源，禁止拷贝，避免两个对象重复停止同一 IO 线程。
    Client(const Client &) = delete;
    // 禁止拷贝赋值。
    Client &operator=(const Client &) = delete;

    // 启动后台 IO 线程；重复调用无副作用。
    void start();
    // 停止并回收 IO 线程；可重复调用。停止后可再次 start()。
    void stop();

    // 是否处于已启动（IO 线程运行）状态，不等同于 MQTT 已连接。
    [[nodiscard]] bool is_running() const;
    // 是否已完成 MQTT 连接；断线重连期间为 false。
    [[nodiscard]] bool is_connected() const;

    /**
     * @brief 发送一条上行消息。
     * @param message 消息独占指针，所有权转移给 SDK；调用后不得再访问。
     * @return true=已交给发送链路；false=未运行/未连接、类型不支持或序列化失败。
     * @note 仅接受协议支持的上行消息；失败原因通过 last_error() 获取。
     */
    bool send(std::unique_ptr<Message> message);

    /**
     * @brief 注册某个原生消息类型的回调（仅内置下行类型有效）。
     * @tparam T rm2027::Message 的派生消息类型。
     * @param callback 接收独占消息指针的回调；在 SDK IO 线程执行。
     * @note 重复注册同一 T 会覆盖旧回调；消息指针只在回调期间及其后由回调独占，
     *       回调结束后若未保存/转移，unique_ptr 自动释放。
     */
    template <typename T>
    // 注册按消息类型分发的回调。
    void on(std::function<void(std::unique_ptr<T>)> callback) {
        // 编译期阻止注册与协议消息无关的类型。
        static_assert(std::is_base_of_v<Message, T>, "回调类型必须是 rm2027::Message 的派生类");
        // 按 T 的静态消息类型注册统一的 Message 回调。
        SetHandler(T::kType,
                   // 回调 lambda 开始：转发到用户 handler。
                   [callback = std::move(callback)](std::unique_ptr<Message> message) {
                       // 内部对象实际类型就是 T；release + static_cast 重建独占指针，避免拷贝。
                       callback(std::unique_ptr<T>(static_cast<T *>(message.release())));
                   // lambda 结束。
                   });
    }

    // 可选：接收所有下行 topic 的原始 protobuf 负载。回调在 IO 线程执行。
    // topic/payload 视图只在回调期间有效，需要保留时必须复制成 std::string。
    void on_any(std::function<void(std::string_view topic, std::string_view payload)> callback);

    // 最近一次 SUBACK 的逐 topic 结果（线程安全副本）。
    [[nodiscard]] std::vector<SubscriptionResult> subscription_status() const;

    // 最近一次错误的文本描述（线程安全副本）；无错误时可能为空。
    [[nodiscard]] std::string last_error() const;

// 内部实现。
private:
    // 注册类型擦除后的下行处理器，供模板 on<T> 调用。
    void SetHandler(MessageType type, std::function<void(std::unique_ptr<Message>)> handler);

    // pimpl 前置声明：隐藏 Asio/MQTT/protobuf 等第三方类型。
    struct Impl;
    // 内部实现独占指针。
    std::unique_ptr<Impl> impl_;
};

}  // namespace rm2027
