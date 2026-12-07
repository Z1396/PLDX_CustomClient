// SDK 视频接收器集成测试（Task 15b）。
//
// 通过 C ABI 创建一个独立 VideoReceiver，把确定性 HEVC 样本按 8 字节大端
// 分片头打包后经 UDP 发到本机，校验能解出 320x180 RGBA 帧且像素非全零。
#include "rm2027_sdk/rm2027_c.h"

#include <boost/asio.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using boost::asio::ip::udp;

constexpr std::size_t kShardPayloadBytes = 1392;
constexpr std::uint16_t kFrameWidth = 320;
constexpr std::uint16_t kFrameHeight = 180;

std::vector<std::uint8_t> ReadFile(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file),
                                     std::istreambuf_iterator<char>());
}

void WriteBigEndian16(std::uint8_t *out, const std::uint16_t value) {
    out[0] = static_cast<std::uint8_t>(value >> 8);
    out[1] = static_cast<std::uint8_t>(value & 0xFF);
}

void WriteBigEndian32(std::uint8_t *out, const std::uint32_t value) {
    out[0] = static_cast<std::uint8_t>(value >> 24);
    out[1] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
    out[2] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    out[3] = static_cast<std::uint8_t>(value & 0xFF);
}

// 把一个完整 HEVC 访问单元切成协议分片发送。frame_id 递增用于重试。
void SendSample(udp::socket &socket, const udp::endpoint &target,
                const std::vector<std::uint8_t> &sample, const std::uint16_t frame_id) {
    const auto total = static_cast<std::uint32_t>(sample.size());
    std::uint16_t shard_id = 0;
    for (std::size_t offset = 0; offset < sample.size(); offset += kShardPayloadBytes) {
        const std::size_t payload = std::min(kShardPayloadBytes, sample.size() - offset);
        std::vector<std::uint8_t> packet(8 + payload);
        WriteBigEndian16(packet.data(), frame_id);
        WriteBigEndian16(packet.data() + 2, shard_id++);
        WriteBigEndian32(packet.data() + 4, total);
        std::memcpy(packet.data() + 8, sample.data() + offset, payload);
        boost::system::error_code error;
        socket.send_to(boost::asio::buffer(packet), target, 0, error);
        if (error) {
            std::printf("send_to 失败: %s\n", error.message().c_str());
            return;
        }
    }
}

std::uint16_t ReserveFreeUdpPort() {
    boost::asio::io_context io;
    udp::socket probe(io);
    probe.open(udp::v4());
    probe.bind(udp::endpoint(udp::v4(), 0));
    const std::uint16_t port = probe.local_endpoint().port();
    probe.close();
    return port;
}

int Fail(const char *message) {
    std::printf("[FAIL] %s\n", message);
    return 1;
}

}  // namespace

int main() {
    const std::string sample_path = std::string(RM2027_TEST_DATA_DIR) +
                                    "/sdk_video_320x180.h265";
    const std::vector<std::uint8_t> sample = ReadFile(sample_path);
    if (sample.empty()) return Fail("无法读取 HEVC 测试样本");

    // 参数校验。
    if (rm_video_receiver_new("127.0.0.1", 0, "hevc", nullptr) != nullptr) {
        return Fail("port=0 应返回 NULL");
    }
    if (rm_video_receiver_new("127.0.0.1", 3334, "bogus", nullptr) != nullptr) {
        return Fail("非法 codec 应返回 NULL");
    }

    const std::uint16_t port = ReserveFreeUdpPort();
    rm2027_video_receiver *receiver =
            rm_video_receiver_new("127.0.0.1", port, "hevc", nullptr);
    if (receiver == nullptr) return Fail("rm_video_receiver_new 失败");

    int width = 0;
    int height = 0;
    unsigned long long sequence = 0;
    if (rm_video_receiver_frame_info(receiver, &width, &height, &sequence) !=
        RM2027_ERR_NO_FRAME) {
        rm_video_receiver_destroy(receiver);
        return Fail("启动前 frame_info 应返回 NO_FRAME");
    }
    if (rm_video_receiver_start(receiver) != RM2027_OK) {
        std::printf("[FAIL] start: %s\n", rm_video_receiver_last_error(receiver));
        rm_video_receiver_destroy(receiver);
        return 1;
    }

    boost::asio::io_context io;
    udp::socket sender(io);
    sender.open(udp::v4());
    const udp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), port);

    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(kFrameWidth) * kFrameHeight * 4);
    bool received = false;
    for (std::uint16_t attempt = 1; attempt <= 10 && !received; ++attempt) {
        SendSample(sender, target, sample, attempt);
        const int code = rm_video_receiver_read_rgba(
                receiver, rgba.data(), rgba.size(), &width, &height, &sequence, 500);
        if (code == RM2027_OK) {
            received = true;
            break;
        }
        if (code != RM2027_ERR_NO_FRAME) {
            std::printf("[FAIL] read_rgba code=%d error=%s\n", code,
                        rm_video_receiver_last_error(receiver));
            rm_video_receiver_destroy(receiver);
            return 1;
        }
    }
    if (!received) {
        std::printf("[FAIL] 5s 内未收到可解码帧: %s\n",
                    rm_video_receiver_last_error(receiver));
        rm_video_receiver_destroy(receiver);
        return 1;
    }
    if (width != kFrameWidth || height != kFrameHeight) {
        std::printf("[FAIL] 帧尺寸 %dx%d，期望 %ux%u\n", width, height, kFrameWidth,
                    kFrameHeight);
        rm_video_receiver_destroy(receiver);
        return 1;
    }
    if (sequence == 0 || rm_video_receiver_frame_count(receiver) == 0) {
        rm_video_receiver_destroy(receiver);
        return Fail("帧序号/计数未推进");
    }

    std::uint64_t sum = 0;
    int non_zero = 0;
    bool alpha_ok = true;
    for (std::size_t index = 0; index + 3 < rgba.size(); index += 4) {
        sum += rgba[index] + rgba[index + 1] + rgba[index + 2];
        if (rgba[index] != 0 || rgba[index + 1] != 0 || rgba[index + 2] != 0) ++non_zero;
        if (rgba[index + 3] != 0xFF) alpha_ok = false;
    }
    if (sum == 0 || non_zero < 1000 || !alpha_ok) {
        rm_video_receiver_destroy(receiver);
        return Fail("RGBA 像素内容异常（全零/透明/样本不足）");
    }

    if (rm_video_receiver_stop(receiver) != RM2027_OK ||
        rm_video_receiver_stop(receiver) != RM2027_OK) {
        rm_video_receiver_destroy(receiver);
        return Fail("重复 stop 应安全返回 OK");
    }
    rm_video_receiver_destroy(receiver);
    rm_video_receiver_destroy(nullptr);

    std::printf("[PASS] sdk_video %dx%d sequence=%llu frame_count>0 non_zero=%d\n", width,
                height, sequence, non_zero);
    return 0;
}
