// command_actions.cpp：CommandActions 的真实 MQTT 实现。
#include "io/command_actions.hpp"

#include "io/command_sender.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

namespace RoboGo::io {

namespace {
CommandActions g_default_actions;  // UI 线程使用；Bind/Unbind 与主循环同线程
RuneActivateRateLimiter g_rune_limiter;
}  // namespace

CommandActions &CommandActions::Default() {
    return g_default_actions;
}

void CommandActions::Bind(MqttClient *client) {
    client_ = client;
}

void CommandActions::Unbind() {
    client_ = nullptr;
}

bool CommandActions::IsBound() const {
    return client_ != nullptr;
}

void CommandActions::Assembly(const uint32_t difficulty, const uint32_t operation) const {
    if (client_ == nullptr) return;
    SendAssemblyCommand(*client_, difficulty, operation);
}

void CommandActions::Common(const uint32_t cmd_type, const uint32_t param) const {
    if (client_ == nullptr) return;
    SendCommonCommand(*client_, cmd_type, param);
}

void CommandActions::Dart(const uint32_t target_id, const bool open, const bool launch_confirm) const {
    if (client_ == nullptr) return;
    SendDartCommand(*client_, target_id, open, launch_confirm);
}

void CommandActions::Sentry(const uint32_t command_id) const {
    if (client_ == nullptr) return;
    SendSentryCtrlCommand(*client_, command_id);
}

void CommandActions::Performance(const RobotPerformanceSelectionCommand &command) const {
    if (client_ == nullptr) return;
    SendRobotPerformanceSelectionCommand(*client_, command);
}

void CommandActions::MapMarker(const float map_x, const float map_y, const bool include_sentry) const {
    if (client_ == nullptr) return;
    send_map_marker_now(*client_, map_x, map_y, include_sentry);
}

bool CommandActions::RuneLinkReady() const {
    return client_ != nullptr &&
           IsRuneActivateLinkReady(client_->get_connection_state());
}

long long CommandActions::RuneCooldownMs() const {
    const auto remaining = g_rune_limiter.Remaining(RuneActivateRateLimiter::Clock::now());
    return remaining.count();
}

RuneActionResult CommandActions::ActivateRune() const {
    if (client_ == nullptr) return RuneActionResult::NotConnected;
    switch (SendRuneActivateCommand(*client_, g_rune_limiter)) {
        case RuneActivateSendResult::Queued:
            return RuneActionResult::Queued;
        case RuneActivateSendResult::NotConnected:
            return RuneActionResult::NotConnected;
        case RuneActivateSendResult::RateLimited:
            return RuneActionResult::RateLimited;
        case RuneActivateSendResult::PublishFailed:
            return RuneActionResult::PublishFailed;
    }
    return RuneActionResult::PublishFailed;
}

}  // namespace RoboGo::io
