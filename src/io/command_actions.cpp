// command_actions.cpp：CommandActions 的真实 MQTT 实现。
//
// 上游：面板按钮只表达“要做什么”；下游：统一转给 command_sender / CommandService，
// 校验与限频仍在那边完成。只供 UI 主线程使用，未 Bind 时全部普通动作静默 no-op。
// 本文件不新增协议字段、不改变指令编号，也不取得 MqttClient 的所有权。

// 本文件实现的动作门面接口。
#include "io/command_actions.hpp"

// 各类指令的构造、统一发布与能量机关发送入口。
#include "io/command_sender.hpp"
// 地图标记直发现有全局入口。
#include "keyboard_mouse_state_manager.hpp"
// SPDLOG_*：记录动作提交过程中的诊断信息。
#include "logging/logging.hpp"

// IO 层命名空间。
namespace RoboGo::io {

// 匿名命名空间：仅当前翻译单元可见的进程级对象。
namespace {
// UI 线程使用；Bind/Unbind 与主循环同线程，因此无需额外加锁。
CommandActions g_default_actions;
// 能量机关 100ms 限频器的进程级状态：面板重建不应影响“距上次成功发送多久”这一事实。
RuneActivateRateLimiter g_rune_limiter;
}  // namespace

/**
 * @brief 默认动作门面：进程内唯一实例，Application 启动时 Bind、退出时 Unbind。
 * @return 默认实例引用。
 * @note 仅 UI 线程访问；函数内静态对象的初始化由 C++ 运行期保证线程安全。
 */
CommandActions &CommandActions::Default() {
    // 返回匿名命名空间中的唯一实例。
    return g_default_actions;
}

/**
 * @brief 绑定真实 MQTT 客户端。
 * @param client 客户端指针；传 nullptr 等价于 Unbind，进入安全空实现。
 * @note 不取得所有权，client 生命周期必须覆盖绑定期间。
 */
void CommandActions::Bind(MqttClient *client) {
    // 保存非拥有指针；不在此检查连接状态，连接状态由发送时实时查询。
    client_ = client;
}

/**
 * @brief 解绑客户端。
 * @note 解绑后所有普通动作退化为 no-op，避免退出过程里向已销毁客户端发指令。
 */
void CommandActions::Unbind() {
    // 置空即可；历史限频状态与审计记录不在此清理。
    client_ = nullptr;
}

/**
 * @brief 查询动作门面是否已绑定。
 * @return true 表示 client_ 非空；不代表已经连接或可以发送。
 */
bool CommandActions::IsBound() const {
    // 指针非空是动作可尝试提交的最低条件。
    return client_ != nullptr;
}

/**
 * @brief 提交装配指令。
 * @param difficulty 难度参数。
 * @param operation 装配操作类型。
 * @note 未 Bind 时直接返回；参数合法性与关键操作确认由 command_sender / CommandService 检查。
 */
void CommandActions::Assembly(const uint32_t difficulty, const uint32_t operation) const {
    // 退出阶段或测试预览未绑定时，安全忽略动作。
    if (client_ == nullptr) return;
    // 构造并提交 AssemblyCommand；返回值由下层记录，本接口保持 void。
    SendAssemblyCommand(*client_, difficulty, operation);
}

/**
 * @brief 提交通用赛事指令。
 * @param cmd_type 指令类型编号。
 * @param param 指令附带参数。
 */
void CommandActions::Common(const uint32_t cmd_type, const uint32_t param) const {
    // 未绑定则不构造、不发布。
    if (client_ == nullptr) return;
    // 转交通用指令发送器，具体语义与校验由协议层决定。
    SendCommonCommand(*client_, cmd_type, param);
}

/**
 * @brief 提交飞镖指令。
 * @param target_id 目标编号。
 * @param open 闸门/开关意图。
 * @param launch_confirm 发射是否已经过 UI 二次确认；本层不再重复询问。
 */
void CommandActions::Dart(const uint32_t target_id, const bool open, const bool launch_confirm) const {
    // 未绑定则忽略，避免解引用空指针。
    if (client_ == nullptr) return;
    // 转交飞镖发送器；launch_confirm 同时用于 Critical 指令门禁。
    SendDartCommand(*client_, target_id, open, launch_confirm);
}

/**
 * @brief 提交哨兵控制指令。
 * @param command_id 哨兵命令编号。
 * @note 回执按同一 command_id 关联，由 CommandService 负责匹配。
 */
void CommandActions::Sentry(const uint32_t command_id) const {
    // 未绑定则直接返回。
    if (client_ == nullptr) return;
    // 发送哨兵指令；是否等待回执由 command_sender 设置。
    SendSentryCtrlCommand(*client_, command_id);
}

/**
 * @brief 提交性能体系选择指令。
 * @param command 已由选择面板填好的协议消息。
 */
void CommandActions::Performance(const RobotPerformanceSelectionCommand &command) const {
    // 未绑定则不提交。
    if (client_ == nullptr) return;
    // 原样转交消息，不在门面层修改任何选项字段。
    SendRobotPerformanceSelectionCommand(*client_, command);
}

/**
 * @brief 立即发送一次地图标记（指挥台点地图时用）。
 * @param map_x 地图 X 坐标。
 * @param map_y 地图 Y 坐标。
 * @param include_sentry 是否包含哨兵。
 * @note 走 send_map_marker_now：不要求先进入标记模式；3s 限频与协议校验仍由 CommandService 执行。
 */
void CommandActions::MapMarker(const float map_x, const float map_y, const bool include_sentry) const {
    // 未绑定则忽略地图点击。
    if (client_ == nullptr) return;
    // 调用直发入口；该入口不检查“地图标记模式”开关。
    send_map_marker_now(*client_, map_x, map_y, include_sentry);
}

/**
 * @brief 查询能量机关链路是否就绪。
 * @return true 表示已绑定且 MQTT 已连接；其他状态均返回 false。
 * @note 仅“已连接”算就绪，仅完成订阅中的中间状态不算。
 */
bool CommandActions::RuneLinkReady() const {
    // 短路求值：未绑定后花园不会解引用 client_。
    // 已绑定后再查询真实连接状态；连接状态不采用缓存，避免断线后仍显示可发送。
    return client_ != nullptr &&
           // 条件续行：判断符文激活发送链路是否就绪。
           IsRuneActivateLinkReady(client_->get_connection_state());
}

/**
 * @brief 查询能量机关冷却剩余毫秒。
 * @return 剩余毫秒；0 表示现在可以发送（未绑定也返回 0，可发性请看 RuneLinkReady）。
 */
long long CommandActions::RuneCooldownMs() const {
    // 用当前单调时钟查询进程级限频器，不修改上次成功发送时间。
    const auto remaining = g_rune_limiter.Remaining(RuneActivateRateLimiter::Clock::now());
    // chrono::milliseconds::rep 转 long long，供 UI 文本直接使用。
    return remaining.count();
}

/**
 * @brief 触发一次能量机关激活。
 * @return Queued 表示已交给发布出口；其余为未连接、100ms 限频内、校验或发布失败。
 * @note 只有 Queued 才消耗限频配额，失败尝试可在同一时刻立即重试。
 */
RuneActionResult CommandActions::ActivateRune() const {
    // 未绑定无法发送，映射为未连接，避免空指针解引用。
    if (client_ == nullptr) return RuneActionResult::NotConnected;
    // 调用唯一发送入口；限频器与默认 CommandService 均在其内部处理。
    switch (SendRuneActivateCommand(*client_, g_rune_limiter)) {
        // 已成功提交，向 UI 反馈排队/已发布语义。
        case RuneActivateSendResult::Queued:
            // 发送出口已接受指令，向 UI 返回排队成功。
            return RuneActionResult::Queued;
        // MQTT 未连接或订阅未就绪。
        case RuneActivateSendResult::NotConnected:
            // 把底层连接失败映射为面板可识别的未连接结果。
            return RuneActionResult::NotConnected;
        // 仍处于 100ms 冷却窗口。
        case RuneActivateSendResult::RateLimited:
            // 通知 UI 继续显示冷却，不重复提交。
            return RuneActionResult::RateLimited;
        // 校验、序列化或发布提交失败。
        case RuneActivateSendResult::PublishFailed:
            // 通知面板本次提交失败，限频配额未被消耗。
            return RuneActionResult::PublishFailed;
    }
    // 枚举已穷举；保留兜底返回，避免新增发送结果时静默返回未定义值。
    return RuneActionResult::PublishFailed;
}

}  // namespace RoboGo::io
