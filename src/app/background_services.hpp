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
class BackgroundServices {
public:
    explicit BackgroundServices(const LaunchOptions &options);
    ~BackgroundServices();
    BackgroundServices(const BackgroundServices &) = delete;
    BackgroundServices &operator=(const BackgroundServices &) = delete;

    RoboGo::io::MqttClient &mqtt_client();

    // 设置 UDP 视频是否按 180° 显示（只影响绘制 UV）。
    void SetUdpVideoInverted(bool enabled);

    // 查询 UDP 视频是否按 180° 显示。
    [[nodiscard]] bool IsUdpVideoInverted() const;

    // 消费所有已到达的 MQTT 消息。
    void ProcessMessages(State &state);

    // 取最新一帧 UDP 视频（无新帧时返回 nullopt）。
    std::optional<VideoFrame> TakeLatestVideoFrame();

    // 把用完的帧缓冲归还池中。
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
