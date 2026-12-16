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

// C99 固定宽度整数，保证 ABI 两侧字段宽度一致。
#include <stdint.h>

// C++ 编译时按 C 链接导出，避免名称修饰导致 dlsym/ctypes 找不到符号。
#ifdef __cplusplus
extern "C" {
#endif

// 默认可见性：Linux 下导出该符号；Windows 平台如需 DLL 导出应另行扩展宏。
#define RM2027_API __attribute__((visibility("default")))

// 错误码。
enum {
    // 成功。
    RM2027_OK = 0,
    // 空指针/非法参数。
    RM2027_ERR_INVALID_ARG = -1,
    // 客户端未启动或尚未连接。
    RM2027_ERR_NOT_CONNECTED = -2,
    // topic 不是支持的上行消息。
    RM2027_ERR_UNKNOWN_TOPIC = -3,
    // JSON 语法或字段类型错误。
    RM2027_ERR_INVALID_JSON = -4,
    // 消息/操作未实现。
    RM2027_ERR_UNSUPPORTED = -5,
    // 内部异常。
    RM2027_ERR_INTERNAL = -6,
    // 视频接收器尚无可用帧。
    RM2027_ERR_NO_FRAME = -7,
};

// MQTT 客户端不透明句柄：调用方只能持有指针，不能访问内部字段。
typedef struct rm2027_client rm2027_client;

// 消息回调：topic 为消息名，fields_json 为解码后的字段 JSON（未内置解码的 topic 为 "{}"）。
// user 是注册回调时传入的任意上下文指针，SDK 不解释其内容。
typedef void (*rm2027_message_cb)(const char *topic, const char *fields_json, void *user);

/**
 * @brief 创建 MQTT 客户端。
 * @param host broker 主机，不能为 NULL/空。
 * @param port broker 端口；NULL/空时使用 SDK 默认值。
 * @param client_id MQTT client id；NULL/空时使用默认值。
 * @param subscribe_qos1 非 0=请求 QoS1，0=QoS0。
 * @return 成功返回句柄；参数或内存分配失败返回 NULL。
 */
RM2027_API rm2027_client *rm_client_new(const char *host, const char *port,
                                        // 参数续行：client_id 与 QoS1 开关。
                                        const char *client_id, int subscribe_qos1);

// 销毁客户端；内部先 stop()。传入 NULL 安全。
RM2027_API void rm_client_destroy(rm2027_client *client);

// 启动/停止。start 非阻塞；stop 可重复调用。
// 返回 RM2027_OK 或对应错误码；client 为 NULL 时返回 INVALID_ARG。
RM2027_API int rm_client_start(rm2027_client *client);
// 停止客户端并等待内部 IO 线程退出。
RM2027_API int rm_client_stop(rm2027_client *client);

// 按 JSON 发送一条上行消息；成功返回 RM2027_OK。
// topic 必须是受支持的上行 proto 消息名，json 必须是对象且字段类型匹配。
RM2027_API int rm_client_send_json(rm2027_client *client, const char *topic, const char *json);

// 设置消息回调（cb 为 NULL 表示取消）。
// user 原样传给每次回调；其生命周期由调用方保证。
RM2027_API void rm_client_set_message_cb(rm2027_client *client, rm2027_message_cb cb, void *user);

// 最近错误（线程局部）。返回的指针在下一次本线程调用前有效。
RM2027_API const char *rm_client_last_error(rm2027_client *client);

// 累计收到的消息条数；线程安全读取。
RM2027_API unsigned long long rm_client_message_count(rm2027_client *client);

// 最近一条消息的 topic 名；指针生命周期见文件头契约。
RM2027_API const char *rm_client_message_name(rm2027_client *client);

// 最近一条消息的字段 JSON；指针生命周期见文件头契约。
RM2027_API const char *rm_client_message_fields_json(rm2027_client *client);

// ------------------------------ 视频接收 ------------------------------
// 视频接收器与 MQTT 客户端相互独立：同一进程可各建一个，也可只建其中一个。
// 帧缓冲契约：read_rgba 每次复制最新一帧；返回 RM2027_ERR_NO_FRAME 表示暂无帧，
// 调用方可按 timeout_ms 轮询。RGBA 为行连续（stride = width * 4）。

// 视频接收器不透明句柄。
typedef struct rm2027_video_receiver rm2027_video_receiver;

/**
 * @brief 创建视频接收器。
 * @param bind_address 本地监听地址；NULL/空时监听 0.0.0.0。
 * @param port UDP 端口，为 0 返回 NULL。
 * @param codec_mode "hevc"/"h264"/"jpeg"/"auto"，大小写不敏感。
 * @param hevc_param_sets_file HEVC 参数集文件；NULL/空表示使用内嵌参数集。
 * @return 成功返回句柄，失败返回 NULL。
 */
RM2027_API rm2027_video_receiver *rm_video_receiver_new(const char *bind_address,
                                                        // 参数续行：UDP 端口。
                                                        unsigned short port,
                                                        // 参数续行：编解码模式。
                                                        const char *codec_mode,
                                                        // 参数续行：外部 HEVC 参数集文件。
                                                        const char *hevc_param_sets_file);

// 销毁接收器；内部先 stop()。传入 NULL 安全。
RM2027_API void rm_video_receiver_destroy(rm2027_video_receiver *receiver);

// 启动/停止。start 非阻塞；固定 codec 不可用时返回非 0。
RM2027_API int rm_video_receiver_start(rm2027_video_receiver *receiver);
// 停止视频接收器并等待内部线程退出。
RM2027_API int rm_video_receiver_stop(rm2027_video_receiver *receiver);

/**
 * @brief 查询最新帧尺寸与序号。
 * @param receiver 接收器句柄。
 * @param width 出参，图像宽度，可为 NULL 表示不关心。
 * @param height 出参，图像高度，可为 NULL。
 * @param sequence 出参，帧序号，可为 NULL。
 * @return 无帧时 RM2027_ERR_NO_FRAME；成功返回 OK。
 */
RM2027_API int rm_video_receiver_frame_info(rm2027_video_receiver *receiver,
                                            // 参数续行：输出宽高。
                                            int *width, int *height,
                                            // 参数续行：输出帧序号。
                                            unsigned long long *sequence);

/**
 * @brief 复制最新一帧 RGBA。
 * @param buffer 调用方分配的目标缓冲区。
 * @param capacity 缓冲区字节数，至少为 width*height*4。
 * @param width/height/sequence 出参，可传 NULL 忽略。
 * @param timeout_ms 等待帧的最长毫秒数。
 * @return capacity 不足返回 INVALID_ARG；超时无帧返回 NO_FRAME；成功返回 OK。
 */
RM2027_API int rm_video_receiver_read_rgba(rm2027_video_receiver *receiver,
                                           // 参数续行：输出缓冲与容量。
                                           unsigned char *buffer, unsigned long long capacity,
                                           // 参数续行：输出宽高。
                                           int *width, int *height,
                                           // 参数续行：输出帧序号。
                                           unsigned long long *sequence,
                                           // 参数续行：读取超时毫秒。
                                           unsigned int timeout_ms);

// 已解码帧累计数。
RM2027_API unsigned long long rm_video_receiver_frame_count(rm2027_video_receiver *receiver);

// 最近错误（线程局部）。
RM2027_API const char *rm_video_receiver_last_error(rm2027_video_receiver *receiver);

#ifdef __cplusplus
}  // extern "C"
#endif
