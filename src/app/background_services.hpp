// background_services.hpp：后台服务（IO 线程 / MQTT / UDP 视频 / 串口手柄）。

#pragma once

#include <pch.hpp>

#include "app/application_types.hpp"

#include <optional>

struct State;

namespace RoboGo::io {
class MqttClient;
}

namespace RoboGo::app {

// 汇总后台线程与网络/视频服务；主线程只通过本类取消息与最新视频帧。
// 线程边界：主线程调用本类接口；IO/解码线程只在内部回调里入队，不直接触碰 State。
class BackgroundServices {
public:
    // 按启动选项创建 MQTT/UDP/串口与 IO 线程；单个组件失败只降级，不抛异常。
    explicit BackgroundServices(const LaunchOptions &options);
    // 停止全部服务并回收线程（幂等）。
    ~BackgroundServices();
    BackgroundServices(const BackgroundServices &) = delete;
    BackgroundServices &operator=(const BackgroundServices &) = delete;

    // MQTT 客户端：主线程用于发布指令与查询连接状态。
    RoboGo::io::MqttClient &mqtt_client();

    // 设置 UDP 视频是否按 180° 显示（只影响绘制 UV）。
    void SetUdpVideoInverted(bool enabled);

    // 查询 UDP 视频是否按 180° 显示。
    [[nodiscard]] bool IsUdpVideoInverted() const;

    // 消费所有已到达的 MQTT 消息（主线程每帧调用并取空）。
    void ProcessMessages(State &state);

    // 取最新一帧 UDP 视频（无新帧时返回 nullopt；用完必须 ReleaseUdpVideoFrame）。
    std::optional<VideoFrame> TakeLatestVideoFrame();

    // 把用完的帧缓冲归还池中；必须与 TakeLatestVideoFrame 成对调用。
    void ReleaseUdpVideoFrame(VideoFrame &&frame);

    // UDP 视频队列当前积压。
    [[nodiscard]] int UdpVideoQueueDepth() const;

    // 视频帧池当前借出的缓冲数。
    [[nodiscard]] int VideoPoolInUse() const;

    // 停止所有后台线程与服务，可重复调用。
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace RoboGo::app
