// p0_feature_test.cpp：TimedState 时效判定 + CommandService 预检/限频/幂等/回执/超时。
//
// 测试策略：时间由 lambda 注入并手动推进，避免 sleep 和调度抖动；传输层用只记录发布的
// FakeTransport 替代。先验证 Unknown/Fresh/Stale/Lost 状态机，再逐个场景检查提交门禁、
// 发布次数、审计状态、回执关联、超时和断链取消，不连接真实 MQTT 或裁判系统。
//
// 锁死的契约：
// 1) TimedState 的 Unknown/Fresh/Stale/Lost 四态转换与“断链只标记已有数据”的语义；
// 2) CommandService 在协议校验失败、断链、限频、幂等窗口、未确认关键动作时都不得发布，
//    并且回执/超时/断链取消三种终态要能被审计记录如实反映。
// 失败意味着：可能出现“非法或重复指令被发到裁判系统”，或面板显示的指令状态与真实链路不一致。
#include "io/command_service.hpp"  // 被测命令门禁、审计记录和回执状态机。
#include "state/timed_state.hpp"   // 被测数据时效状态机。
#include <messages.pb.h>          // MapClickCmd、CommonCommand、DartCommand 等 protobuf 类型。

#include <chrono>   // 超时、限频和幂等时间增量。
#include <cstdio>   // 断言及结果输出。
#include <string>   // 标签、topic 和审计详情。
#include <utility>  // std::move 与 pair。
#include <vector>   // 发布记录和审计快照数组。

namespace {

// 失败计数：只统计失败，不中断执行，保证一次运行能看到全部问题。
int g_failures = 0;

// 布尔断言：失败时打印用例说明。
void Check(const bool condition, const char *message) {
    // 条件不成立时输出失败用例并累计。
    if (!condition) {
        std::printf("[FAIL] %s\n", message);  // 输出失败检查点。
        ++g_failures;                         // 累计失败，main 据此返回非 0。
    }
}

// 整数断言：失败信息带实际值与期望值，便于直接定位边界差一错误。
void CheckEq(const long long actual, const long long expected, const char *message) {
    // 数值不等时打印实际与期望并累计。
    if (actual != expected) {
        std::printf("[FAIL] %s（实际 %lld，期望 %lld）\n", message, actual, expected);  // 同时输出两个数值。
        ++g_failures;  // 累计失败。
    }
}

/**
 * @brief 逐条验证时效状态机的转换与边界。
 * @note 时间点全部由用例注入（t0 / t0+timeout），不依赖真实时钟，因此不会出现偶发失败。
 *       重点边界：恰好超时窗口之外判 Stale、MarkLost 不改变 Unknown、重新收到数据能恢复 Fresh、
 *       高频 topic（CustomByteBlock，50Hz）的超时窗口明显短于 1Hz topic。
 */
void TestTimedState() {
    // 引入状态命名空间简化类型引用。
    using namespace RoboGo::state;
    TimedState timed;                              // 空状态表，所有 topic 初始 Unknown。
    const TimedState::TimePoint t0 = TimedState::Clock::now();  // 固定基准时间。

    // 从未更新的 topic 查询应为 Unknown。
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Unknown,
          "timed: 未收到数据应为 Unknown");  // 从未更新的 topic 必须为 Unknown。
    timed.MarkUpdated("GameStatus", DataSource::Referee, t0);  // 记录一次裁判系统更新。
    const auto fresh = timed.Query("GameStatus", t0);           // 在更新时刻查询。
    Check(fresh.validity == DataValidity::Fresh, "timed: 刚更新应为 Fresh");  // 新鲜数据判定。
    CheckEq(static_cast<long long>(fresh.timing.count), 1, "timed: count 应为 1");  // 第一次更新计数为 1。
    CheckEq(static_cast<long long>(fresh.timing.revision), 1, "timed: revision 应为 1");  // 修订号从 1 开始。
    Check(fresh.timing.source == DataSource::Referee, "timed: source 应为 Referee");  // 数据来源必须保留。

    const auto timeout = TimedState::TimeoutFor("GameStatus");  // 查询该低频 topic 的有效窗口。
    Check(timeout.count() > 0, "timed: 1Hz/5Hz topic 超时应非 0");  // 必须配置正超时。
    const auto stale = timed.Query("GameStatus", t0 + timeout + std::chrono::milliseconds(1));  // 超过窗口 1ms。
    Check(stale.validity == DataValidity::Stale, "timed: 超过窗口应为 Stale");  // 窗口外必须变 Stale。

    timed.MarkLost("GameStatus");  // 显式标记链路断开。
    // 显式断链后查询应为 Lost。
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Lost,
          "timed: 显式断链应为 Lost");  // Lost 优先于历史更新时间。
    timed.MarkUpdated("GameStatus", DataSource::Referee, t0 + timeout);  // 在新时刻重新收到数据。
    // 重新收到数据后应恢复 Fresh。
    Check(timed.Query("GameStatus", t0 + timeout).validity == DataValidity::Fresh,
          "timed: 重新收到数据应恢复 Fresh");  // 新数据必须清除 Lost 并恢复 Fresh。

    timed.MarkUpdated("CustomByteBlock", DataSource::Referee, t0);  // 建立 50Hz 高频 topic。
    // 50Hz topic 超过窗口 1ms 应判 Stale。
    Check(timed.Query("CustomByteBlock", t0 + std::chrono::milliseconds(121)).validity ==
                  // 参数续行：陈旧数据标记。
                  DataValidity::Stale,
          "timed: 50Hz topic 超时窗口应较短");  // 121ms 无更新应已超过高频窗口。

    timed.MarkAllLost();  // 模拟整条链路断开。
    Check(timed.LostCount() >= 2, "timed: MarkAllLost 应标记已有数据");  // 两个已存在 topic 都应计入 Lost。
    // MarkAllLost 后 GameStatus 应为 Lost。
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Lost,
          "timed: MarkAllLost 后应为 Lost");  // GameStatus 也必须被显式标记。
    timed.Reset();  // 清空全部时效状态。
    // Reset 后回到 Unknown。
    Check(timed.Query("GameStatus", t0).validity == DataValidity::Unknown,
          "timed: Reset 后应为 Unknown");  // Reset 后回到初始 Unknown。
    CheckEq(static_cast<long long>(timed.LostCount()), 0, "timed: Reset 后 LostCount 为 0");  // Lost 计数同时清零。
}

// MQTT 替身：只记录 publish 调用并暴露可切换的连接状态，
// 让 CommandService 的“是否真的发出去”可以被直接断言，而不需要启动 broker。
struct FakeTransport {
    bool connected = true;  // 用例可随时切换的连接状态。
    std::vector<std::pair<std::string, std::string>> published;  // 按顺序保存 topic/payload。
};

/**
 * @brief 按 9 个场景验证提交门禁与状态机。
 * @note 时钟通过 lambda 注入并由用例手动推进 now，避免 sleep 让测试变慢或不稳定。
 *       断言重点始终是“该拒绝的没有 publish、该发布的恰好 publish 一次”，
 *       以及审计记录的 status/detail 与预期终态一致。
 */
void TestCommandService() {
    // 引入命令服务命名空间。
    using namespace RoboGo::io;
    // 使用服务注入时钟类型。
    using Clock = CommandService::Clock;
    Clock::time_point now = Clock::now();  // 可变的注入时钟当前值。
    FakeTransport transport;               // 默认已连接，发布记录初始为空。
    CommandService service([&now]() { return now; });  // 服务每次取时间都读取测试变量。
    // 绑定连接查询与发布回调到测试替身。
    service.Bind([&transport]() { return transport.connected; },
                 // 参数续行：发送回调 lambda。
                 [&transport](std::string topic, std::string payload) {
                     transport.published.emplace_back(std::move(topic), std::move(payload));  // 移动保存发布记录，不做网络 IO。
                 // 发布回调结束。
                 });

    // 1) 协议校验失败：不能进入发布路径。
    MapClickCmd invalid;                         // 构造非法地图点击。
    invalid.set_robot_id(std::string(8, '\0')); // robot_id 长度错误。
    CommandOptions invalid_options;              // 提交选项。
    invalid_options.label = "MapClickCmd";       // 审计标签与 topic 对应。
    auto result = service.Submit("MapClickCmd", invalid, invalid_options);  // 尝试提交。
    // 断言非法指令被同步拒绝。
    Check(!result.accepted && result.status == CommandStatus::Rejected,
          "command: 非法 MapClickCmd 应拒绝");  // 必须同步拒绝且状态为 Rejected。
    // 断言非法指令不会发布到传输层。
    CheckEq(static_cast<long long>(transport.published.size()), 0,
            "command: 非法指令不应 publish");  // 非法消息一次都不能到达传输层。

    // 2) 断链拒绝。
    transport.connected = false;  // 模拟 MQTT 已断开。
    CommonCommand common;         // 合法普通指令。
    common.set_cmd_type(1);       // 设置命令类型。
    common.set_param(10);         // 设置参数。
    CommandOptions common_options;  // 普通指令选项。
    common_options.label = "CommonCommand";  // 审计标签。
    result = service.Submit("CommonCommand", common, common_options);  // 断链时提交。
    Check(!result.accepted, "command: 断链时应拒绝");  // 未连接不得排队或发布。
    transport.connected = true;  // 恢复连接，供后续场景使用。

    // 3) 合法地图点击 + 3s 限频。
    MapClickCmd map_click;                        // 合法地图点击指令。
    map_click.set_robot_id(std::string(7, '\0')); // 合法 7 字节 id。
    map_click.set_mode(1);                        // 模式字段。
    map_click.set_type(1);                        // 类型字段。
    map_click.set_map_x(1.0f);                    // 地图 x 坐标。
    map_click.set_map_y(2.0f);                    // 地图 y 坐标。
    result = service.Submit("MapClickCmd", map_click, invalid_options);  // 复用标签选项提交。
    // 断言首个合法地图点击进入 Submitted。
    Check(result.accepted && result.status == CommandStatus::Submitted,
          "command: 合法 MapClickCmd 应提交");  // 首次合法请求进入 Submitted。
    // 断言合法指令恰好发布一次。
    CheckEq(static_cast<long long>(transport.published.size()), 1,
            "command: 合法指令应发布一次");  // 恰好发布一次。
    result = service.Submit("MapClickCmd", map_click, invalid_options);  // 立即重复提交相同指令。
    Check(!result.accepted, "command: 3s 内重复地图点击应拒绝");  // 3 秒限频必须拦截。
    now += std::chrono::milliseconds(3001);  // 推进到窗口外 1ms。
    result = service.Submit("MapClickCmd", map_click, invalid_options);  // 再次提交。
    Check(result.accepted, "command: 超过 3s 后地图点击应恢复");  // 超过限频窗口应放行。

    // 4) 普通指令的限频 + 幂等窗口。
    // 注意：这里隔 1s 再提交，是为了先跨过 100ms 限频，单独验证 150ms 幂等窗口的行为。
    now += std::chrono::seconds(1);  // 跨过普通指令 100ms 限频。
    result = service.Submit("CommonCommand", common, common_options);  // 首次提交普通指令。
    Check(result.accepted, "command: 首条 CommonCommand 应提交");  // 首条应接受。
    result = service.Submit("CommonCommand", common, common_options);  // 立即重复相同 payload。
    Check(!result.accepted, "command: 幂等窗口内重复应拒绝");  // 幂等去重必须拦截。
    now += std::chrono::milliseconds(300);  // 超过 150ms 幂等窗口。
    result = service.Submit("CommonCommand", common, common_options);  // 再次提交。
    Check(result.accepted, "command: 超过幂等窗口后应恢复");  // 窗口外允许同一指令再次执行。

    // 5) 关键动作必须显式确认。
    DartCommand dart;              // 飞镖发射类关键指令。
    dart.set_target_id(1);         // 目标 id。
    dart.set_open(true);           // 打开/发射语义字段。
    dart.set_launch_confirm(true); // 消息内确认字段；不等同于 UI 的二次确认选项。
    CommandOptions critical;       // 关键动作提交选项。
    critical.command_class = CommandClass::Critical;  // 标记为 Critical，要求显式确认。
    critical.label = "DartCommand";  // 审计标签。
    result = service.Submit("DartCommand", dart, critical);  // confirmed 仍为默认 false。
    Check(!result.accepted, "command: 未确认的发射应拒绝");  // 未二次确认不得发布。
    critical.confirmed = true;     // 模拟用户完成确认。
    now += std::chrono::seconds(1);  // 跨过同类指令限频。
    result = service.Submit("DartCommand", dart, critical);  // 确认后重新提交。
    Check(result.accepted, "command: 已确认的发射应提交");  // 已确认且窗口允许时接受。

    // 6) 哨兵回执关联。
    SentryCtrlCommand sentry;       // 哨兵控制指令，等待协议回执。
    sentry.set_command_id(9);       // 协议命令 id 为 9。
    CommandOptions sentry_options;  // 哨兵提交选项。
    sentry_options.label = "SentryCtrlCommand";  // 审计标签。
    sentry_options.expects_ack = true;          // 提交后进入待确认状态。
    sentry_options.protocol_command_id = 9;      // 用 9 关联后续回执。
    now += std::chrono::seconds(1);              // 跨过限频窗口。
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);  // 提交 id=9。
    Check(result.accepted, "command: 哨兵指令应提交");  // 合法指令被接受。
    service.Acknowledge("SentryCtrlCommand", 9, true, "ok");  // 模拟收到成功回执。
    bool acked = false;  // 目标审计记录是否为 Acked。
    // 遍历审计快照查找本次提交记录。
    for (const auto &record : service.Snapshot()) {
        if (record.id == result.record_id) acked = record.status == CommandStatus::Acked;  // 按提交记录 id 找到目标并检查终态。
    }
    Check(acked, "command: 哨兵回执应更新为 Acked");  // 回执必须关联到正确记录。

    // 7) 回执超时。
    sentry.set_command_id(10);                 // 改为 id=10，避免与上一条关联。
    sentry_options.protocol_command_id = 10;   // 同步更新回执关联 id。
    now += std::chrono::milliseconds(200);     // 跨过普通发送限频但不等待回执。
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);  // 提交第二条待回执指令。
    Check(result.accepted, "command: 第二条哨兵指令应提交");  // 提交成功。
    now += std::chrono::milliseconds(2000);    // 推进超过回执超时。
    service.Tick();                            // 驱动超时扫描；测试不依赖后台定时器。
    bool timed_out = false;                    // 目标记录是否为 Timeout。
    // 遍历审计快照查找超时的记录。
    for (const auto &record : service.Snapshot()) {
        if (record.id == result.record_id) timed_out = record.status == CommandStatus::Timeout;  // 只检查本次记录。
    }
    Check(timed_out, "command: 回执超时应标为 Timeout");  // 超时终态必须准确。

    // 8) 断链时所有待回执指令立即取消（标 Failed），重连后不会补发。
    sentry.set_command_id(11);                 // 第三条指令 id=11。
    sentry_options.protocol_command_id = 11;   // 同步关联 id。
    now += std::chrono::seconds(1);            // 跨过发送限频。
    result = service.Submit("SentryCtrlCommand", sentry, sentry_options);  // 提交后保持待回执。
    Check(result.accepted, "command: 断链前哨兵指令应提交");  // 确认提交成功。
    transport.connected = false;               // 模拟链路断开。
    service.Tick();                            // 驱动断链取消扫描。
    bool aborted = false;                      // 是否以“链路断开”原因 Failed。
    // 遍历审计快照查找断链取消的记录。
    for (const auto &record : service.Snapshot()) {
        // 命中本次提交的记录 id。
        if (record.id == result.record_id) {
            // 终态应为 Failed 且详情包含断链说明。
            aborted = record.status == CommandStatus::Failed &&
                      record.detail.find("链路断开") != std::string::npos;  // 状态和详情都必须说明断链。
        }
    }
    Check(aborted, "command: 断链后待回执指令应标为 Failed 并注明链路断开");  // 不得继续等待或重连后补发。
    transport.connected = true;  // 恢复连接，避免影响最后一个 Unbind 场景。

    // 9) Unbind 后拒绝且不发布。
    const auto before = transport.published.size();  // 记录解绑前发布总数。
    service.Unbind();                                // 断开服务与传输层的绑定。
    result = service.Submit("CommonCommand", common, common_options);  // 解绑后再次提交。
    Check(!result.accepted, "command: Unbind 后应拒绝");  // 没有传输出口时必须拒绝。
    // 断言解绑后发布次数保持不变。
    CheckEq(static_cast<long long>(transport.published.size()),
            static_cast<long long>(before), "command: Unbind 后不应 publish");  // 发布次数不得增加。
}

}  // namespace

/**
 * @brief 依次跑 TimedState 与 CommandService 两组用例。
 * @return 0 表示无失败，1 表示至少一条失败。
 */
int main() {
    TestTimedState();      // 先验证数据时效状态机。
    TestCommandService();  // 再验证命令门禁与审计终态。
    // 全部用例通过时打印 PASS。
    if (g_failures == 0) {
        std::printf("[PASS] p0_features TimedState + CommandService\n");  // 全部通过时输出明确 PASS。
        // 返回 0 表示通过。
        return 0;
    }
    std::printf("[FAIL] p0_features failures=%d\n", g_failures);  // 有失败时输出数量。
    return 1;  // CTest 据此判定失败。
}
