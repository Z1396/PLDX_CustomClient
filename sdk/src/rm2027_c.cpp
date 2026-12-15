// rm2027_c.cpp：句柄式 C ABI 实现（异常全捕获、线程局部错误、最小 JSON 解析）。
//
// JSON 解析器只服务于 9 条上行消息的扁平字段，支持 int/double/bool/string；
// bytes 字段用十六进制字符串表示。解析失败一律返回 RM2027_ERR_INVALID_JSON。
//
// 句柄独占一个 rm2027::Client；句柄可从多线程调用，但消息回调在 SDK 的 IO 线程执行。
#include "rm2027_sdk/rm2027_c.h"

#include "message_codec.hpp"
// 内部 JSON 解析与上行字段编码（rm2027_c_json.cpp / rm2027_c_fields.cpp）
#include "rm2027_c_json.hpp"
#include "rm2027_sdk/client.hpp"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace {

// 线程局部错误文本：使 rm_client_last_error() 的返回值不受其它线程调用干扰。
thread_local std::string g_thread_error;
// 返回 const char* 时的临时缓冲：每次调用覆盖写，指针仅在下一次同类调用前有效。
thread_local std::string g_scratch;

// 记录失败原因；空文本表示"清空"。
void SetThreadError(std::string text) { g_thread_error = std::move(text); }

// 内部 JSON 解析与上行字段编码：ParseJsonObject 在 rm2027_c_json.cpp，
// BuildUpstream 在 rm2027_c_fields.cpp，两者均只在 C ABI 层使用。
using rm2027_c_detail::BuildUpstream;
using rm2027_c_detail::JsonObject;
using rm2027_c_detail::ParseJsonObject;

}  // namespace

// 不透明句柄定义：client 字段放在最后声明，析构时最先销毁，确保网络线程先停下。
// 线程安全：cb/user/last_* 由 mutex 保护，count 为原子量；OnMessage 在锁外调用用户回调，
// 因此回调内可以安全地再次调用本文件的任意导出函数（不会再取同一把锁）。
struct rm2027_client {
    // 补齐默认值：port 为空用 3333，client_id 为空用 rm2027_sdk，keep_alive 固定 5s。
    rm2027_client(const char *host, const char *port, const char *client_id, const bool qos1)
        : client(rm2027::Client::Options{host, port == nullptr ? "3333" : port,
                                         client_id == nullptr ? "rm2027_sdk" : client_id, qos1,
                                         5}) {
        client.on_any([this](const std::string_view topic, const std::string_view payload) {
            OnMessage(topic, payload);
        });
    }

    // 覆盖式记录句柄级错误（供其它线程通过 rm_client_last_error 读取）。
    void SetLastError(std::string text) {
        std::lock_guard<std::mutex> lock(mutex);
        last_error_text = std::move(text);
    }

    /**
     * @brief on_any 的转发目标：把下行负载解码成字段 JSON 并回调给 C 调用方。
     * @param topic 原始 topic 视图，仅在本次调用内有效（下面会拷贝成 std::string）。
     * @param payload 原始 protobuf 负载，仅在本次调用内有效。
     * @note 在 SDK 的 IO 线程执行；未登记解码的 topic 直接以 "{}" 回调，而不是丢弃。
     * @note 回调指针在锁内取出、锁外调用，避免用户回调里调用 set_message_cb 造成死锁。
     */
    void OnMessage(const std::string_view topic, const std::string_view payload) {
        const std::string topic_text(topic);
        // 先置为 "{}"：解码失败或类型未内置时，回调仍能拿到合法 JSON。
        std::string fields_json = "{}";
        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        if (rm2027::internal::TypeFromTopic(topic, type)) {
            std::string error;
            auto message = rm2027::internal::DecodeMessage(type, payload, error);
            if (message) {
                fields_json = rm2027::internal::FieldsToJson(*message);
            }
        }

        count.fetch_add(1, std::memory_order_relaxed);
        rm2027_message_cb callback = nullptr;
        void *callback_user = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            last_topic = topic_text;
            last_fields_json = fields_json;
            last_error_text.clear();
            callback = cb;
            callback_user = user;
        }
        if (callback != nullptr) {
            callback(topic_text.c_str(), fields_json.c_str(), callback_user);
        }
    }

    // 用户回调与"最近一条消息"快照，均由 mutex 保护；cb 为空表示未注册。
    rm2027_message_cb cb = nullptr;
    void *user = nullptr;
    mutable std::mutex mutex;
    std::string last_topic;
    std::string last_fields_json = "{}";
    std::string last_error_text;
    // 累计收到的消息条数（含未识别 topic），无锁读取。
    std::atomic<unsigned long long> count{0};

    // 声明在最后：析构时最先销毁，从而先停掉 IO 线程，再释放上面的回调与字符串。
    rm2027::Client client;
};

extern "C" {

/**
 * @brief 创建客户端句柄（不做连接）。
 * @param host broker 地址，必填；空指针或空串返回 NULL。
 * @param port 端口字符串，NULL 时用 3333。
 * @param client_id MQTT client id，NULL 时用 rm2027_sdk。
 * @param subscribe_qos1 非 0 表示下行订阅使用 QoS1，否则 QoS0。
 * @return 新句柄；失败返回 NULL，原因通过 rm_client_last_error(NULL) 获取。
 * @note 内存不足与其它异常分别给出可区分的错误文本，但不暴露 C++ 类型。
 */
RM2027_API rm2027_client *rm_client_new(const char *host, const char *port,
                                        const char *client_id, const int subscribe_qos1) {
    try {
        // 每次进入导出函数先清空线程错误，避免上一次调用的残留文案误导调用方。
        g_thread_error.clear();
        if (host == nullptr || host[0] == '\0') {
            SetThreadError("host 不能为空");
            return nullptr;
        }
        return new rm2027_client(host, port, client_id, subscribe_qos1 != 0);
    } catch (const std::bad_alloc &) {
        SetThreadError("内存不足");
        return nullptr;
    } catch (...) {
        SetThreadError("创建客户端失败");
        return nullptr;
    }
}

// 销毁句柄；内部析构会先停止 SDK 网络线程，因此无需事先调用 rm_client_stop。传 NULL 安全。
RM2027_API void rm_client_destroy(rm2027_client *client) {
    try {
        delete client;
    } catch (...) {
        // 析构中的异常同样不得穿越 C 边界。
    }
}

/**
 * @brief 启动后台 IO 线程；非阻塞，重复调用无副作用。
 * @return RM2027_OK；client 为空返回 RM2027_ERR_INVALID_ARG，异常返回 RM2027_ERR_INTERNAL。
 */
RM2027_API int rm_client_start(rm2027_client *client) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        client->client.start();
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("start 异常");
        return RM2027_ERR_INTERNAL;
    }
}

// 停止并回收 IO 线程；可重复调用，NULL 返回 RM2027_ERR_INVALID_ARG。
RM2027_API int rm_client_stop(rm2027_client *client) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return RM2027_ERR_INVALID_ARG;
        }
        client->client.stop();
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("stop 异常");
        return RM2027_ERR_INTERNAL;
    }
}

/**
 * @brief 按 topic 解析 JSON 并发送一条上行消息。
 * @param client 句柄，不能为空。
 * @param topic proto 消息名，必须是 9 条上行消息之一。
 * @param json 扁平 JSON object 文本，键名即 proto 字段名。
 * @return RM2027_OK 表示已交给 SDK 发布；其余错误码见 rm2027_c.h。
 * @note 错误按阶段区分：空指针 INVALID_ARG、topic 未登记 UNKNOWN_TOPIC、
 *       非上行 UNSUPPORTED、JSON 语法或字段错误 INVALID_JSON、发送失败 NOT_CONNECTED、异常 INTERNAL。
 * @note JSON 语法错误与字段类型/未知字段错误共用 INVALID_JSON，错误文本前缀区分阶段。
 */
RM2027_API int rm_client_send_json(rm2027_client *client, const char *topic, const char *json) {
    try {
        g_thread_error.clear();
        if (client == nullptr || topic == nullptr || json == nullptr) {
            SetThreadError("client/topic/json 不能为空");
            return RM2027_ERR_INVALID_ARG;
        }

        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        if (!rm2027::internal::TypeFromTopic(topic, type)) {
            SetThreadError(std::string("未知 topic: ") + topic);
            return RM2027_ERR_UNKNOWN_TOPIC;
        }
        if (!rm2027::internal::IsUpstream(type)) {
            SetThreadError("该 topic 不是上行消息，不能发送");
            return RM2027_ERR_UNSUPPORTED;
        }

        // 解析与字段校验的失败都同时写入线程局部与句柄级错误：
        // 前者供当前线程立即取用，后者保证其它线程或稍后查询也能看到原因。
        JsonObject object;
        std::string error;
        if (!ParseJsonObject(json, object, error)) {
            SetThreadError("非法 JSON: " + error);
            client->SetLastError(g_thread_error);
            return RM2027_ERR_INVALID_JSON;
        }

        std::unique_ptr<rm2027::Message> message;
        if (!BuildUpstream(type, object, message, error)) {
            SetThreadError("字段错误: " + error);
            client->SetLastError(g_thread_error);
            return RM2027_ERR_INVALID_JSON;
        }

        // 到这里编码已完成，send() 的失败基本都是未连接或会话刚断，故统一映射成 NOT_CONNECTED。
        if (!client->client.send(std::move(message))) {
            std::string reason = client->client.last_error();
            if (reason.empty()) {
                reason = "发送失败";
            }
            SetThreadError(reason);
            client->SetLastError(reason);
            return RM2027_ERR_NOT_CONNECTED;
        }
        // 成功时清空句柄级错误，避免上一次失败的文案残留成误导信息。
        client->SetLastError(std::string{});
        return RM2027_OK;
    } catch (const std::exception &error) {
        SetThreadError(error.what());
        return RM2027_ERR_INTERNAL;
    } catch (...) {
        SetThreadError("send_json 异常");
        return RM2027_ERR_INTERNAL;
    }
}

// 设置/取消消息回调：cb 为空表示取消；user 原样透传给回调，句柄不接管其所有权。
RM2027_API void rm_client_set_message_cb(rm2027_client *client, rm2027_message_cb cb, void *user) {
    try {
        g_thread_error.clear();
        if (client == nullptr) {
            SetThreadError("client 为空");
            return;
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        client->cb = cb;
        client->user = user;
    } catch (...) {
        SetThreadError("set_message_cb 异常");
    }
}

/**
 * @brief 取最近一次错误文本。
 * @param client 句柄，可为 NULL（此时只能返回本线程记录的错误）。
 * @return 指向线程局部缓冲的字符串，调用方不得释放；该缓冲会被本线程后续的
 *         last_error/message_name/message_fields_json 调用覆盖。
 * @note 取值优先级：本线程刚发生的错误 > 句柄级错误（后台线程写入）> SDK 记录的连接/解析错误。
 */
RM2027_API const char *rm_client_last_error(rm2027_client *client) {
    try {
        if (!g_thread_error.empty()) {
            return g_thread_error.c_str();
        }
        if (client == nullptr) {
            return "";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_error_text;
        if (g_scratch.empty()) {
            // C ABI 层没有错误时，回退到 SDK 后台线程记录的最近一次连接/解析错误。
            g_scratch = client->client.last_error();
        }
        return g_scratch.c_str();
    } catch (...) {
        return "last_error 异常";
    }
}

// 累计收到的消息条数；client 为空返回 0，且不修改错误文本。
RM2027_API unsigned long long rm_client_message_count(rm2027_client *client) {
    try {
        return client == nullptr ? 0ULL : client->count.load(std::memory_order_relaxed);
    } catch (...) {
        return 0ULL;
    }
}

// 最近一条消息的 topic；返回的是线程局部副本，下一次调用 last_error/message_name/fields_json 后失效。
RM2027_API const char *rm_client_message_name(rm2027_client *client) {
    try {
        if (client == nullptr) {
            return "";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_topic;
        return g_scratch.c_str();
    } catch (...) {
        return "";
    }
}

// 最近一条消息的字段 JSON；未内置解码的 topic 为 "{}"。返回缓冲的生命周期同上。
RM2027_API const char *rm_client_message_fields_json(rm2027_client *client) {
    try {
        if (client == nullptr) {
            return "{}";
        }
        std::lock_guard<std::mutex> lock(client->mutex);
        g_scratch = client->last_fields_json;
        return g_scratch.c_str();
    } catch (...) {
        return "{}";
    }
}

}  // extern "C"
