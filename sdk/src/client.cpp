// client.cpp：RM2027 SDK 客户端实现（pimpl）。
//
// 异步模型与仓库主程序一致：Boost.Asio 协程 + async_mqtt，一轮「握手→连接→订阅→收包」，
// 失败后按 100ms→5s 指数退避重连并重新订阅。所有回调均在 IO 线程执行。
#include "rm2027_sdk/client.hpp"
#include "message_codec.hpp"
#include "protocol/message_metadata.hpp"
#include <async_mqtt/all.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace rm2027 {
namespace {

using MqttAsyncClient =
        async_mqtt::client<async_mqtt::protocol_version::v3_1_1, async_mqtt::protocol::mqtt>;

constexpr std::chrono::milliseconds kBackoffInitial{100};
constexpr std::chrono::milliseconds kBackoffMax{5000};
constexpr std::uint32_t kBackoffMaxShift = 6;

[[nodiscard]] std::chrono::milliseconds ComputeBackoff(const std::uint32_t failures) {
    const std::uint32_t exponent = failures <= 1 ? 0 : std::min(failures - 1, kBackoffMaxShift);
    const auto delay = kBackoffInitial * (1u << exponent);
    return delay > kBackoffMax ? kBackoffMax
                               : std::chrono::duration_cast<std::chrono::milliseconds>(delay);
}

[[nodiscard]] boost::asio::awaitable<void> PublishMessage(std::shared_ptr<MqttAsyncClient> client,
                                                          std::string topic, std::string payload) {
    try {
        const auto packet_id = client->acquire_unique_packet_id();
        if (!packet_id.has_value()) {
            SPDLOG_WARN("RM2027 SDK 发送跳过：会话未就绪 topic={} bytes={}", topic, payload.size());
            co_return;
        }
        const auto [error_code, result] = co_await client->async_publish(
                async_mqtt::v3_1_1::publish_packet{*packet_id, topic, payload,
                                                   async_mqtt::qos::at_least_once},
                boost::asio::as_tuple(boost::asio::use_awaitable));
        if (error_code) {
            SPDLOG_DEBUG("RM2027 SDK 发送失败 topic={} code={} message={}", topic,
                         static_cast<long long>(error_code.value()), error_code.message());
        }
    } catch (const std::exception &error) {
        SPDLOG_WARN("RM2027 SDK 发送异常 topic={} message={}", topic, error.what());
    } catch (...) {
        SPDLOG_WARN("RM2027 SDK 发送未知异常 topic={}", topic);
    }
    co_return;
}

}  // namespace

struct Client::Impl {
    explicit Impl(Options options_in) : options(std::move(options_in)) {
        if (options.client_id.empty()) {
            options.client_id = "rm2027_sdk";
        }
        if (options.host.empty()) {
            options.host = "127.0.0.1";
        }
        if (options.port.empty()) {
            options.port = "3333";
        }
    }

    void SetError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
        last_error_text = std::move(text);
    }

    [[nodiscard]] bool IsDownstreamSubscribed(std::string_view topic) const {
        const auto *metadata = RoboGo::protocol::FindMessageMetadata(topic);
        return metadata != nullptr &&
               metadata->direction == RoboGo::protocol::MessageDirection::Downstream &&
               metadata->client_usage != RoboGo::protocol::ClientUsage::NotSubscribed;
    }

    void Dispatch(const std::string &topic, const std::string &payload) {
        received.fetch_add(1, std::memory_order_relaxed);

        MessageType type = MessageType::GameStatus;
        const bool known = internal::TypeFromTopic(topic, type);

        std::function<void(std::unique_ptr<Message>)> handler;
        if (known) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = handlers.find(type);
            if (it != handlers.end()) {
                handler = it->second;
            }
        }
        if (handler) {
            std::string error;
            auto message = internal::DecodeMessage(type, payload, error);
            if (message) {
                handler(std::move(message));
            } else {
                SPDLOG_DEBUG("RM2027 SDK 下行解析失败 topic={} error={}", topic, error);
            }
        }

        std::function<void(std::string_view, std::string_view)> any;
        {
            std::lock_guard<std::mutex> lock(mutex);
            any = any_handler;
        }
        if (any) {
            any(topic, payload);
        }
    }

    boost::asio::awaitable<void> Run() {
        const auto executor = co_await boost::asio::this_coro::executor;
        while (running.load(std::memory_order_relaxed)) {
            try {
                auto client = std::make_shared<MqttAsyncClient>(executor);
                client->set_pingresp_recv_timeout(std::chrono::seconds(5));

                const auto [handshake_ec] = co_await client->async_underlying_handshake(
                        options.host, options.port,
                        boost::asio::as_tuple(boost::asio::use_awaitable));
                if (handshake_ec) {
                    SetError("握手失败: " + handshake_ec.message());
                } else {
                    auto [start_ec, connack] = co_await client->async_start(
                            async_mqtt::v3_1_1::connect_packet{true, options.keep_alive_seconds,
                                                               options.client_id},
                            boost::asio::as_tuple(boost::asio::use_awaitable));
                    if (start_ec) {
                        SetError("连接失败: " + start_ec.message());
                    } else {
                        std::vector<async_mqtt::topic_subopts> subscriptions;
                        std::vector<std::string> topic_names;
                        for (const auto &metadata : RoboGo::protocol::AllMessageMetadata()) {
                            if (metadata.direction ==
                                        RoboGo::protocol::MessageDirection::Downstream &&
                                metadata.client_usage !=
                                        RoboGo::protocol::ClientUsage::NotSubscribed) {
                                topic_names.emplace_back(metadata.topic);
                                subscriptions.emplace_back(
                                        topic_names.back(),
                                        options.subscribe_qos1 ? async_mqtt::qos::at_least_once
                                                               : async_mqtt::qos::at_most_once);
                            }
                        }

                        const auto packet_id = client->acquire_unique_packet_id();
                        if (!packet_id.has_value()) {
                            SetError("订阅失败：无可用报文 ID");
                        } else {
                            auto [subscribe_ec, suback] = co_await client->async_subscribe(
                                    async_mqtt::v3_1_1::subscribe_packet{
                                            *packet_id, async_mqtt::force_move(subscriptions)},
                                    boost::asio::as_tuple(boost::asio::use_awaitable));

                            std::vector<SubscriptionResult> status;
                            bool all_ok = !subscribe_ec && suback.has_value();
                            if (all_ok) {
                                const auto &entries = suback->entries();
                                status.reserve(topic_names.size());
                                for (std::size_t i = 0; i < topic_names.size(); ++i) {
                                    SubscriptionResult item;
                                    item.topic = topic_names[i];
                                    if (i < entries.size()) {
                                        switch (entries[i]) {
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_0:
                                                item.ok = true;
                                                item.granted_qos = 0;
                                                break;
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_1:
                                                item.ok = true;
                                                item.granted_qos = 1;
                                                break;
                                            case async_mqtt::suback_return_code::
                                                    success_maximum_qos_2:
                                                item.ok = true;
                                                item.granted_qos = 2;
                                                break;
                                            case async_mqtt::suback_return_code::failure:
                                                break;
                                        }
                                    }
                                    if (!item.ok) {
                                        all_ok = false;
                                    }
                                    status.push_back(std::move(item));
                                }
                            }
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                subscription_status = status;
                            }

                            if (!all_ok) {
                                SetError(subscribe_ec ? "订阅失败: " + subscribe_ec.message()
                                                      : "SUBACK 存在失败 topic");
                            } else {
                                failures = 0;
                                connected.store(true, std::memory_order_release);
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    active = client;
                                }
                                SPDLOG_INFO("RM2027 SDK 已连接 {}:{} client_id={} 订阅={}",
                                            options.host, options.port, options.client_id,
                                            status.size());

                                while (running.load(std::memory_order_relaxed) &&
                                       connected.load(std::memory_order_relaxed)) {
                                    auto [recv_ec, packet] = co_await client->async_recv(
                                            boost::asio::as_tuple(boost::asio::use_awaitable));
                                    if (recv_ec) {
                                        SetError("收包中断: " + recv_ec.message());
                                        break;
                                    }
                                    if (!packet.has_value()) {
                                        SetError("连接已被对端关闭");
                                        break;
                                    }
                                    packet->visit(async_mqtt::overload{
                                            [this](const async_mqtt::v3_1_1::publish_packet &p) {
                                                Dispatch(p.topic(), p.payload());
                                            },
                                            [](auto const &) {}});
                                }

                                connected.store(false, std::memory_order_release);
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    active.reset();
                                }
                                co_await client->async_close(
                                        boost::asio::as_tuple(boost::asio::use_awaitable));
                            }
                        }
                    }
                }
            } catch (const boost::system::system_error &error) {
                SetError("网络异常: " + error.code().message());
            } catch (const std::exception &error) {
                SetError(std::string("异常: ") + error.what());
            } catch (...) {
                SetError("未知异常");
            }

            if (!running.load(std::memory_order_relaxed)) {
                break;
            }
            ++failures;
            const auto delay = ComputeBackoff(failures);
            SPDLOG_WARN("RM2027 SDK 将在 {}ms 后重连 {}:{}", delay.count(), options.host,
                        options.port);
            boost::asio::steady_timer timer(executor, delay);
            auto [timer_ec] = co_await timer.async_wait(
                    boost::asio::as_tuple(boost::asio::use_awaitable));
            (void)timer_ec;
        }

        connected.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex);
            active.reset();
        }
        SPDLOG_INFO("RM2027 SDK IO 循环退出");
        co_return;
    }

    Options options;
    mutable std::mutex mutex;
    std::map<MessageType, std::function<void(std::unique_ptr<Message>)>> handlers;
    std::function<void(std::string_view, std::string_view)> any_handler;
    std::vector<SubscriptionResult> subscription_status;
    std::string last_error_text;

    std::atomic<bool> running{false};
    std::atomic<bool> connected{false};
    std::atomic<std::uint64_t> received{0};

    std::shared_ptr<boost::asio::io_context> io;
    std::thread thread;
    std::shared_ptr<MqttAsyncClient> active;  // 受 mutex 保护
    std::uint32_t failures = 0;               // 仅 IO 线程访问
};

Client::Client(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}

Client::~Client() { stop(); }

void Client::start() {
    if (!impl_) {
        return;
    }
    if (impl_->running.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    impl_->failures = 0;
    impl_->connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->subscription_status.clear();
        impl_->active.reset();
    }

    auto io = std::make_shared<boost::asio::io_context>();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->io = io;
    }
    // 先投递协程再启动线程，避免 io_context 因暂无任务而立即返回。
    boost::asio::co_spawn(*io, impl_->Run(), boost::asio::detached);
    impl_->thread = std::thread([io]() {
        try {
            io->run();
        } catch (...) {
        }
    });
}

void Client::stop() {
    if (!impl_) {
        return;
    }
    impl_->running.store(false, std::memory_order_release);

    std::shared_ptr<boost::asio::io_context> io;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        io = impl_->io;
        impl_->io.reset();
    }
    if (io) {
        io->stop();
    }
    if (impl_->thread.joinable()) {
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            // 在 IO 线程回调里停止：无法 join 自己，交给线程退出后释放。
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    impl_->connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->active.reset();
    }
}

bool Client::is_running() const {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

bool Client::is_connected() const {
    return impl_ && impl_->connected.load(std::memory_order_acquire);
}

bool Client::send(std::unique_ptr<Message> message) {
    if (!impl_) {
        return false;
    }
    if (!message) {
        impl_->SetError("消息为空");
        return false;
    }
    const MessageType type = message->message_type;
    if (!internal::IsUpstream(type)) {
        impl_->SetError("send() 仅支持 9 条上行消息");
        return false;
    }

    std::string payload;
    std::string error;
    if (!internal::EncodeMessage(*message, payload, error)) {
        impl_->SetError(error.empty() ? "序列化失败" : error);
        return false;
    }

    std::shared_ptr<MqttAsyncClient> client;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->connected.load(std::memory_order_acquire) || !impl_->active) {
            impl_->last_error_text = "客户端未连接";
            return false;
        }
        client = impl_->active;
    }

    const std::string topic(internal::TopicOf(type));
    boost::asio::co_spawn(client->get_executor(),
                          PublishMessage(client, topic, std::move(payload)),
                          boost::asio::detached);
    return true;
}

void Client::on_any(
        std::function<void(std::string_view topic, std::string_view payload)> callback) {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->any_handler = std::move(callback);
}

void Client::SetHandler(MessageType type,
                        std::function<void(std::unique_ptr<Message>)> handler) {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->handlers[type] = std::move(handler);
}

std::vector<SubscriptionResult> Client::subscription_status() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->subscription_status;
}

std::string Client::last_error() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->last_error_text;
}

}  // namespace rm2027
