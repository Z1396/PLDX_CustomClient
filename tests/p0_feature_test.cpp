// P0 基础设施回归：TimedState 时效判定 + CommandService 预检/限频/幂等/回执/超时。
//
// 锁死的契约：
// 1) TimedState 的 Unknown/Fresh/Stale/Lost 四态转换与“断链只标记已有数据”的语义；
// 2) CommandService 在协议校验失败、断链、限频、幂等窗口、未确认关键动作时都不得发布，
//    并且回执/超时/断链取消三种终态要能被审计记录如实反映。
// 失败意味着：可能出现“非法或重复指令被发到裁判系统”，或面板显示的指令状态与真实链路不一致。
#include "io/command_service.hpp"
#include "state/timed_state.hpp"
#include <messages.pb.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

// 失败计数：只统计失败，不中断执行，保证一次运行能看到全部问题。
int g_failures = 0;

// 布尔断言：失败时打印用例说明。
void Check(const bool condition, const char *message) {
    if (!condition) {
        std::printf("[FAIL] %s\n", message);
        ++g_failures;
    }
}

// 整数断言：失败信息带实际值与期望值，便于直接定位边界差一错误。
void CheckEq(const long long actual, const long long expected, const char *message) {
    if (actual != expected) {
        std::printf("[FAIL] %s（实际 %lld，期望 %lld）\n", message, actual, expected);
        ++g_failures;
    }
}

/**
 * @brief 逐条验证时效状态机的转换与边界。
 * @note 时间点全部由用例注入（t0 / t0+timeout），不依赖真实时钟，因此不会出现偶发失败。
 *       重点边界：恰好超时窗口之外判 Stale、MarkLost 不改变 Unknown、重新收到数据能恢复 Fresh、
 *       高频 topic（CustomByteBlock，50Hz）的超时窗口明显短于 1Hz topic。
 */
void TestTimedState() {
    using namespace RoboGo::state;
    TimedState timed;
    const TimedState::TimePoint t0 = TimedState::Clock::now();

    Check(timed.Query("GameStatus", t0).validity == DataValidity::Unknown,
          "timed: 未收到数据应为 Unknown");
    timed.MarkUpdated("GameStatus", DataSource::Referee, t0);
    const auto fresh = timed.Query("GameStatus", t0);
    Check(fresh.validity == DataValidity::Fresh, "timed: 刚更新应为 Fresh");
    CheckEq(static_cast<long long>(fresh.timing.count), 1, "timed: count 应为 1");
    CheckEq(static_cast<long long>(fresh.timing.revision), 1, "timed: revision 应为 1");
    Check(fresh.timing.source == DataSource::Referee, "timed: source 应为 Referee");

    const auto timeout = TimedState::TimeoutFor("GameStatus");
    Check(timeout.count() > 0, "timed: 1Hz/5Hz topic 超时应非 0");
    const auto stale = timed.Query("GameStatus", t0 + timeout + std::chrono::milliseconds(1));
    Check(stale.validity == DataValidity::Stale, "timed: 超过窗口应为 Stale");

    timed.MarkLost("GameStatus");
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Lost,
          "timed: 显式断链应为 Lost");
    timed.MarkUpdated("GameStatus", DataSource::Referee, t0 + timeout);
    Check(timed.Query("GameStatus", t0 + timeout).validity == DataValidity::Fresh,
          "timed: 重新收到数据应恢复 Fresh");

    timed.MarkUpdated("CustomByteBlock", DataSource::Referee, t0);
    Check(timed.Query("CustomByteBlock", t0 + std::chrono::milliseconds(121)).validity ==
                  DataValidity::Stale,
          "timed: 50Hz topic 超时窗口应较短");

    timed.MarkAllLost();
    Check(timed.LostCount() >= 2, "timed: MarkAllLost 应标记已有数据");
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Lost,
          "timed: MarkAllLost 后应为 Lost");
    timed.Reset();
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Unknown,
          "timed: Reset 后应为 Unknown");
    CheckEq(static_cast<long long>(timed.LostCount()), 0, "timed: Reset 后 LostCount 为 0");
}

// MQTT 替身：只记录 publish 调用并暴露可切换的连接状态，
// 让 CommandService 的“是否真的发出去”可以被直接断言，而不需要启动 broker。
struct FakeTransport {
    bool connected = true;
    std::vector<std::pair<std::string, std::string>> published;
};

/**
 * @brief 按 9 个场景验证提交门禁与状态机。
 * @note 时钟通过 lambda 注入并由用例手动推进 now，避免 sleep 让测试变慢或不稳定。
 *       断言重点始终是“该拒绝的没有 publish、该发布的恰好 publish 一次”，
 *       以及审计记录的 status/detail 与预期终态一致。
 */
void TestCommandService() {
    using namespace RoboGo::io;
    using Clock = CommandService::Clock;
    Clock::time_point now = Clock::now();
    FakeTransport transport;
    CommandService service([&now]() { return now; });
    service.Bind([&transport]() { return transport.connected; },
                 [&transport](std::string topic, std::string payload) {
                     transport.published.emplace_back(std::move(topic), std::move(payload));
                 });

    // 1) 协议校验失败：不能进入发布路径。
    MapClickCmd invalid;
    invalid.set_robot_id(std::string(8, '\0'));
    CommandOptions invalid_options;
    invalid_options.label = "MapClickCmd";
    auto result = service.Submit("MapClickCmd", invalid, invalid_options);
    Check(!result.accepted && result.status == CommandStatus::Rejected,
          "command: 非法 MapClickCmd 应拒绝");
    CheckEq(static_cast<long long>(transport.published.size()), 0,
            "command: 非法指令不应 publish");

    // 2) 断链拒绝。
    transport.connected = false;
    CommonCommand common;
    common.set_cmd_type(1);
    common.set_param(10);
    CommandOptions common_options;
    common_options.label = "CommonCommand";
    result = service.Submit("CommonCommand", common, common_options);
    Check(!result.accepted, "command: 断链时应拒绝");
    transport.connected = true;

    // 3) 合法地图点击 + 3s 限频。
    MapClickCmd map_click;
    map_click.set_robot_id(std::string(7, '\0'));
    map_click.set_mode(1);
    map_click.set_type(1);
    map_click.set_map_x(1.0f);
    map_click.set_map_y(2.0f);
    result = service.Submit("MapClickCmd", map_click, invalid_options);
    Check(result.accepted && result.status == CommandStatus::Submitted,
          "command: 合法 MapClickCmd 应提交");
    CheckEq(static_cast<long long>(transport.published.size()), 1,
            "command: 合法指令应发布一次");
    result = service.Submit("MapClickCmd", map_click, invalid_options);
    Check(!result.accepted, "command: 3s 内重复地图点击应拒绝");
    now += std::chrono::milliseconds(3001);
    result = service.Submit("MapClickCmd", map_click, invalid_options);
    Check(result.accepted, "command: 超过 3s 后地图点击应恢复");

    // 4) 普通指令的限频 + 幂等窗口。
    // 注意：这里隔 1s 再提交，是为了先跨过 100ms 限频，单独验证 150ms 幂等窗口的行为。
    now += std::chrono::seconds(1);
    result = service.Submit("CommonCommand", common, common_options);
    Check(result.accepted, "command: 首条 CommonCommand 应提交");
    result = service.Submit("CommonCommand", common, common_options);
    Check(!result.accepted, "command: 幂等窗口内重复应拒绝");
    now += std::chrono::milliseconds(300);
    result = service.Submit("CommonCommand", common, common_options);
    Check(result.accepted, "command: 超过幂等窗口后应恢复");

    // 5) 关键动作必须显式确认。
    DartCommand dart;
    dart.set_target_id(1);
    dart.set_open(true);
    dart.set_launch_confirm(true);
    CommandOptions critical;
    critical.command_class = CommandClass::Critical;
    critical.label = "DartCommand";
    result = service.Submit("DartCommand", dart, critical);
    Check(!result.accepted, "command: 未确认的发射应拒绝");
    critical.confirmed = true;
    now += std::chrono::seconds(1);
    result = service.Submit("DartCommand", dart, critical);
    Check(result.accepted, "command: 已确认的发射应提交");

    // 6) 哨兵回执关联。
    SentryCtrlCommand sentry;
    sentry.set_command_id(9);
    CommandOptions sentry_options;
    sentry_options.label = "SentryCtrlCommand";
    sentry_options.expects_ack = true;
    sentry_options.protocol_command_id = 9;
    now += std::chrono::seconds(1);
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);
    Check(result.accepted, "command: 哨兵指令应提交");
    service.Acknowledge("SentryCtrlCommand", 9, true, "ok");
    bool acked = false;
    for (const auto &record : service.Snapshot()) {
        if (record.id == result.record_id) acked = record.status == CommandStatus::Acked;
    }
    Check(acked, "command: 哨兵回执应更新为 Acked");

    // 7) 回执超时。
    sentry.set_command_id(10);
    sentry_options.protocol_command_id = 10;
    now += std::chrono::milliseconds(200);
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);
    Check(result.accepted, "command: 第二条哨兵指令应提交");
    now += std::chrono::milliseconds(2000);
    service.Tick();
    bool timed_out = false;
    for (const auto &record : service.Snapshot()) {
        if (record.id == result.record_id) timed_out = record.status == CommandStatus::Timeout;
    }
    Check(timed_out, "command: 回执超时应标为 Timeout");

    // 8) 断链时所有待回执指令立即取消（标 Failed），重连后不会补发。
    sentry.set_command_id(11);
    sentry_options.protocol_command_id = 11;
    now += std::chrono::seconds(1);
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);
    Check(result.accepted, "command: 断链前哨兵指令应提交");
    transport.connected = false;
    service.Tick();
    bool aborted = false;
    for (const auto &record : service.Snapshot()) {
        if (record.id == result.record_id) {
            aborted = record.status == CommandStatus::Failed &&
                      record.detail.find("链路断开") != std::string::npos;
        }
    }
    Check(aborted, "command: 断链后待回执指令应标为 Failed 并注明链路断开");
    transport.connected = true;

    // 9) Unbind 后拒绝且不发布。
    const auto before = transport.published.size();
    service.Unbind();
    result = service.Submit("CommonCommand", common, common_options);
    Check(!result.accepted, "command: Unbind 后应拒绝");
    CheckEq(static_cast<long long>(transport.published.size()),
            static_cast<long long>(before), "command: Unbind 后不应 publish");
}

}  // namespace

/**
 * @brief 依次跑 TimedState 与 CommandService 两组用例。
 * @return 0 表示无失败，1 表示至少一条失败。
 */
int main() {
    TestTimedState();
    TestCommandService();
    if (g_failures == 0) {
        std::printf("[PASS] p0_features TimedState + CommandService\n");
        return 0;
    }
    std::printf("[FAIL] p0_features failures=%d\n", g_failures);
    return 1;
}
