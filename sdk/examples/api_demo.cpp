// api_demo.cpp：只使用 rm2027_sdk 公开头文件的独立示例。
//
// 构建后可直接运行（需本地 mock broker）：
//   ./rm2027_sdk_api_demo [host] [port]
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "rm2027_sdk/client.hpp"
#include "rm2027_sdk/messages.hpp"
#include "rm2027_sdk/video_receiver.hpp"
int main(int argc, char **argv) {
    rm2027::Client::Options options;
    if (argc > 1) {
        options.host = argv[1];
    }
    if (argc > 2) {
        options.port = argv[2];
    }
    options.client_id = "rm2027_sdk_demo";

    rm2027::Client client(options);
    client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus> status) {
        std::cout << "[demo] GameStatus stage=" << status->current_stage
                  << " red=" << status->red_score << " blue=" << status->blue_score << '\n';
    });

    client.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto command = std::make_unique<rm2027::CommonCommand>();
    // 确认复活
    command->cmd_type = 3;
    command->param = 0;
    if (!client.send(std::move(command))) {
        std::cout << "[demo] send 失败: " << client.last_error() << '\n';
    }

    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto status = client.subscription_status();
    std::cout << "[demo] SUBACK topics=" << status.size()
              << " connected=" << (client.is_connected() ? "true" : "false") << '\n';
    client.stop();

    // 视频接收与 MQTT 客户端相互独立；无图传时会打印超时。
    rm2027::VideoReceiverOptions video_options;
    video_options.codec = "hevc";
    if (argc > 3) {
        video_options.port = static_cast<std::uint16_t>(std::stoi(argv[3]));
    }
    rm2027::VideoReceiver video(video_options);
    if (!video.start()) {
        std::cout << "[demo] video start 失败: " << video.last_error() << '\n';
        return 0;
    }
    rm2027::VideoFrame frame;
    if (video.wait_for_frame(frame, 1000)) {
        std::cout << "[demo] video " << frame.width << "x" << frame.height
                  << " rgba_bytes=" << frame.rgba.size() << '\n';
    } else {
        std::cout << "[demo] video 1s 内无帧（无图传或 codec 不匹配）\n";
    }
    video.stop();
    return 0;
}
