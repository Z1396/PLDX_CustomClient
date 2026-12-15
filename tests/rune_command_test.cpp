// F04 能量机关指令：固定字段、100ms 限频、连接状态与 topic/type 校验。
// 使用记录 publish 调用的轻量 MQTT 接口替身，不启动 broker，也不依赖 UI。
//
// 锁死的契约：
// 1) activate 恒为 1，且 optional uint32 的 wire 编码固定为 08 01 共两字节；
// 2) 限频窗口为“距上次成功发送 100ms”，99ms 必须拒绝、100ms 必须放行，Remaining 向上取整；
// 3) 未连接（Idle/Connecting/Failed）既不发布也不消耗配额；
// 4) topic 与消息类型不一致时校验器必须报 TYPE_MISMATCH 且不发布。
// 失败意味着：能量机关可能被重复触发，或指令被发到错误 topic 上而裁判系统静默丢弃。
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
// 时间类型直接取限频器的定义，保证注入的时间点与生产代码用同一个时钟类型。
using Clock = io::RuneActivateRateLimiter::Clock;
using TimePoint = io::RuneActivateRateLimiter::TimePoint;

int g_checks = 0;
int g_failed = 0;

// 布尔断言：失败只计数并打印，不中断后续用例。
void Check(bool condition, const char *what) {
    ++g_checks;
    if (!condition) {
        ++g_failed;
        std::printf("FAIL  %s\n", what);
    }
}

// 整数断言：同时输出期望与实际，便于发现限频边界（99/100ms）的差一处错。
void CheckEq(long long actual, long long expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);
    }
}

// 一次 publish 调用的记录：topic 与原始负载都要保留，前者验证话题、后者验证 wire 字节。
struct PublishedMessage {
    std::string topic;
    std::string payload;
};

// MQTT 客户端的最小替身：只实现 SendRuneActivateCommand 用到的两个接口。
// 生命周期由用例的栈作用域管理；不做线程安全，本文件全程单线程。
class FakeMqttClient {
public:
    // 可写状态：用例通过它模拟未连接/连接中/已连接/失败
    io::MqttClient::ConnectionState state = io::MqttClient::ConnectionState::Idle;
    // 所有 publish 调用的顺序记录
    std::vector<PublishedMessage> published;

    // 连接状态查询接口，与真实 MqttClient 保持同签名以便模板替换。
    [[nodiscard]] io::MqttClient::ConnectionState get_connection_state() const {
        return state;
    }

    // 记录而不真正投递：用来断言“到底有没有发出去”。
    void publish(const std::string &topic, const std::string &payload) {
        published.push_back({topic, payload});
    }
};

/**
 * @brief 校验激活命令的固定字段与 wire 编码。
 * @note 这里断言字节级结果（08 01）：字段号或取值一旦被改动，对端只会静默忽略这条指令，
 *       不会返回错误，单看代码很难发现，因此必须在这一层锁死。
 */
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

/**
 * @brief 逐条校验限频器在边界上的判定与剩余时间。
 * @note 起始时间取 TimePoint{} + 1000s 这类非零值，避免与“从未发送过”的默认时间点混淆，
 *       也让注入的时间差更直观。
 *       另验证“窗口相对上次成功发送”而非固定节拍：150ms 时距上次成功发送仅 50ms，故仍未到期。
 */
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

/**
 * @brief 校验实际发送路径：连接正常时发布一次，限频内不再发布。
 * @note 断言包含 topic 名与解析后的 activate 值，确保发布的是“能量机关激活”而不是别的指令。
 */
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

/**
 * @brief 校验未连接时既不发布、也不占用限频配额。
 * @note 这条最容易实现错：若先 MarkSent 再判连接，用户在断线时狂点按钮，
 *       一旦重连成功反而要等 100ms 才能发出——表现为“点了没反应”。
 */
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

/**
 * @brief 校验 topic 与消息类型不一致时被唯一出口门禁拦下。
 * @note 两个方向都覆盖：把 Rune 消息发到 DartCommand，以及把 GameStatus 发到 Rune topic。
 *       后者直接断言 rule_id 为 TYPE_MISMATCH，保证日志里能一眼看出是类型问题。
 */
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

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败。
 */
int main() {
    TestFixedField();
    TestRateLimiterBoundaries();
    TestSendAndThrottle();
    TestDisconnectedDoesNotPublishOrConsumeQuota();
    TestWrongTopicTypeRejected();

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
