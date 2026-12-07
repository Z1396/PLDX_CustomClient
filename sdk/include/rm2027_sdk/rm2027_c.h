// rm2027_c.h：RM2027 SDK 的句柄式 C ABI。
//
// 线程/内存契约：
// - 所有导出函数都捕获全部 C++ 异常，绝不会让异常穿越 C 边界；失败返回非 0 错误码。
// - rm_client_last_error() 返回线程局部错误字符串，仅在当前线程下一次调用前有效。
// - rm_client_message_name()/rm_client_message_fields_json() 返回的指针只在下一次
//   收到消息或销毁客户端前有效，调用方不得释放。
// - 消息回调在 SDK 的 IO 线程执行；回调参数指针仅在回调期间有效，禁止保存。
// - rm_client_destroy(NULL) 安全；重复 rm_client_stop() 安全。
//
// JSON 约定（rm_client_send_json）：
// - 只支持 9 条上行消息，topic 即 proto 消息名（如 "CommonCommand"）；
// - 支持 int/double/bool/string；bytes 字段（CustomControl.data、MapClickCmd.robot_id）
//   使用十六进制字符串表示（可带 "0x" 前缀，例如 "01020304"）；
// - 未声明的字段会返回错误；缺失字段按 0/false/空串处理。
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(RM2027_C_BUILD)
#define RM2027_API __declspec(dllexport)
#else
#define RM2027_API __declspec(dllimport)
#endif
#else
#define RM2027_API __attribute__((visibility("default")))
#endif

// 错误码。
enum {
    RM2027_OK = 0,
    RM2027_ERR_INVALID_ARG = -1,     // 空指针/非法参数
    RM2027_ERR_NOT_CONNECTED = -2,   // 客户端未启动或尚未连接
    RM2027_ERR_UNKNOWN_TOPIC = -3,   // topic 不是支持的上行消息
    RM2027_ERR_INVALID_JSON = -4,    // JSON 语法或字段类型错误
    RM2027_ERR_UNSUPPORTED = -5,     // 消息/操作未实现
    RM2027_ERR_INTERNAL = -6,        // 内部异常
    RM2027_ERR_NO_FRAME = -7,        // 视频接收器尚无可用帧
};

// 不透明句柄。
typedef struct rm2027_client rm2027_client;

// 消息回调：topic 为消息名，fields_json 为解码后的字段 JSON（未内置解码的 topic 为 "{}"）。
typedef void (*rm2027_message_cb)(const char *topic, const char *fields_json, void *user);

// 创建客户端。host 为空返回 NULL；port/client_id 为空时使用默认值。
RM2027_API rm2027_client *rm_client_new(const char *host, const char *port,
                                        const char *client_id, int subscribe_qos1);

// 销毁客户端；内部先 stop()。传入 NULL 安全。
RM2027_API void rm_client_destroy(rm2027_client *client);

// 启动/停止。start 非阻塞；stop 可重复调用。
RM2027_API int rm_client_start(rm2027_client *client);
RM2027_API int rm_client_stop(rm2027_client *client);

// 按 JSON 发送一条上行消息；成功返回 RM2027_OK。
RM2027_API int rm_client_send_json(rm2027_client *client, const char *topic, const char *json);

// 设置消息回调（cb 为 NULL 表示取消）。
RM2027_API void rm_client_set_message_cb(rm2027_client *client, rm2027_message_cb cb, void *user);

// 最近错误（线程局部）。
RM2027_API const char *rm_client_last_error(rm2027_client *client);

// 累计收到的消息条数。
RM2027_API unsigned long long rm_client_message_count(rm2027_client *client);

// 最近一条消息的 topic 名。
RM2027_API const char *rm_client_message_name(rm2027_client *client);

// 最近一条消息的字段 JSON。
RM2027_API const char *rm_client_message_fields_json(rm2027_client *client);

// ------------------------------ 视频接收 ------------------------------
// 视频接收器与 MQTT 客户端相互独立：同一进程可各建一个，也可只建其中一个。
// 帧缓冲契约：read_rgba 每次复制最新一帧；返回 RM2027_ERR_NO_FRAME 表示暂无帧，
// 调用方可按 timeout_ms 轮询。RGBA 为行连续（stride = width * 4）。

typedef struct rm2027_video_receiver rm2027_video_receiver;

// 创建接收器。bind_address 为空时监听 0.0.0.0；port 为 0 返回 NULL。
// codec_mode 支持 "hevc"/"h264"/"jpeg"/"auto"（大小写不敏感）。
// hevc_param_sets_file 可为 NULL，空表示使用内嵌参数集。
RM2027_API rm2027_video_receiver *rm_video_receiver_new(const char *bind_address,
                                                        unsigned short port,
                                                        const char *codec_mode,
                                                        const char *hevc_param_sets_file);

// 销毁接收器；内部先 stop()。传入 NULL 安全。
RM2027_API void rm_video_receiver_destroy(rm2027_video_receiver *receiver);

// 启动/停止。start 非阻塞；固定 codec 不可用时返回非 0。
RM2027_API int rm_video_receiver_start(rm2027_video_receiver *receiver);
RM2027_API int rm_video_receiver_stop(rm2027_video_receiver *receiver);

// 查询最新帧尺寸与序号；尚无帧返回 RM2027_ERR_NO_FRAME。
RM2027_API int rm_video_receiver_frame_info(rm2027_video_receiver *receiver,
                                            int *width, int *height,
                                            unsigned long long *sequence);

// 复制最新一帧 RGBA。capacity 不足返回 RM2027_ERR_INVALID_ARG；
// timeout_ms 内无帧返回 RM2027_ERR_NO_FRAME。
RM2027_API int rm_video_receiver_read_rgba(rm2027_video_receiver *receiver,
                                           unsigned char *buffer, unsigned long long capacity,
                                           int *width, int *height,
                                           unsigned long long *sequence,
                                           unsigned int timeout_ms);

// 已解码帧累计数。
RM2027_API unsigned long long rm_video_receiver_frame_count(rm2027_video_receiver *receiver);

// 最近错误（线程局部）。
RM2027_API const char *rm_video_receiver_last_error(rm2027_video_receiver *receiver);

#ifdef __cplusplus
}  // extern "C"
#endif
