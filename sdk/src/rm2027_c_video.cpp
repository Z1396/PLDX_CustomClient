// rm2027_c_video.cpp：视频接收器的句柄式 C ABI。
//
// 与消息客户端相同的异常边界约定：所有导出函数捕获全部 C++ 异常，
// 错误通过返回码与 rm_video_receiver_last_error() 暴露。
// 句柄独占一个 VideoReceiver；本层不提供帧回调，调用方用 read_rgba/frame_info 轮询。
#include "rm2027_sdk/rm2027_c.h"

// C++ VideoReceiver 实现接口，句柄通过组合持有。
#include "rm2027_sdk/video_receiver.hpp"
// std::tolower：规范化 codec 名称的 ASCII 大小写。
#include <cctype>
// std::memcpy：把 RGBA 像素复制到调用方缓冲。
#include <cstring>
// 保留智能指针相关标准依赖；句柄本身由 new/delete 管理。
#include <memory>
// std::mutex：保护 C 层最近错误文本。
#include <mutex>
// std::string：codec、地址、错误与长度文本。
#include <string>
// std::move：移动选项和错误字符串。
#include <utility>

// 匿名命名空间：线程局部错误与 codec 规范化函数仅本翻译单元可见。
namespace {

// 线程局部错误文本与返回缓冲：语义与 rm2027_c.cpp 中的同名对象一致。
thread_local std::string g_video_thread_error;
// 每线程复用的视频帧拷贝暂存缓冲，避免热路径反复分配。
thread_local std::string g_video_scratch;

// 覆盖当前线程的视频错误；空文本可用于清除。
void SetThreadError(std::string text) { g_video_thread_error = std::move(text); }

// 只处理 ASCII 大小写：codec 名由调用方以 ASCII 传入，非 ASCII 字节保持不变。
std::string Lowercase(std::string text) {
    // 逐字符原地修改字符串，保留非 ASCII 字节。
    for (char &ch : text) {
        // 先转 unsigned char 再调用 tolower，避免负 char 的未定义行为。
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    // 返回已规范化的 codec 字符串。
    return text;
}

}  // namespace

// 不透明句柄：只包一个 VideoReceiver 与最近一次错误文本。
// 线程安全：receiver 自身的帧缓冲/错误读写已加锁，这里的 mutex 仅保护 C 层记录的 last_error。
struct rm2027_video_receiver {
    // 创建 C 句柄并接收选项；此构造不启动网络或解码线程。
    explicit rm2027_video_receiver(rm2027::VideoReceiverOptions options)
        // 把选项移动给 C++ 接收器；其析构会自动 stop。
        : receiver(std::move(options)) {}

    // 覆盖式记录 C 层错误（例如 start 失败原因），供其它线程查询。
    void SetLastError(std::string text) {
        // 加锁保护 last_error，避免错误文本复制时发生数据竞争。
        std::lock_guard<std::mutex> lock(mutex);
        // 移动保存最新 C 层错误，覆盖旧值。
        last_error = std::move(text);
    }

    // 实际接收器；析构时停止并 join 接收线程。
    rm2027::VideoReceiver receiver;
    // 仅保护 C 层 last_error；receiver 内部帧与错误另有自己的锁。
    mutable std::mutex mutex;
    // C 层记录的最近错误文本。
    std::string last_error;
};

// 以下符号使用 C 链接，保持与公共头文件一致的 ABI。
extern "C" {

/**
 * @brief 创建视频接收器句柄（不启动接收）。
 * @param bind_address UDP 监听地址，NULL 时用 0.0.0.0。
 * @param port 图传端口，0 视为非法。
 * @param codec_mode "hevc"/"h264"/"jpeg"/"auto"（大小写不敏感），NULL 时用 hevc。
 * @param hevc_param_sets_file 外部 HEVC 参数集文件，NULL/空串表示使用内嵌参数集。
 * @return 新句柄；参数非法或异常返回 NULL，原因见 rm_video_receiver_last_error(NULL)。
 * @note codec 在此先做白名单校验：非法值要在创建阶段就报错，而不是等到 start() 才失败。
 */
RM2027_API rm2027_video_receiver *rm_video_receiver_new(const char *bind_address,
                                                        // 参数续行：UDP 端口。
                                                        const unsigned short port,
                                                        // 参数续行：编解码模式。
                                                        const char *codec_mode,
                                                        // 参数续行：外部 HEVC 参数集文件。
                                                        const char *hevc_param_sets_file) {
    // C ABI 异常捕获边界开始。
    try {
        // 进入导出函数先清除本线程旧错误，防止成功调用后读到历史失败。
        g_video_thread_error.clear();
        // 端口 0 不适合作为调用方指定的固定接收端口，创建阶段直接拒绝。
        if (port == 0) {
            // 记录非法端口原因。
            SetThreadError("port 不能为 0");
            // 参数非法、创建失败或异常时返回空句柄。
            return nullptr;
        }
        // NULL codec 使用 HEVC；否则从 C 字符串复制，空串随后会因不在白名单而失败。
        std::string codec = codec_mode == nullptr ? "hevc" : codec_mode;
        // 规范化为小写，使 HEVC/H264/AUTO 等输入均可识别。
        codec = Lowercase(codec);
        // 创建阶段校验四种受支持模式，避免把拼写错误留到 start 才暴露。
        if (codec != "hevc" && codec != "h264" && codec != "jpeg" && codec != "auto") {
            // 把实际非法值拼入错误文本。
            SetThreadError("非法 codec: " + codec);
            // 参数非法、创建失败或异常时返回空句柄。
            return nullptr;
        }
        // 构造 C++ 选项结构，其余字段使用公共头中的默认值。
        rm2027::VideoReceiverOptions options;
        // NULL 地址替换为 0.0.0.0；空字符串原样传入，由 Impl 再回退到默认地址。
        options.bind_address = bind_address == nullptr ? "0.0.0.0" : bind_address;
        // 保存调用方 UDP 端口。
        options.port = port;
        // 保存已规范化的 codec 名称。
        options.codec = codec;
        // 开始设置外部 HEVC 参数集路径。
        options.hevc_param_sets_file =
                // NULL 文件路径转为空串；空路径表示使用接收器的参数集默认策略。
                hevc_param_sets_file == nullptr ? "" : hevc_param_sets_file;
        // 在堆上创建句柄并转移选项；成功后所有权归 C 调用方。
        return new rm2027_video_receiver(std::move(options));
    // 捕获内存分配失败并返回空句柄。
    } catch (const std::bad_alloc &) {
        // 写入当前线程的内存不足错误。
        SetThreadError("内存不足");
        // 参数非法、创建失败或异常时返回空句柄。
        return nullptr;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 使用通用创建失败文案，不泄露 C++ 异常类型。
        SetThreadError("创建视频接收器失败");
        // 参数非法、创建失败或异常时返回空句柄。
        return nullptr;
    }
}

// 销毁句柄；内部析构会先 stop 接收线程，调用方无需事先 stop。传 NULL 安全。
RM2027_API void rm_video_receiver_destroy(rm2027_video_receiver *receiver) {
    // C ABI 异常捕获边界开始。
    try {
        // 销毁句柄；delete NULL 安全，receiver 析构会停止线程并释放解码器资源。
        delete receiver;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 析构异常不得穿越 C 边界。
    }
}

/**
 * @brief 启动 UDP 接收与解码线程；非阻塞。
 * @return RM2027_OK；空句柄 INVALID_ARG；绑定端口或解码器不可用等启动失败返回 INTERNAL。
 * @note 注意：同一个实例只支持一次 start 生命周期，stop() 后再次 start 会失败，
 *       调用方需销毁并重建句柄（底层 io_context 无法安全复用）。
 */
RM2027_API int rm_video_receiver_start(rm2027_video_receiver *receiver) {
    // C ABI 异常捕获边界开始。
    try {
        // 进入导出函数先清除本线程旧错误，防止成功调用后读到历史失败。
        g_video_thread_error.clear();
        // 无句柄且无当前线程错误时返回空字符串。
        if (receiver == nullptr) {
            // 记录空接收器参数。
            SetThreadError("receiver 为空");
            // 空指针或容量/输出参数非法时返回 INVALID_ARG。
            return RM2027_ERR_INVALID_ARG;
        }
        // 启动 UDP 接收、解码器和 IO 线程；false 表示启动失败。
        if (!receiver->receiver.start()) {
            // 读取底层具体错误副本，避免引用 receiver 内部字符串。
            const std::string reason = receiver->receiver.last_error();
            // 优先使用底层原因；底层为空时使用启动失败兜底。
            SetThreadError(reason.empty() ? "启动视频接收器失败" : reason);
            // 同步保存句柄级错误，供其他线程或稍后查询。
            receiver->SetLastError(g_video_thread_error);
            // 绑定、解码器或线程启动失败统一映射为内部错误。
            return RM2027_ERR_INTERNAL;
        }
        // 启动成功后清空 C 层旧错误。
        receiver->SetLastError(std::string{});
        // 操作成功；start 非阻塞，不代表已经收到视频帧。
        return RM2027_OK;
    // 捕获标准异常并保存 what()。
    } catch (const std::exception &error) {
        // 保存异常摘要。
        SetThreadError(error.what());
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // start 的未知异常使用固定文案。
        SetThreadError("start 异常");
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

// 停止并回收接收线程；可重复调用，失败（空句柄）返回 INVALID_ARG。
RM2027_API int rm_video_receiver_stop(rm2027_video_receiver *receiver) {
    // C ABI 异常捕获边界开始。
    try {
        // 进入导出函数先清除本线程旧错误，防止成功调用后读到历史失败。
        g_video_thread_error.clear();
        // 无句柄且无当前线程错误时返回空字符串。
        if (receiver == nullptr) {
            // 记录空接收器参数。
            SetThreadError("receiver 为空");
            // 空指针或容量/输出参数非法时返回 INVALID_ARG。
            return RM2027_ERR_INVALID_ARG;
        }
        // 停止 IO/解码线程并唤醒帧等待者；重复调用由 C++ 层保证安全。
        receiver->receiver.stop();
        // 操作成功；start 非阻塞，不代表已经收到视频帧。
        return RM2027_OK;
    // 捕获标准异常并保存 what()。
    } catch (const std::exception &error) {
        // 保存异常摘要。
        SetThreadError(error.what());
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // stop 的未知异常使用固定文案。
        SetThreadError("stop 异常");
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

/**
 * @brief 只查询最新帧的尺寸与序号，不复制像素。
 * @param receiver 句柄。
 * @param width 输出宽度（像素）。
 * @param height 输出高度（像素）。
 * @param sequence 输出帧序号（从 1 递增）。
 * @return RM2027_OK；尚无帧返回 RM2027_ERR_NO_FRAME；空指针返回 INVALID_ARG。
 * @note 适合调用方先问尺寸再分配缓冲、然后调用 read_rgba 的用法。
 */
RM2027_API int rm_video_receiver_frame_info(rm2027_video_receiver *receiver, int *width,
                                            // 参数续行：输出宽高与帧序号。
                                            int *height, unsigned long long *sequence) {
    // C ABI 异常捕获边界开始。
    try {
        // frame_info 的句柄和三个输出指针均必须有效；这与公共头中“可传 NULL 忽略”的描述不一致，需作者确认。
        if (receiver == nullptr || width == nullptr || height == nullptr || sequence == nullptr) {
            // 记录具体为空的参数集合。
            SetThreadError("receiver/width/height/sequence 不能为空");
            // 空指针或容量/输出参数非法时返回 INVALID_ARG。
            return RM2027_ERR_INVALID_ARG;
        }
        // 用临时帧接收最新值；即使只查尺寸也会复制完整 RGBA，现有实现存在额外开销。
        rm2027::VideoFrame frame;
        // 非阻塞获取最新帧；has_frame_ 为 false 表示尚未成功解码。
        if (!receiver->receiver.latest_frame(frame)) {
            // 尚无帧时返回 NO_FRAME，不修改输出参数。
            return RM2027_ERR_NO_FRAME;
        }
        // 写出最新帧宽度（像素）。
        *width = frame.width;
        // 写出最新帧高度（像素）。
        *height = frame.height;
        // 写出最新帧序号。
        *sequence = frame.sequence;
        // 操作成功；start 非阻塞，不代表已经收到视频帧。
        return RM2027_OK;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 记录统一异常原因。
        SetThreadError("frame_info 异常");
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

/**
 * @brief 等待并复制最新一帧 RGBA 像素到调用方缓冲。
 * @param receiver 句柄。
 * @param buffer 目标缓冲，容量需 >= width*height*4。
 * @param capacity buffer 的字节容量；不足时返回 INVALID_ARG 且不写入。
 * @param width 输出宽度。
 * @param height 输出高度。
 * @param sequence 输出帧序号。
 * @param timeout_ms 等待"已有可用帧"的超时毫秒数；尚无帧时最多阻塞这么久。
 * @return RM2027_OK；超时无帧返回 NO_FRAME；容量不足/空指针返回 INVALID_ARG。
 * @note 注意：容量校验发生在等待之后，若容量不足则本次已取到的帧被丢弃，需重新调用。
 */
RM2027_API int rm_video_receiver_read_rgba(rm2027_video_receiver *receiver,
                                           // 参数续行：输出缓冲。
                                           unsigned char *buffer,
                                           // 参数续行：缓冲容量与输出宽高。
                                           const unsigned long long capacity, int *width,
                                           // 参数续行：输出宽高。
                                           int *height, unsigned long long *sequence,
                                           // 参数续行：帧序号与超时。
                                           const unsigned int timeout_ms) {
    // C ABI 异常捕获边界开始。
    try {
        // 进入导出函数先清除本线程旧错误，防止成功调用后读到历史失败。
        g_video_thread_error.clear();
        // 开始校验 read_rgba 的句柄、缓冲和输出指针。
        if (receiver == nullptr || buffer == nullptr || width == nullptr || height == nullptr ||
            // sequence 为空同样拒绝；容量在取得帧后检查。
            sequence == nullptr) {
            // 记录 read_rgba 的空参数错误。
            SetThreadError("receiver/buffer/width/height/sequence 不能为空");
            // 空指针或容量/输出参数非法时返回 INVALID_ARG。
            return RM2027_ERR_INVALID_ARG;
        }
        // 用临时帧接收最新值；即使只查尺寸也会复制完整 RGBA，现有实现存在额外开销。
        rm2027::VideoFrame frame;
        // 在 timeout_ms 内等待帧；已有帧时立即复制最新帧到临时对象。
        if (!receiver->receiver.wait_for_frame(frame, timeout_ms)) {
            // 尚无帧时返回 NO_FRAME，不修改输出参数。
            return RM2027_ERR_NO_FRAME;
        }
        // 按实际帧字节数检查调用方容量，防止 memcpy 越界。
        if (capacity < frame.rgba.size()) {
            // 错误文本先拼接所需字节数。
            SetThreadError("缓冲区不足：需要 " + std::to_string(frame.rgba.size()) +
                           // 再拼接调用方提供的实际容量。
                           " 字节，实际 " + std::to_string(capacity));
            // 空指针或容量/输出参数非法时返回 INVALID_ARG。
            return RM2027_ERR_INVALID_ARG;
        }
        // 把连续 RGBA 字节复制到调用方 buffer；调用方需保证容量、有效性及源目标不重叠。
        std::memcpy(buffer, frame.rgba.data(), frame.rgba.size());
        // 写出最新帧宽度（像素）。
        *width = frame.width;
        // 写出最新帧高度（像素）。
        *height = frame.height;
        // 写出最新帧序号。
        *sequence = frame.sequence;
        // 操作成功；start 非阻塞，不代表已经收到视频帧。
        return RM2027_OK;
    // 捕获标准异常并保存 what()。
    } catch (const std::exception &error) {
        // 保存异常摘要。
        SetThreadError(error.what());
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 未知异常使用固定文案。
        SetThreadError("read_rgba 异常");
        // 绑定、解码器或线程启动失败统一映射为内部错误。
        return RM2027_ERR_INTERNAL;
    }
}

// 已解码帧累计数；空句柄返回 0。
RM2027_API unsigned long long rm_video_receiver_frame_count(rm2027_video_receiver *receiver) {
    // C ABI 异常捕获边界开始。
    try {
        // 空句柄返回 0；否则读取成功发布的帧计数。
        return receiver == nullptr ? 0ULL : receiver->receiver.frame_count();
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 异常时返回 0，不让错误跨越 C 边界。
        return 0ULL;
    }
}

/**
 * @brief 取最近一次错误文本。
 * @param receiver 句柄，可为 NULL（只返回本线程记录的错误）。
 * @return 指向线程局部缓冲的字符串，调用方不得释放；会被本线程后续调用覆盖。
 * @note 优先级：本线程刚发生的错误 > C 层记录的错误 > VideoReceiver 内部错误。
 */
RM2027_API const char *rm_video_receiver_last_error(rm2027_video_receiver *receiver) {
    // C ABI 异常捕获边界开始。
    try {
        // 本线程刚发生的错误优先于句柄级和底层错误。
        if (!g_video_thread_error.empty()) {
            // 返回线程局部 C 字符串，无需加锁。
            return g_video_thread_error.c_str();
        }
        // 无句柄且无当前线程错误时返回空字符串。
        if (receiver == nullptr) {
            // 返回静态空错误文本。
            return "";
        }
        // 加锁保护共享视频接收器状态。
        std::lock_guard<std::mutex> lock(receiver->mutex);
        // 在 C 层锁内复制句柄级错误到线程局部暂存。
        g_video_scratch = receiver->last_error;
        // C 层没有错误时回退到底层 VideoReceiver。
        if (g_video_scratch.empty()) {
            // 读取接收器内部受锁保护的错误副本。
            g_video_scratch = receiver->receiver.last_error();
        }
        // 返回线程局部暂存字符串；下一次相关调用可能覆盖。
        return g_video_scratch.c_str();
    // 捕获其余所有异常，禁止越过 C ABI。
    } catch (...) {
        // 查询异常时返回静态错误串。
        return "last_error 异常";
    }
}

}  // extern "C"
