// rm2027_c.cpp：句柄式 C ABI 实现（异常全捕获、线程局部错误、最小 JSON 解析）。
//
// JSON 解析器只服务于 9 条上行消息的扁平字段，支持 int/double/bool/string；
// bytes 字段用十六进制字符串表示。解析失败一律返回 RM2027_ERR_INVALID_JSON。
//
// 句柄独占一个 rm2027::Client；句柄可从多线程调用，但消息回调在 SDK 的 IO 线程执行。
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include "rm2027_sdk/rm2027_c.h"

// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include "message_codec.hpp"
// 内部 JSON 解析与上行字段编码（rm2027_c_json.cpp / rm2027_c_fields.cpp）
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include "rm2027_c_json.hpp"
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include "rm2027_sdk/client.hpp"
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <atomic>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <cmath>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <cstdint>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <cstdlib>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <cstring>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <initializer_list>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <map>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <memory>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <mutex>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <string>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
#include <string_view>
// 依赖声明：保持原有 include 顺序；此头文件提供对应 C ABI 符号与错误码。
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
// 引入内部 JSON/上行构造符号，C 导出函数直接复用内部实现。
using rm2027_c_detail::JsonObject;
// 引入内部 JSON/上行构造符号，C 导出函数直接复用内部实现。
using rm2027_c_detail::ParseJsonObject;

}  // namespace

// 不透明句柄定义：client 字段放在最后声明，析构时最先销毁，确保网络线程先停下。
// 线程安全：cb/user/last_* 由 mutex 保护，count 为原子量；OnMessage 在锁外调用用户回调，
// 因此回调内可以安全地再次调用本文件的任意导出函数（不会再取同一把锁）。
struct rm2027_client {
    // 补齐默认值：port 为空用 3333，client_id 为空用 rm2027_sdk，keep_alive 固定 5s。
    rm2027_client(const char *host, const char *port, const char *client_id, const bool qos1)
        // 聚合构造 Options：host/port/client_id/qos1/keep_alive；NULL 的端口和 client_id 在这里替换为默认值。
        : client(rm2027::Client::Options{host, port == nullptr ? "3333" : port,
                                         // 参数续行：默认 client_id 与 QoS 标志。
                                         client_id == nullptr ? "rm2027_sdk" : client_id, qos1,
                                         // 参数续行：回调注册选项。
                                         5}) {
        // 注册原始 topic/payload 回调；SDK 在 IO 线程调用，OnMessage 内再解码为字段 JSON。
        client.on_any([this](const std::string_view topic, const std::string_view payload) {
            // 转入句柄成员函数，由它更新快照并调用 C 用户回调。
            OnMessage(topic, payload);
        // lambda 回调结束。
        });
    }

    // 覆盖式记录句柄级错误（供其它线程通过 rm_client_last_error 读取）。
    void SetLastError(std::string text) {
        // 独占锁定句柄回调、最近消息和错误文本；锁的作用域结束自动释放。
        std::lock_guard<std::mutex> lock(mutex);
        // 移动保存最新句柄级错误，供其他线程通过 rm_client_last_error 查询。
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
        // 把仅在回调期间有效的 topic_view 复制为拥有所有权的字符串，供解锁后回调使用。
        const std::string topic_text(topic);
        // 先置为 "{}"：解码失败或类型未内置时，回调仍能拿到合法 JSON。
        std::string fields_json = "{}";
        // 给类型输出参数一个确定初值；只有 TypeFromTopic 成功后才使用它。
        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        // 按 topic 查找已登记类型；未识别 topic 保留默认 "{}"，但仍计入消息数并触发回调。
        if (rm2027::internal::TypeFromTopic(topic, type)) {
            // 接收 protobuf 解码失败原因；成功路径不使用该文本。
            std::string error;
            // 在 IO 线程同步解析 payload 并持有解码对象；返回 nullptr 时丢弃详细错误并保留 "{}"。
            auto message = rm2027::internal::DecodeMessage(type, payload, error);
            // 仅在 protobuf 解码成功且类型受支持时生成字段 JSON。
            if (message) {
                // 将具体消息转换为 JSON 字符串；随后局部 message 自动释放。
                fields_json = rm2027::internal::FieldsToJson(*message);
            }
        }

        // 原子累加接收计数；relaxed 足够，因为计数不参与其他共享状态的同步。
        count.fetch_add(1, std::memory_order_relaxed);
        // 在锁外调用前保存函数指针副本，空指针表示未注册。
        rm2027_message_cb callback = nullptr;
        // 保存调用方上下文指针；SDK 不拥有也不解引用它。
        void *callback_user = nullptr;
        {
            // 独占锁定句柄回调、最近消息和错误文本；锁的作用域结束自动释放。
            std::lock_guard<std::mutex> lock(mutex);
            // 更新最近消息 topic 快照。
            last_topic = topic_text;
            // 更新最近消息字段 JSON 快照，字符串复制发生在锁内。
            last_fields_json = fields_json;
            // 收到新消息后清除句柄级旧错误，表示本次消息处理路径未记录错误。
            last_error_text.clear();
            // 复制当前 C 回调指针，避免解锁后与 set_message_cb 的写入竞争。
            callback = cb;
            // 复制与回调配套的用户上下文。
            callback_user = user;
        }
        // 只有调用方注册了回调才进入用户代码。
        if (callback != nullptr) {
            // 在锁外调用用户回调；两个 C 字符串仅在本次调用及 topic_text/fields_json 存活期间有效。
            callback(topic_text.c_str(), fields_json.c_str(), callback_user);
        }
    }

    // 用户回调与"最近一条消息"快照，均由 mutex 保护；cb 为空表示未注册。
    rm2027_message_cb cb = nullptr;
    // 传给 cb 的不透明用户上下文，生命周期由调用方保证。
    void *user = nullptr;
    // 保护回调表与最近消息/错误快照；mutable 使只读查询函数也能加锁。
    mutable std::mutex mutex;
    // 最近一条消息的 topic 拥有型快照。
    std::string last_topic;
    // 最近一条消息的字段 JSON，初始为合法空对象。
    std::string last_fields_json = "{}";
    // 句柄级错误，可由后台线程更新并由其他线程读取。
    std::string last_error_text;
    // 累计收到的消息条数（含未识别 topic），无锁读取。
    std::atomic<unsigned long long> count{0};

    // 声明在最后：析构时最先销毁，从而先停掉 IO 线程，再释放上面的回调与字符串。
    rm2027::Client client;
};

// 以下函数使用 C 链接与默认可见性，供 dlsym/ctypes 调用。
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
                                        // 参数续行：client_id 与 QoS1 开关。
                                        const char *client_id, const int subscribe_qos1) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 每次进入导出函数先清空线程错误，避免上一次调用的残留文案误导调用方。
        g_thread_error.clear();
        // host 是建立连接的必要参数，空指针或空串直接拒绝。
        if (host == nullptr || host[0] == '\0') {
            // 只记录到当前线程；新句柄尚不存在，无法写句柄级错误。
            SetThreadError("host 不能为空");
            // 参数或创建失败，向 C 返回空句柄。
            return nullptr;
        }
        // 在堆上创建不透明句柄；成功时所有权交给 C 调用方，必须由 rm_client_destroy 释放。
        return new rm2027_client(host, port, client_id, subscribe_qos1 != 0);
    // 捕获内存分配失败：记录线程错误并返回空句柄。
    } catch (const std::bad_alloc &) {
        // 写入当前线程可读取的内存不足信息。
        SetThreadError("内存不足");
        // 参数或创建失败，向 C 返回空句柄。
        return nullptr;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 使用不暴露 C++ 异常类型的通用错误文案。
        SetThreadError("创建客户端失败");
        // 参数或创建失败，向 C 返回空句柄。
        return nullptr;
    }
}

// 销毁句柄；内部析构会先停止 SDK 网络线程，因此无需事先调用 rm_client_stop。传 NULL 安全。
RM2027_API void rm_client_destroy(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 销毁句柄；delete nullptr 安全，析构链会停止 SDK 网络线程。
        delete client;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 析构中的异常同样不得穿越 C 边界。
    }
}

/**
 * @brief 启动后台 IO 线程；非阻塞，重复调用无副作用。
 * @return RM2027_OK；client 为空返回 RM2027_ERR_INVALID_ARG，异常返回 RM2027_ERR_INTERNAL。
 */
RM2027_API int rm_client_start(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 导出调用开始时清除当前线程的旧错误，避免本次成功后仍读到上次失败。
        g_thread_error.clear();
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 记录空句柄参数错误。
            SetThreadError("client 为空");
            // 向调用方返回统一的空指针/非法参数错误码。
            return RM2027_ERR_INVALID_ARG;
        }
        // 转发到 C++ Client::start；该调用非阻塞并启动后台 IO 线程。
        client->client.start();
        // 操作成功完成。
        return RM2027_OK;
    // 捕获标准异常并映射为内部错误。
    } catch (const std::exception &error) {
        // 把异常信息复制到线程局部字符串；error.what() 自身不返回可长期持有的所有权。
        SetThreadError(error.what());
        // 将未预期异常统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 记录未知异常兜底文案。
        SetThreadError("start 异常");
        // 将未预期异常统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

// 停止并回收 IO 线程；可重复调用，NULL 返回 RM2027_ERR_INVALID_ARG。
RM2027_API int rm_client_stop(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 导出调用开始时清除当前线程的旧错误，避免本次成功后仍读到上次失败。
        g_thread_error.clear();
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 记录空句柄参数错误。
            SetThreadError("client 为空");
            // 向调用方返回统一的空指针/非法参数错误码。
            return RM2027_ERR_INVALID_ARG;
        }
        // 转发停止请求；C++ 层负责 IO 唤醒、join/detach 与状态清理。
        client->client.stop();
        // 操作成功完成。
        return RM2027_OK;
    // 捕获标准异常并映射为内部错误。
    } catch (const std::exception &error) {
        // 把异常信息复制到线程局部字符串；error.what() 自身不返回可长期持有的所有权。
        SetThreadError(error.what());
        // 将未预期异常统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 未知异常使用固定文案，避免调用 std::exception 接口再次失败。
        SetThreadError("stop 异常");
        // 将未预期异常统一映射为内部错误。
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
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 导出调用开始时清除当前线程的旧错误，避免本次成功后仍读到上次失败。
        g_thread_error.clear();
        // 三个 C 字符串/句柄都必须有效；空指针不能构造 std::string。
        if (client == nullptr || topic == nullptr || json == nullptr) {
            // 记录具体缺失的参数集合。
            SetThreadError("client/topic/json 不能为空");
            // 向调用方返回统一的空指针/非法参数错误码。
            return RM2027_ERR_INVALID_ARG;
        }

        // 给类型输出参数一个确定初值；只有 TypeFromTopic 成功后才使用它。
        rm2027::MessageType type = rm2027::MessageType::GameStatus;
        // 先判断 topic 是否属于 SDK 已登记的 15 种消息。
        if (!rm2027::internal::TypeFromTopic(topic, type)) {
            // 拼接未知 topic 名称到线程局部错误；topic 已确认是非空 C 字符串。
            SetThreadError(std::string("未知 topic: ") + topic);
            // 未登记 topic 使用独立错误码，与“已登记但不可发送”区分。
            return RM2027_ERR_UNKNOWN_TOPIC;
        }
        // 阻止把六条下行消息通过发送接口发布。
        if (!rm2027::internal::IsUpstream(type)) {
            // 记录方向不匹配原因。
            SetThreadError("该 topic 不是上行消息，不能发送");
            // 已识别但不支持上行发送，返回 UNSUPPORTED。
            return RM2027_ERR_UNSUPPORTED;
        }

        // 解析与字段校验的失败都同时写入线程局部与句柄级错误：
        // 前者供当前线程立即取用，后者保证其它线程或稍后查询也能看到原因。
        JsonObject object;
        // 接收 protobuf 解码失败原因；成功路径不使用该文本。
        std::string error;
        // 执行完整 JSON 语法解析；只允许扁平 object 和标量值。
        if (!ParseJsonObject(json, object, error)) {
            // 将解析器的具体语法原因加上“非法 JSON”前缀。
            SetThreadError("非法 JSON: " + error);
            // 同步写入句柄级错误，使其他线程或稍后查询也能看到本次失败。
            client->SetLastError(g_thread_error);
            // JSON 语法失败统一返回 INVALID_JSON。
            return RM2027_ERR_INVALID_JSON;
        }

        // 空智能指针；BuildUpstream 成功时才接收新消息。
        std::unique_ptr<rm2027::Message> message;
        // 执行未知键、类型、范围、hex 与具体消息构造校验。
        if (!BuildUpstream(type, object, message, error)) {
            // 将字段校验失败与 JSON 语法失败通过文案前缀区分。
            SetThreadError("字段错误: " + error);
            // 同步写入句柄级错误，使其他线程或稍后查询也能看到本次失败。
            client->SetLastError(g_thread_error);
            // JSON 语法失败统一返回 INVALID_JSON。
            return RM2027_ERR_INVALID_JSON;
        }

        // 到这里编码已完成，send() 的失败基本都是未连接或会话刚断，故统一映射成 NOT_CONNECTED。
        if (!client->client.send(std::move(message))) {
            // 取出 C++ SDK 记录的最新错误副本，避免持有内部锁或字符串引用。
            std::string reason = client->client.last_error();
            // SDK 未提供具体原因时使用兜底文案。
            if (reason.empty()) {
                // 覆盖空错误文本。
                reason = "发送失败";
            }
            // 保存本次发送失败原因到当前线程。
            SetThreadError(reason);
            // 同步记录到句柄级最近错误，便于诊断。
            client->SetLastError(reason);
            // 现有实现把 send false 全部映射为未连接；序列化失败也可能走此码，需作者确认是否需细分。
            return RM2027_ERR_NOT_CONNECTED;
        }
        // 成功时清空句柄级错误，避免上一次失败的文案残留成误导信息。
        client->SetLastError(std::string{});
        // 操作成功完成。
        return RM2027_OK;
    // 捕获标准异常并映射为内部错误。
    } catch (const std::exception &error) {
        // 把异常信息复制到线程局部字符串；error.what() 自身不返回可长期持有的所有权。
        SetThreadError(error.what());
        // 将未预期异常统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 未知异常使用固定错误文本。
        SetThreadError("send_json 异常");
        // 将未预期异常统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

// 设置/取消消息回调：cb 为空表示取消；user 原样透传给回调，句柄不接管其所有权。
RM2027_API void rm_client_set_message_cb(rm2027_client *client, rm2027_message_cb cb, void *user) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 导出调用开始时清除当前线程的旧错误，避免本次成功后仍读到上次失败。
        g_thread_error.clear();
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 记录空句柄参数错误。
            SetThreadError("client 为空");
            // void 导出函数直接返回；错误已写入线程局部状态。
            return;
        }
        // 锁定句柄快照，防止复制 last_error_text 时后台 OnMessage 同时写入。
        std::lock_guard<std::mutex> lock(client->mutex);
        // 在句柄锁内替换回调函数指针，nullptr 表示取消。
        client->cb = cb;
        // 同时替换用户上下文，保证下一次回调看到配套的 cb/user。
        client->user = user;
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 回调注册过程中的未知异常不得跨越 C 边界。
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
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 优先返回当前线程最近一次导出调用的错误，避免被其他线程的句柄级错误覆盖。
        if (!g_thread_error.empty()) {
            // 直接返回线程局部字符串内存；调用方不得释放，下次写入可能使其失效。
            return g_thread_error.c_str();
        }
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 返回静态空字符串，调用方读取安全。
            return "";
        }
        // 锁定句柄快照，防止复制 last_error_text 时后台 OnMessage 同时写入。
        std::lock_guard<std::mutex> lock(client->mutex);
        // 复制到本线程独立暂存缓冲，解锁后再返回 c_str。
        g_scratch = client->last_error_text;
        // C 层没有错误时再查询底层 SDK 错误。
        if (g_scratch.empty()) {
            // C ABI 层没有错误时，回退到 SDK 后台线程记录的最近一次连接/解析错误。
            g_scratch = client->client.last_error();
        }
        // 返回线程局部暂存字符串；同一线程后续相关查询可能覆盖它。
        return g_scratch.c_str();
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 查询失败也返回合法静态字符串，不让异常穿越 C 边界。
        return "last_error 异常";
    }
}

// 累计收到的消息条数；client 为空返回 0，且不修改错误文本。
RM2027_API unsigned long long rm_client_message_count(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 空句柄计数为 0；非空时原子读取接收计数，relaxed 足以表达近似实时统计。
        return client == nullptr ? 0ULL : client->count.load(std::memory_order_relaxed);
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 异常路径无法读取计数，返回 0 作为安全默认值。
        return 0ULL;
    }
}

// 最近一条消息的 topic；返回的是线程局部副本，下一次调用 last_error/message_name/fields_json 后失效。
RM2027_API const char *rm_client_message_name(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 返回静态空字符串，调用方读取安全。
            return "";
        }
        // 锁定句柄快照，防止复制 last_error_text 时后台 OnMessage 同时写入。
        std::lock_guard<std::mutex> lock(client->mutex);
        // 在锁内复制最近 topic 到线程局部缓冲。
        g_scratch = client->last_topic;
        // 返回线程局部暂存字符串；同一线程后续相关查询可能覆盖它。
        return g_scratch.c_str();
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 返回静态空字符串，调用方读取安全。
        return "";
    }
}

// 最近一条消息的字段 JSON；未内置解码的 topic 为 "{}"。返回缓冲的生命周期同上。
RM2027_API const char *rm_client_message_fields_json(rm2027_client *client) {
    // C ABI 异常边界开始：任何 C++ 异常都不得穿越到 C 调用方。
    try {
        // 校验必需的客户端句柄，空指针不能解引用。
        if (client == nullptr) {
            // 空句柄或异常时返回合法空 JSON 对象。
            return "{}";
        }
        // 锁定句柄快照，防止复制 last_error_text 时后台 OnMessage 同时写入。
        std::lock_guard<std::mutex> lock(client->mutex);
        // 锁内复制最近字段 JSON 到线程局部缓冲。
        g_scratch = client->last_fields_json;
        // 返回线程局部暂存字符串；同一线程后续相关查询可能覆盖它。
        return g_scratch.c_str();
    // 捕获其余所有异常，包括未知类型，保证 C 边界不抛出。
    } catch (...) {
        // 空句柄或异常时返回合法空 JSON 对象。
        return "{}";
    }
}

}  // extern "C"
