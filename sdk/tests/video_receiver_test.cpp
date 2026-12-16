// SDK 视频接收器集成测试（Task 15b）。
//
// 通过 C ABI 创建一个独立 VideoReceiver，把确定性 HEVC 样本按 8 字节大端
// 分片头打包后经 UDP 发到本机，校验能解出 320x180 RGBA 帧且像素非全零。
#include "rm2027_sdk/rm2027_c.h"

// 用 UDP socket 向本机接收器发送测试分片，并申请空闲端口。
#include <boost/asio.hpp>

// std::min：最后一个分片取剩余样本长度。
#include <algorithm>
// 保留测试辅助容器依赖。
#include <array>
// 保留重试/超时相关时间依赖；实际等待主要由 C ABI timeout_ms 完成。
#include <chrono>
// 定宽整数与协议分片字段类型。
#include <cstdint>
// 输出失败原因和 PASS 汇总。
#include <cstdio>
// std::memcpy：把样本字节复制到 UDP 分片包。
#include <cstring>
// 二进制读取 HEVC 样本文件。
#include <fstream>
// istreambuf_iterator：把文件内容直接读入 vector。
#include <iterator>
// 样本路径与错误文本。
#include <string>
// 保留测试线程支持；当前重试由阻塞 read_rgba 推动。
#include <thread>
// 样本、UDP 包和 RGBA 缓冲均使用 vector。
#include <vector>

// 匿名命名空间：测试常量和辅助函数仅本翻译单元可见。
namespace {

// 缩短 UDP socket/endpoint 类型名。
using boost::asio::ip::udp;

// 每个 UDP 分片承载的样本字节数；8 字节头加负载需与接收端重组约定一致。
constexpr std::size_t kShardPayloadBytes = 1392;
// 测试样本期望解码宽度。
constexpr std::uint16_t kFrameWidth = 320;
// 测试样本期望解码高度。
constexpr std::uint16_t kFrameHeight = 180;

// 以二进制读取完整 HEVC 访问单元样本。
std::vector<std::uint8_t> ReadFile(const std::string &path) {
    // 二进制模式避免平台换行转换；路径由编译期 RM2027_TEST_DATA_DIR 提供。
    std::ifstream file(path, std::ios::binary);
    // 用流迭代器构造字节 vector。
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file),
                                     // 结束迭代器；文件打开失败时得到空 vector，由调用方报错。
                                     std::istreambuf_iterator<char>());
}

// 按网络字节序（大端）写入 16 位分片字段。
void WriteBigEndian16(std::uint8_t *out, const std::uint16_t value) {
    // 高字节放在偏移 0。
    out[0] = static_cast<std::uint8_t>(value >> 8);
    // 低字节放在偏移 1。
    out[1] = static_cast<std::uint8_t>(value & 0xFF);
}

// 按大端写入 32 位样本总长度。
void WriteBigEndian32(std::uint8_t *out, const std::uint32_t value) {
    // 最高字节。
    out[0] = static_cast<std::uint8_t>(value >> 24);
    // 次高字节。
    out[1] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
    // 次低字节。
    out[2] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    // 最低字节。
    out[3] = static_cast<std::uint8_t>(value & 0xFF);
}

// 把一个完整 HEVC 访问单元切成协议分片发送。frame_id 递增用于重试。
void SendSample(udp::socket &socket, const udp::endpoint &target,
                // frame_id 在整次样本重发中保持一致，attempt 作为新的帧/重试标识。
                const std::vector<std::uint8_t> &sample, const std::uint16_t frame_id) {
    // 写入 8 字节头中的完整样本长度。
    const auto total = static_cast<std::uint32_t>(sample.size());
    // 分片序号从 0 递增，接收端据此排序/重组。
    std::uint16_t shard_id = 0;
    // 按固定步长遍历样本偏移。
    for (std::size_t offset = 0; offset < sample.size(); offset += kShardPayloadBytes) {
        // 最后一片可能不足 1392 字节，只复制剩余长度。
        const std::size_t payload = std::min(kShardPayloadBytes, sample.size() - offset);
        // 分配 8 字节协议头加实际负载。
        std::vector<std::uint8_t> packet(8 + payload);
        // 头偏移 0~1：帧 ID。
        WriteBigEndian16(packet.data(), frame_id);
        // 头偏移 2~3：分片 ID，并在写入后递增。
        WriteBigEndian16(packet.data() + 2, shard_id++);
        // 头偏移 4~7：完整访问单元字节数。
        WriteBigEndian32(packet.data() + 4, total);
        // 把当前分片样本复制到头部之后。
        std::memcpy(packet.data() + 8, sample.data() + offset, payload);
        // 接收 send_to 的错误而不抛异常。
        boost::system::error_code error;
        // 向本机接收端口发送一个 UDP 数据报。
        socket.send_to(boost::asio::buffer(packet), target, 0, error);
        // 发送失败时停止本次样本的剩余分片。
        if (error) {
            // 输出底层 socket 错误。
            std::printf("send_to 失败: %s\n", error.message().c_str());
            // 提前返回；调用方之后读帧超时并可重试整个样本。
            return;
        }
    }
}

// 让操作系统临时分配空闲 UDP 端口，降低固定端口冲突概率。
std::uint16_t ReserveFreeUdpPort() {
    // 发送端 socket 的 IO 上下文。
    boost::asio::io_context io;
    // 用于申请端口的探测 socket。
    udp::socket probe(io);
    // 打开 IPv4 UDP。
    probe.open(udp::v4());
    // 端口 0 请求内核分配临时端口。
    probe.bind(udp::endpoint(udp::v4(), 0));
    // 取回实际分配的端口号。
    const std::uint16_t port = probe.local_endpoint().port();
    // 关闭探测 socket；之后接收器重新绑定仍存在理论竞争窗口。
    probe.close();
    // 返回可用端口号。
    return port;
}

// 统一输出失败并返回进程退出码 1。
int Fail(const char *message) {
    // 打印固定失败原因。
    std::printf("[FAIL] %s\n", message);
    // 返回失败。
    return 1;
}

}  // namespace

// 执行参数校验、真实 UDP/解码集成测试和资源清理。
int main() {
    // 拼接测试数据目录。
    const std::string sample_path = std::string(RM2027_TEST_DATA_DIR) +
                                    // 确定性 HEVC 样本文件名。
                                    "/sdk_video_320x180.h265";
    // 一次性读入完整样本，供多次重发。
    const std::vector<std::uint8_t> sample = ReadFile(sample_path);
    // 空文件或读取失败无法继续；单行提前返回失败。
    if (sample.empty()) return Fail("无法读取 HEVC 测试样本");

    // 参数校验。
    if (rm_video_receiver_new("127.0.0.1", 0, "hevc", nullptr) != nullptr) {
        // 若返回非空句柄则参数校验失效。
        return Fail("port=0 应返回 NULL");
    }
    // 非法 codec 名称也应在创建阶段拒绝；3334 不会真正绑定。
    if (rm_video_receiver_new("127.0.0.1", 3334, "bogus", nullptr) != nullptr) {
        // 非空句柄说明白名单校验缺失。
        return Fail("非法 codec 应返回 NULL");
    }

    // 申请本机空闲端口用于本次集成测试。
    const std::uint16_t port = ReserveFreeUdpPort();
    // 声明 C 句柄。
    rm2027_video_receiver *receiver =
            // 只监听回环地址，使用 HEVC 与默认内嵌参数集。
            rm_video_receiver_new("127.0.0.1", port, "hevc", nullptr);
    // 创建失败直接终止，尚无句柄需要清理。
    if (receiver == nullptr) return Fail("rm_video_receiver_new 失败");

    // 帧宽输出，初始为 0。
    int width = 0;
    // 帧高输出，初始为 0。
    int height = 0;
    // 帧序号输出，初始为 0。
    unsigned long long sequence = 0;
    // 启动且尚未收帧时查询。
    if (rm_video_receiver_frame_info(receiver, &width, &height, &sequence) !=
        // 期望明确返回 NO_FRAME。
        RM2027_ERR_NO_FRAME) {
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 返回不符合预期的错误码。
        return Fail("启动前 frame_info 应返回 NO_FRAME");
    }
    // 启动 UDP 接收、HEVC 解码器与 IO 线程。
    if (rm_video_receiver_start(receiver) != RM2027_OK) {
        // 输出启动失败的具体底层原因。
        std::printf("[FAIL] start: %s\n", rm_video_receiver_last_error(receiver));
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 返回失败。
        return 1;
    }

    // 发送端 socket 的 IO 上下文。
    boost::asio::io_context io;
    // 用于向接收器发送样本的 UDP socket。
    udp::socket sender(io);
    // 打开 IPv4 发送 socket。
    sender.open(udp::v4());
    // 目标固定为本机回环上的测试端口。
    const udp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), port);

    // 按 320x180x4 预分配目标缓冲；调用 read_rgba 时容量即 vector.size()。
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(kFrameWidth) * kFrameHeight * 4);
    // 标记是否成功读到一帧，控制最多十次重发。
    bool received = false;
    // 最多重发 10 次，每次使用新的 frame_id；成功后提前结束。
    for (std::uint16_t attempt = 1; attempt <= 10 && !received; ++attempt) {
        // 发送完整样本的所有分片。
        SendSample(sender, target, sample, attempt);
        // 等待解码并复制最新 RGBA 帧。
        const int code = rm_video_receiver_read_rgba(
                // 单次最多等待 500ms，容量为预分配的完整帧大小。
                receiver, rgba.data(), rgba.size(), &width, &height, &sequence, 500);
        // 成功取得帧。
        if (code == RM2027_OK) {
            // 标记成功以退出重试循环。
            received = true;
            // 立即结束本轮，避免再次发送样本。
            break;
        }
        // NO_FRAME 可通过重发重试；其他错误不能靠重发掩盖。
        if (code != RM2027_ERR_NO_FRAME) {
            // 输出错误码。
            std::printf("[FAIL] read_rgba code=%d error=%s\n", code,
                        // 附带最近解码/接收错误。
                        rm_video_receiver_last_error(receiver));
            // 正常销毁句柄并释放线程/解码器。
            rm_video_receiver_destroy(receiver);
            // 返回失败。
            return 1;
        }
    }
    // 十次发送/等待后仍无帧。
    if (!received) {
        // 输出超时失败；10x500ms 是理论最长等待。
        std::printf("[FAIL] 5s 内未收到可解码帧: %s\n",
                    // 附带最近解码/接收错误。
                    rm_video_receiver_last_error(receiver));
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 返回失败。
        return 1;
    }
    // 解码尺寸必须与测试样本一致。
    if (width != kFrameWidth || height != kFrameHeight) {
        // 打印实际与期望尺寸。
        std::printf("[FAIL] 帧尺寸 %dx%d，期望 %ux%u\n", width, height, kFrameWidth,
                    // 期望高度作为 printf 参数。
                    kFrameHeight);
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 返回失败。
        return 1;
    }
    // 序号和累计计数都必须表明至少发布过一帧。
    if (sequence == 0 || rm_video_receiver_frame_count(receiver) == 0) {
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 防止返回 OK 但帧状态未更新。
        return Fail("帧序号/计数未推进");
    }

    // 累加 RGB 通道值，用于发现全黑帧。
    std::uint64_t sum = 0;
    // 统计至少一个 RGB 通道非零的像素数。
    int non_zero = 0;
    // 先假设所有像素 alpha 均为 0xFF。
    bool alpha_ok = true;
    // 按 RGBA 四字节一组遍历；边界条件防止读取不完整像素。
    for (std::size_t index = 0; index + 3 < rgba.size(); index += 4) {
        // 累加 R/G/B；uint8 加法经整型提升后累加进 uint64。
        sum += rgba[index] + rgba[index + 1] + rgba[index + 2];
        // 任一颜色通道非零即视为非黑像素。
        if (rgba[index] != 0 || rgba[index + 1] != 0 || rgba[index + 2] != 0) ++non_zero;
        // RGBA 转换应输出不透明 alpha；发现其他值则标记失败。
        if (rgba[index + 3] != 0xFF) alpha_ok = false;
    }
    // 同时拒绝全零、非黑像素过少和透明度异常，避免“有缓冲但无有效画面”。
    if (sum == 0 || non_zero < 1000 || !alpha_ok) {
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 报告具体失败类别（合并为同一提示）。
        return Fail("RGBA 像素内容异常（全零/透明/样本不足）");
    }

    // 第一次 stop 必须成功；短路或保证失败时不执行第二次。
    if (rm_video_receiver_stop(receiver) != RM2027_OK ||
        // 第二次 stop 也必须幂等返回 OK。
        rm_video_receiver_stop(receiver) != RM2027_OK) {
        // 正常销毁句柄并释放线程/解码器。
        rm_video_receiver_destroy(receiver);
        // 报告停止语义不符合预期。
        return Fail("重复 stop 应安全返回 OK");
    }
    // 正常销毁句柄并释放线程/解码器。
    rm_video_receiver_destroy(receiver);
    // 验证空指针销毁安全。
    rm_video_receiver_destroy(nullptr);

    // 输出尺寸、序号和非零像素统计。
    std::printf("[PASS] sdk_video %dx%d sequence=%llu frame_count>0 non_zero=%d\n", width,
                // 提供其余 printf 参数。
                height, sequence, non_zero);
    // 全部集成断言通过。
    return 0;
}
