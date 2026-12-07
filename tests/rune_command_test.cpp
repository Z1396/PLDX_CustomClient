// F04 能量机关指令：固定字段、100ms 限频、连接状态与 topic/type 校验。
// 使用记录 publish 调用的轻量 MQTT 接口替身，不启动 broker，也不依赖 UI。
#include <messages.pb.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "io/command_sender.hpp"
namespace {

namespace io = RoboGo::io;
using Clock = io::RuneActivateRateLimiter::Clock;
using TimePoint = io::RuneActivateRateLimiter::TimePoint;

int g_checks = 0;
int g_failed = 0;

void Check(bool condition, const char *what) {
    ++g_checks;
    if (!condition) {
        ++g_failed;
        std::printf("FAIL  %s\n", what);
    }
}

void CheckEq(long long actual, long long expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);
    }
}

struct PublishedMessage {
    std::string topic;
    std::string payload;
};

class FakeMqttClient {
public:
    io::MqttClient::ConnectionState state = io::MqttClient::ConnectionState::Idle;
    std::vector<PublishedMessage> published;

    [[nodiscard]] io::MqttClient::ConnectionState get_connection_state() const {
        return state;
    }

    void publish(const std::string &topic, const std::string &payload) {
        published.push_back({topic, payload});
    }
};

void TestFixedField() {
    const RuneActivateCommand command = io::MakeRuneActivateCommand();
    CheckEq(command.activate(), 1, "activate is fixed to 1");

    std::string bytes;
    Check(command.SerializeToString(&bytes), "rune command serializes");
    CheckEq(bytes.size(), 2, "optional uint32 1 uses two wire bytes");
    CheckEq(static_cast<unsigned char>(bytes[0]), 0x08, "field number 1, varint wire type");
    CheckEq(static_cast<unsigned char>(bytes[1]), 0x01, "wire value is 1");

    RuneActivateCommand decoded;
    Check(decoded.ParseFromString(bytes), "serialized command can be parsed");
    CheckEq(decoded.activate(), 1, "parsed activate remains 1");
}

void TestRateLimiterBoundaries() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(1000);
    io::RuneActivateRateLimiter limiter;

    Check(limiter.IsDue(t0), "first activation is allowed");
    CheckEq(limiter.Remaining(t0).count(), 0, "no wait before first activation");
    Check(limiter.TryAcquire(t0), "first acquire succeeds");
    Check(!limiter.TryAcquire(t0), "same instant rejected");
    Check(!limiter.IsDue(t0 + std::chrono::milliseconds(99)), "99ms rejected");
    CheckEq(limiter.Remaining(t0 + std::chrono::milliseconds(99)).count(), 1,
            "99ms leaves 1ms rounded up");
    Check(limiter.IsDue(t0 + std::chrono::milliseconds(100)), "exactly 100ms allowed");
    CheckEq(limiter.Remaining(t0 + std::chrono::milliseconds(100)).count(), 0,
            "no wait at exactly 100ms");
    Check(limiter.TryAcquire(t0 + std::chrono::milliseconds(100)), "100ms acquire succeeds");
    Check(!limiter.IsDue(t0 + std::chrono::milliseconds(150)),
          "window is relative to last successful send");
    Check(limiter.IsDue(t0 + std::chrono::milliseconds(200)), "next 100ms boundary allowed");
}

void TestSendAndThrottle() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(2000);
    FakeMqttClient mqtt;
    mqtt.state = io::MqttClient::ConnectionState::Connected;
    io::RuneActivateRateLimiter limiter;

    Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
              io::RuneActivateSendResult::Queued,
          "connected first send queued");
    CheckEq(static_cast<long long>(mqtt.published.size()), 1, "first send publishes once");
    Check(mqtt.published[0].topic == "RuneActivateCommand", "correct MQTT topic");

    RuneActivateCommand first;
    Check(first.ParseFromString(mqtt.published[0].payload), "published payload parses");
    CheckEq(first.activate(), 1, "published activate is 1");

    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(1)) ==
              io::RuneActivateSendResult::RateLimited,
          "immediate second send rate limited");
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(99)) ==
              io::RuneActivateSendResult::RateLimited,
          "99ms send rate limited");
    CheckEq(static_cast<long long>(mqtt.published.size()), 1, "limited attempts do not publish");

    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(100)) ==
              io::RuneActivateSendResult::Queued,
          "100ms send allowed");
    CheckEq(static_cast<long long>(mqtt.published.size()), 2, "100ms boundary publishes once more");
}

void TestDisconnectedDoesNotPublishOrConsumeQuota() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(3000);
    FakeMqttClient mqtt;
    io::RuneActivateRateLimiter limiter;

    for (const auto state : {io::MqttClient::ConnectionState::Idle,
                             io::MqttClient::ConnectionState::Connecting,
                             io::MqttClient::ConnectionState::Failed}) {
        mqtt.state = state;
        Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
                  io::RuneActivateSendResult::NotConnected,
              "non-connected state reports NotConnected");
    }
    CheckEq(static_cast<long long>(mqtt.published.size()), 0, "disconnected attempts publish zero");
    Check(limiter.IsDue(t0), "failed connection attempt does not consume rate quota");

    mqtt.state = io::MqttClient::ConnectionState::Connected;
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
              io::RuneActivateSendResult::Queued,
          "connect then immediate send allowed at same injected time");
    CheckEq(static_cast<long long>(mqtt.published.size()), 1,
            "connected send after failures publishes once");
}

void TestWrongTopicTypeRejected() {
    FakeMqttClient mqtt;
    mqtt.state = io::MqttClient::ConnectionState::Connected;

    const bool published = io::PublishCommand(
        mqtt, "DartCommand", io::MakeRuneActivateCommand());
    Check(!published, "Rune message on DartCommand topic rejected by validator");
    CheckEq(static_cast<long long>(mqtt.published.size()), 0, "topic/type mismatch publishes zero");

    GameStatus wrong_type;
    const auto validation = RoboGo::protocol::ValidateOutgoing(
        "RuneActivateCommand", wrong_type);
    Check(!validation.has_value(), "non-Rune message on Rune topic rejected");
    if (!validation.has_value()) {
        Check(validation.error().rule_id == "TYPE_MISMATCH", "mismatch has TYPE_MISMATCH rule");
    } else {
        Check(false, "mismatch error detail exists");
    }
}

}  // namespace

int main() {
    TestFixedField();
    TestRateLimiterBoundaries();
    TestSendAndThrottle();
    TestDisconnectedDoesNotPublishOrConsumeQuota();
    TestWrongTopicTypeRejected();

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
