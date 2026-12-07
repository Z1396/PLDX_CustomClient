// command_actions.hpp：面板可调用的“动作”集合。
//
// 目的：让 UI 只表达“要做什么”，不再直接拼 protobuf / include command_sender。
// 真实实现绑定到 MqttClient；测试或预览可以调用 Bind(nullptr) 变成安全空实现。
#pragma once

#include <cstdint>

#include <messages.pb.h>

#include "io/mqtt_client.hpp"

namespace RoboGo::io {

enum class RuneActionResult {
    Queued,
    NotConnected,
    RateLimited,
    PublishFailed,
};

// UI 动作门面：Assembly/Common/Dart/Sentry/Performance/MapMarker/Rune。
// 所有方法都走既有 command_sender / CommandService，不改变协议与限频。
class CommandActions {
public:
    static CommandActions &Default();

    void Bind(MqttClient *client);
    void Unbind();
    [[nodiscard]] bool IsBound() const;

    void Assembly(uint32_t difficulty, uint32_t operation) const;
    void Common(uint32_t cmd_type, uint32_t param = 0) const;
    void Dart(uint32_t target_id, bool open, bool launch_confirm) const;
    void Sentry(uint32_t command_id) const;
    void Performance(const RobotPerformanceSelectionCommand &command) const;
    void MapMarker(float map_x, float map_y, bool include_sentry) const;

    [[nodiscard]] bool RuneLinkReady() const;
    [[nodiscard]] long long RuneCooldownMs() const;
    RuneActionResult ActivateRune() const;

private:
    MqttClient *client_ = nullptr;
};

}  // namespace RoboGo::io
