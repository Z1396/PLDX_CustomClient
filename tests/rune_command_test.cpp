// rune_command_test.cpp：F04 能量机关指令：固定字段、100ms 限频、连接状态与 topic/type 校验。
//
// 测试策略：用记录 publish 调用的轻量 MQTT 接口替身和注入时间，不启动 broker、不 sleep、
// 不依赖 UI。覆盖消息字节编码、99/100ms 窗口边界、失败连接不消耗配额，以及错误 topic/type。
//
// 锁死的契约：
// 1) activate 恒为 1，且 optional uint32 的 wire 编码固定为 08 01 共两字节；
// 2) 限频窗口为“距上次成功发送 100ms”，99ms 必须拒绝、100ms 必须放行，Remaining 向上取整；
// 3) 未连接（Idle/Connecting/Failed）既不发布也不消耗配额；
// 4) topic 与消息类型不一致时校验器必须报 TYPE_MISMATCH 且不发布。
// 失败意味着：能量机关可能被重复触发，或指令被发到错误 topic 上而裁判系统静默丢弃。
#include <messages.pb.h>  // RuneActivateCommand、GameStatus 等 protobuf 消息。

#include <chrono>   // 毫秒级注入时间增量。
#include <cstdint>  // unsigned char 等定宽相关类型。
#include <cstdio>   // 断言和汇总输出。
#include <string>   // topic、payload 与错误文本。
#include <utility>  // 移动语义支持。
#include <vector>   // 按顺序保存发布记录。

#include "io/command_sender.hpp"  // 被测能量机关发送、限频器和统一发布门禁。
namespace {

// 简化命令行服务命名空间引用。
namespace io = RoboGo::io;
// 时间类型直接取限频器的定义，保证注入的时间点与生产代码用同一个时钟类型。
using Clock = io::RuneActivateRateLimiter::Clock;
// 直接复用限频器定义的时间点类型。
using TimePoint = io::RuneActivateRateLimiter::TimePoint;

int g_checks = 0;  // 断言总数。
int g_failed = 0;  // 失败数。

// 布尔断言：失败只计数并打印，不中断后续用例。
void Check(bool condition, const char *what) {
    ++g_checks;  // 累计检查。
    // 条件不成立时累计失败并输出检查点。
    if (!condition) {
        ++g_failed;                     // 失败数加一。
        std::printf("FAIL  %s\n", what);  // 输出失败检查点。
    }
}

// 整数断言：同时输出期望与实际，便于发现限频边界（99/100ms）的差一处错。
void CheckEq(long long actual, long long expected, const char *what) {
    ++g_checks;  // 累计检查。
    // 数值不等时累计失败并输出差异。
    if (actual != expected) {
        ++g_failed;  // 记录失败。
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);  // 打印期望值和实际值。
    }
}

// 一次 publish 调用的记录：topic 与原始负载都要保留，前者验证话题、后者验证 wire 字节。
struct PublishedMessage {
    std::string topic;    // MQTT topic。
    std::string payload;  // 已序列化的 protobuf 二进制内容。
};

// MQTT 客户端的最小替身：只实现 SendRuneActivateCommand 用到的两个接口。
// 生命周期由用例的栈作用域管理；不做线程安全，本文件全程单线程。
class FakeMqttClient {
// 公共接口。
public:
    // 可写状态：用例通过它模拟未连接/连接中/已连接/失败
    io::MqttClient::ConnectionState state = io::MqttClient::ConnectionState::Idle;
    // 所有 publish 调用的顺序记录
    std::vector<PublishedMessage> published;

    // 连接状态查询接口，与真实 MqttClient 保持同签名以便模板替换。
    [[nodiscard]] io::MqttClient::ConnectionState get_connection_state() const {
        return state;  // 返回测试当前模拟的状态。
    }

    // 记录而不真正投递：用来断言“到底有没有发出去”。
    void publish(const std::string &topic, const std::string &payload) {
        published.push_back({topic, payload});  // 复制到记录数组，保留调用顺序。
    }
};

/**
 * @brief 校验激活命令的固定字段与 wire 编码。
 * @note 这里断言字节级结果（08 01）：字段号或取值一旦被改动，对端只会静默忽略这条指令，
 *       不会返回错误，单看代码很难发现，因此必须在这一层锁死。
 */
void TestFixedField() {
    const RuneActivateCommand command = io::MakeRuneActivateCommand();  // 构造固定命令。
    CheckEq(command.activate(), 1, "activate is fixed to 1");  // activate 必须恒为 1。

    std::string bytes;  // 接收 protobuf 序列化结果。
    Check(command.SerializeToString(&bytes), "rune command serializes");  // 序列化必须成功。
    CheckEq(bytes.size(), 2, "optional uint32 1 uses two wire bytes");  // field tag + value 共 2 字节。
    CheckEq(static_cast<unsigned char>(bytes[0]), 0x08, "field number 1, varint wire type");  // tag 0x08 表示字段 1、wire type 0。
    CheckEq(static_cast<unsigned char>(bytes[1]), 0x01, "wire value is 1");  // varint 值为 1。

    RuneActivateCommand decoded;  // 用于回读的空消息。
    Check(decoded.ParseFromString(bytes), "serialized command can be parsed");  // 自己的编码必须能被 protobuf 解析。
    CheckEq(decoded.activate(), 1, "parsed activate remains 1");  // 回读字段值保持 1。
}

/**
 * @brief 逐条校验限频器在边界上的判定与剩余时间。
 * @note 起始时间取 TimePoint{} + 1000s 这类非零值，避免与“从未发送过”的默认时间点混淆，
 *       也让注入的时间差更直观。
 *       另验证“窗口相对上次成功发送”而非固定节拍：150ms 时距上次成功发送仅 50ms，故仍未到期。
 */
void TestRateLimiterBoundaries() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(1000);  // 非零固定起点。
    io::RuneActivateRateLimiter limiter;                             // 初始从未成功发送。

    Check(limiter.IsDue(t0), "first activation is allowed");  // 首次激活不受限。
    CheckEq(limiter.Remaining(t0).count(), 0, "no wait before first activation");  // 首次无需等待。
    Check(limiter.TryAcquire(t0), "first acquire succeeds");  // 第一次占用发送配额成功。
    Check(!limiter.TryAcquire(t0), "same instant rejected");  // 同一时刻第二次必须拒绝。
    Check(!limiter.IsDue(t0 + std::chrono::milliseconds(99)), "99ms rejected");  // 99ms 仍在窗口内。
    // 校验 99ms 时剩余等待向上取整为 1ms。
    CheckEq(limiter.Remaining(t0 + std::chrono::milliseconds(99)).count(), 1,
            "99ms leaves 1ms rounded up");  // 剩余 1ms，时间差按毫秒向上取整。
    Check(limiter.IsDue(t0 + std::chrono::milliseconds(100)), "exactly 100ms allowed");  // 恰好到期。
    // 校验 100ms 时剩余等待为 0。
    CheckEq(limiter.Remaining(t0 + std::chrono::milliseconds(100)).count(), 0,
            "no wait at exactly 100ms");  // 到期后剩余时间为 0。
    Check(limiter.TryAcquire(t0 + std::chrono::milliseconds(100)), "100ms acquire succeeds");  // 第二次配额获取成功并刷新基准。
    // 校验窗口相对上次成功发送计算。
    Check(!limiter.IsDue(t0 + std::chrono::milliseconds(150)),
          "window is relative to last successful send");  // 距第二次成功仅 50ms，不能按首次 t0 判定到期。
    Check(limiter.IsDue(t0 + std::chrono::milliseconds(200)), "next 100ms boundary allowed");  // 距第二次成功恰好 100ms。
}

/**
 * @brief 校验实际发送路径：连接正常时发布一次，限频内不再发布。
 * @note 断言包含 topic 名与解析后的 activate 值，确保发布的是“能量机关激活”而不是别的指令。
 */
void TestSendAndThrottle() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(2000);  // 独立时间基准。
    FakeMqttClient mqtt;  // 发布替身。
    mqtt.state = io::MqttClient::ConnectionState::Connected;  // 模拟已连接。
    io::RuneActivateRateLimiter limiter;  // 全新限频器。

    // 校验首次连接发送返回 Queued。
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
              // 条件续行：首次发送返回已入队。
              io::RuneActivateSendResult::Queued,
          "connected first send queued");  // 首次发送应进入 Queued 状态。
    CheckEq(static_cast<long long>(mqtt.published.size()), 1, "first send publishes once");  // 首次只发布一次。
    Check(mqtt.published[0].topic == "RuneActivateCommand", "correct MQTT topic");  // topic 必须匹配消息类型。

    RuneActivateCommand first;  // 解析首次发布的二进制负载。
    Check(first.ParseFromString(mqtt.published[0].payload), "published payload parses");  // 负载必须是合法 protobuf。
    CheckEq(first.activate(), 1, "published activate is 1");  // 实际线上字段为 1。

    // 校验 1ms 重复发送被限频。
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(1)) ==
              // 条件续行：超过限频返回 RateLimited。
              io::RuneActivateSendResult::RateLimited,
          "immediate second send rate limited");  // 1ms 后重复点击被限频。
    // 校验 99ms 边界仍被限频。
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(99)) ==
              // 条件续行：第二次限频仍返回 RateLimited。
              io::RuneActivateSendResult::RateLimited,
          "99ms send rate limited");  // 99ms 边界仍拒绝。
    CheckEq(static_cast<long long>(mqtt.published.size()), 1, "limited attempts do not publish");  // 被限频的尝试不得到达 publish。

    // 校验 100ms 边界放行。
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0 + std::chrono::milliseconds(100)) ==
              // 条件续行：冷却后可再次入队。
              io::RuneActivateSendResult::Queued,
          "100ms send allowed");  // 100ms 边界放行。
    CheckEq(static_cast<long long>(mqtt.published.size()), 2, "100ms boundary publishes once more");  // 只新增一次发布。
}

/**
 * @brief 校验未连接时既不发布、也不占用限频配额。
 * @note 这条最容易实现错：若先 MarkSent 再判连接，用户在断线时狂点按钮，
 *       一旦重连成功反而要等 100ms 才能发出——表现为“点了没反应”。
 */
void TestDisconnectedDoesNotPublishOrConsumeQuota() {
    const TimePoint t0 = TimePoint{} + std::chrono::seconds(3000);  // 固定时间。
    FakeMqttClient mqtt;  // 初始状态为 Idle。
    io::RuneActivateRateLimiter limiter;  // 初始没有成功发送记录。

    // 遍历三种未连接状态逐一验证。
    for (const auto state : {io::MqttClient::ConnectionState::Idle,
                             // 条件续行：遍历连接中与失败状态。
                             io::MqttClient::ConnectionState::Connecting,
                             // 续行：失败状态枚举值。
                             io::MqttClient::ConnectionState::Failed}) {
        mqtt.state = state;  // 逐个模拟未连接子状态。
        // 校验未连接状态返回 NotConnected。
        Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
                  // 条件续行：未连接时返回 NotConnected。
                  io::RuneActivateSendResult::NotConnected,
              "non-connected state reports NotConnected");  // 三种状态都返回 NotConnected。
    }
    CheckEq(static_cast<long long>(mqtt.published.size()), 0, "disconnected attempts publish zero");  // 所有失败尝试均不发布。
    Check(limiter.IsDue(t0), "failed connection attempt does not consume rate quota");  // 配额仍未被消耗。

    mqtt.state = io::MqttClient::ConnectionState::Connected;  // 同一注入时刻恢复连接。
    // 校验恢复连接后同一时刻可立即发送。
    Check(io::SendRuneActivateCommand(mqtt, limiter, t0) ==
              // 条件续行：重连后发送返回已入队。
              io::RuneActivateSendResult::Queued,
          "connect then immediate send allowed at same injected time");  // 无需等待断线尝试产生的窗口。
    // 校验连接后只发布本次命令。
    CheckEq(static_cast<long long>(mqtt.published.size()), 1,
            "connected send after failures publishes once");  // 连接后只发布本次命令。
}

/**
 * @brief 校验 topic 与消息类型不一致时被唯一出口门禁拦下。
 * @note 两个方向都覆盖：把 Rune 消息发到 DartCommand，以及把 GameStatus 发到 Rune topic。
 *       后者直接断言 rule_id 为 TYPE_MISMATCH，保证日志里能一眼看出是类型问题。
 */
void TestWrongTopicTypeRejected() {
    FakeMqttClient mqtt;  // 发布计数替身。
    mqtt.state = io::MqttClient::ConnectionState::Connected;  // 排除连接状态对校验的干扰。

    // 用 Rune 消息冒充 DartCommand 触发类型校验。
    const bool published = io::PublishCommand(
        mqtt, "DartCommand", io::MakeRuneActivateCommand());  // Rune 消息冒充 DartCommand。
    Check(!published, "Rune message on DartCommand topic rejected by validator");  // 门禁必须拒绝。
    CheckEq(static_cast<long long>(mqtt.published.size()), 0, "topic/type mismatch publishes zero");  // 错误消息不得发布。

    GameStatus wrong_type;  // 与 RuneActivateCommand topic 不符的消息。
    // 直接调用校验器检查错误码。
    const auto validation = RoboGo::protocol::ValidateOutgoing(
        "RuneActivateCommand", wrong_type);  // 直接调用校验器以检查错误码。
    Check(!validation.has_value(), "non-Rune message on Rune topic rejected");  // 必须返回错误。
    // 校验失败时检查 rule_id。
    if (!validation.has_value()) {
        Check(validation.error().rule_id == "TYPE_MISMATCH", "mismatch has TYPE_MISMATCH rule");  // 错误分类必须准确。
    // 意外通过时补一条显式失败，避免漏检。
    } else {
        Check(false, "mismatch error detail exists");  // 若意外通过，补一条显式失败，避免漏检 error 分支。
    }
}

}  // namespace

/**
 * @brief 依次执行本文件全部用例。
 * @return 0 表示无失败，1 表示至少一条断言失败。
 */
int main() {
    TestFixedField();                  // 固定字段与 protobuf 字节编码。
    TestRateLimiterBoundaries();       // 99/100ms 和相对上次成功时间的窗口。
    TestSendAndThrottle();             // 实际发布路径与限频。
    TestDisconnectedDoesNotPublishOrConsumeQuota();  // 未连接不发布、不占配额。
    TestWrongTopicTypeRejected();      // topic/type 双向不匹配。

    std::printf("%d checks, %d failed\n", g_checks, g_failed);  // 输出统计。
    return g_failed == 0 ? 0 : 1;  // 任一失败返回非 0。
}
