// api_demo.cpp：只使用 rm2027_sdk 公开头文件的独立示例。
//
// 构建后可直接运行（需本地 mock broker）：
//   ./rm2027_sdk_api_demo [host] [port] [video_udp_port]
//
// 线程模型：MQTT 回调在 SDK 内部 IO 线程触发；main 线程负责 start/send/stop 和视频等待。
#include <chrono>
// std::uint16_t：视频端口转换。
#include <cstdint>
// std::cout：演示输出。
#include <iostream>
// std::make_unique：构造 protobuf 命令消息。
#include <memory>
// std::string：主机与端口参数。
#include <string>
// std::this_thread::sleep_for：演示中的等待。
#include <thread>

// SDK 公共客户端：连接、订阅、回调注册与发送。
#include "rm2027_sdk/client.hpp"
// SDK 公共消息类型：GameStatus、CommonCommand。
#include "rm2027_sdk/messages.hpp"
// 独立 UDP 视频接收器。
#include "rm2027_sdk/video_receiver.hpp"

/**
 * @brief 演示 SDK 的 MQTT 收发、订阅状态查询和视频接收。
 * @param argc 参数个数（含程序路径）。
 * @param argv argv[1]=host，argv[2]=MQTT port，argv[3]=UDP 视频端口，均可省略。
 * @return 始终返回 0；示例中的发送/启动失败只打印，不作为进程错误。
 */
int main(int argc, char **argv) {
    // 客户端默认配置，随后按命令行参数覆盖。
    rm2027::Client::Options options;
    // 第一个可选参数是 MQTT broker 主机。
    if (argc > 1) {
        // 将 argv[1] 作为 broker 主机。
        options.host = argv[1];
    }
    // 第二个可选参数是 MQTT broker 端口，保持字符串形式由 SDK 解析。
    if (argc > 2) {
        // 将 argv[2] 作为 broker 端口。
        options.port = argv[2];
    }
    // 固定 client id，便于在 broker 日志中识别本示例。
    options.client_id = "rm2027_sdk_demo";

    // 创建客户端对象；此时尚未建立网络连接。
    rm2027::Client client(options);
    // 注册 GameStatus 回调：SDK 收到并反序列化后，把独占消息对象交给回调。
    client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus> status) {
        // 打印阶段与双方比分；回调内不要做阻塞操作，以免影响 IO 线程。
        std::cout << "[demo] GameStatus stage=" << status->current_stage
                  // 日志续行：红蓝比分。
                  << " red=" << status->red_score << " blue=" << status->blue_score << '\n';
    // lambda 结束。
    });

    // 启动客户端内部 IO 线程并异步连接、订阅。
    client.start();
    // 等待 500ms，给连接和 SUBACK 留时间；示例不严格等待连接成功。
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // 构造一条通用指令演示发送；消息所有权通过 move 交给 SDK。
    auto command = std::make_unique<rm2027::CommonCommand>();
    // 确认复活：cmd_type=3，param=0（具体协议含义由消息定义约定）。
    command->cmd_type = 3;
    // 附带参数 param=0。
    command->param = 0;
    // send 返回 false 表示未入队/发送失败，通过 last_error 取原因。
    if (!client.send(std::move(command))) {
        // 打印发送失败原因。
        std::cout << "[demo] send 失败: " << client.last_error() << '\n';
    }

    // 再等待 2 秒以接收一些状态消息并完成订阅。
    std::this_thread::sleep_for(std::chrono::seconds(2));
    // 查询各 topic 的订阅结果，用于演示连接状态与 SUBACK 数量。
    const auto status = client.subscription_status();
    // 日志续行：SUBACK 主题数量。
    std::cout << "[demo] SUBACK topics=" << status.size()
              // 日志续行：连接状态。
              << " connected=" << (client.is_connected() ? "true" : "false") << '\n';
    // 停止客户端并回收 IO 线程；必须在 client 析构前完成。
    client.stop();

    // 视频接收与 MQTT 客户端相互独立；无图传时会打印超时。
    rm2027::VideoReceiverOptions video_options;
    // 指定 HEVC 解码，与模拟服务/图传编码保持一致。
    video_options.codec = "hevc";
    // 第三个可选参数是 UDP 视频端口；std::stoi 可能抛异常，示例未做非法输入处理。
    if (argc > 3) {
        // 解析 argv[3] 为视频 UDP 端口。
        video_options.port = static_cast<std::uint16_t>(std::stoi(argv[3]));
    }
    // 创建视频接收器，内部包含重组、解码与 RGBA 转换。
    rm2027::VideoReceiver video(video_options);
    // 启动接收/解码线程；失败时打印原因并结束示例。
    if (!video.start()) {
        // 打印视频启动失败原因。
        std::cout << "[demo] video start 失败: " << video.last_error() << '\n';
        // 视频启动失败时直接结束示例。
        return 0;
    }
    // 用于接收一帧转换后的 RGBA 数据。
    rm2027::VideoFrame frame;
    // 最多等待 1000ms；成功时 frame 内包含宽高和 RGBA 字节。
    if (video.wait_for_frame(frame, 1000)) {
        // 打印收到帧的尺寸与 RGBA 字节数。
        std::cout << "[demo] video " << frame.width << "x" << frame.height
                  // 日志续行：RGBA 字节数。
                  << " rgba_bytes=" << frame.rgba.size() << '\n';
    // 等待超时：提示无帧或 codec 不匹配。
    } else {
        // 超时通常意味着没有图传、端口不对或 codec 不匹配。
        std::cout << "[demo] video 1s 内无帧（无图传或 codec 不匹配）\n";
    }
    // 停止视频线程并释放解码资源。
    video.stop();
    // 示例正常结束。
    return 0;
}
