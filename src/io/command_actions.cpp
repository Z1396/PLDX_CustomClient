// command_actions.cpp：CommandActions 的真实 MQTT 实现。
//
// 上游：面板按钮只表达“要做什么”；下游：统一转给 command_sender / CommandService，
// 校验与限频仍在那边完成。只供 UI 主线程使用，未 Bind 时全部方法静默 no-op。
#include "io/command_actions.hpp"

#include "io/command_sender.hpp"
#include "keyboard_mouse_state_manager.hpp"
#include "logging/logging.hpp"

namespace RoboGo::io {

namespace {
// UI 线程使用；Bind/Unbind 与主循环同线程
CommandActions g_default_actions;
// 能量机关 100ms 限频器的进程级状态：面板重建不应影响“距上次成功发送多久”这一事实。
RuneActivateRateLimiter g_rune_limiter;
}  // namespace

/**
 * @brief 默认动作门面：进程内唯一实例，Application 启动时 Bind、退出时 Unbind（仅 UI 线程访问）。
 */
CommandActions &CommandActions::Default() {
    return g_default_actions;
}

/**
 * @brief 绑定真实 MQTT 客户端。
 * @param client 客户端指针；传 nullptr 等价于 Unbind，进入安全空实现。
 * @note 不取得所有权，client 生命周期必须覆盖绑定期间。
 */
void CommandActions::Bind(MqttClient *client) {
    client_ = client;
}

// 解绑后所有动作退化为 no-op，避免退出过程里对已销毁的客户端发指令。
void CommandActions::Unbind() {
    client_ = nullptr;
}

// 供面板置灰按钮：未绑定时所有动作都不会真正发送。
bool CommandActions::IsBound() const {
    return client_ != nullptr;
}

// 装配指令（难度 / 操作类型）；未 Bind 时静默忽略，参数合法性由 command_sender 校验。
void CommandActions::Assembly(const uint32_t difficulty, const uint32_t operation) const {
    if (client_ == nullptr) return;
    SendAssemblyCommand(*client_, difficulty, operation);
}

// 通用指令（指令编号 / 参数）；未 Bind 时静默忽略。
void CommandActions::Common(const uint32_t cmd_type, const uint32_t param) const {
    if (client_ == nullptr) return;
    SendCommonCommand(*client_, cmd_type, param);
}

// 飞镖指令；launch_confirm 由 UI 二次确认得到，本层不再重复询问。
void CommandActions::Dart(const uint32_t target_id, const bool open, const bool launch_confirm) const {
    if (client_ == nullptr) return;
    SendDartCommand(*client_, target_id, open, launch_confirm);
}

// 哨兵控制指令；回执按同一 command_id 关联，由 CommandService 负责匹配。
void CommandActions::Sentry(const uint32_t command_id) const {
    if (client_ == nullptr) return;
    SendSentryCtrlCommand(*client_, command_id);
}

// 性能体系选择指令；命令内容由选择面板构造后传入。
void CommandActions::Performance(const RobotPerformanceSelectionCommand &command) const {
    if (client_ == nullptr) return;
    SendRobotPerformanceSelectionCommand(*client_, command);
}

/**
 * @brief 立即发送一次地图标记（指挥台点地图时用）。
 * @param map_x / @param map_y 地图归一化坐标；@param include_sentry 是否包含哨兵。
 * @note 走 send_map_marker_now：不要求先进入标记模式；3s 限频与协议校验仍由 CommandService 执行。
 */
void CommandActions::MapMarker(const float map_x, const float map_y, const bool include_sentry) const {
    if (client_ == nullptr) return;
    send_map_marker_now(*client_, map_x, map_y, include_sentry);
}

// 能量机关按钮可用性：必须已绑定且 MQTT 处于 Connected（仅订阅中就绪不算）。
bool CommandActions::RuneLinkReady() const {
    return client_ != nullptr &&
           IsRuneActivateLinkReady(client_->get_connection_state());
}

/**
 * @brief 查询能量机关冷却剩余毫秒。
 * @return 剩余毫秒；0 表示现在可以发送（未绑定也返回 0，可发性请看 RuneLinkReady）。
 */
long long CommandActions::RuneCooldownMs() const {
    const auto remaining = g_rune_limiter.Remaining(RuneActivateRateLimiter::Clock::now());
    return remaining.count();
}

/**
 * @brief 触发一次能量机关激活。
 * @return Queued 表示已交给发布出口；其余为未连接、100ms 限频内、校验或发布失败。
 * @note 只有 Queued 才消耗限频配额，失败尝试可在同一时刻立即重试。
 */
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
    // 枚举已穷举；保留兜底返回，避免新增发送结果时静默返回未定义值。
    return RuneActionResult::PublishFailed;
}

}  // namespace RoboGo::io
