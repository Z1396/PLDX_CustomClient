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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "rm2027_sdk/messages.hpp"
namespace rm2027 {

// 单条下行 topic 的 SUBACK 结果（granted_qos=-1 表示尚未收到确认）。
struct SubscriptionResult {
    std::string topic;
    bool ok = false;
    int granted_qos = -1;
};

class Client {
public:
    // 连接参数。host/port 直接对应 MQTT broker 的地址与端口。
    struct Options {
        std::string host = "127.0.0.1";
        std::string port = "3333";
        std::string client_id = "rm2027_sdk";
        bool subscribe_qos1 = true;
        std::uint16_t keep_alive_seconds = 5;
    };

    explicit Client(Options options);
    ~Client();

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // 启动后台 IO 线程；重复调用无副作用。
    void start();
    // 停止并回收 IO 线程；可重复调用。停止后可再次 start()。
    void stop();

    [[nodiscard]] bool is_running() const;
    [[nodiscard]] bool is_connected() const;

    // 发送一条上行消息；返回 false 时可通过 last_error() 查看原因。
    // 仅接受 9 条上行消息；消息所有权转移给 SDK。
    bool send(std::unique_ptr<Message> message);

    // 注册某个原生消息类型的回调（仅 6 条内置下行有效）。回调在 IO 线程执行。
    template <typename T>
    void on(std::function<void(std::unique_ptr<T>)> callback) {
        static_assert(std::is_base_of_v<Message, T>, "回调类型必须是 rm2027::Message 的派生类");
        SetHandler(T::kType,
                   [callback = std::move(callback)](std::unique_ptr<Message> message) {
                       callback(std::unique_ptr<T>(static_cast<T *>(message.release())));
                   });
    }

    // 可选：接收所有下行 topic 的原始 protobuf 负载。回调在 IO 线程执行。
    void on_any(std::function<void(std::string_view topic, std::string_view payload)> callback);

    // 最近一次 SUBACK 的逐 topic 结果（线程安全副本）。
    [[nodiscard]] std::vector<SubscriptionResult> subscription_status() const;

    // 最近一次错误的文本描述（线程安全副本）。
    [[nodiscard]] std::string last_error() const;

private:
    void SetHandler(MessageType type, std::function<void(std::unique_ptr<Message>)> handler);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rm2027
