/**
 * @file command_actions.hpp
 * @brief 面板可调用的赛事动作门面。
 *
 * 职责：
 * - 让 UI 只表达“执行什么动作”，不直接拼装各 topic 的 protobuf；
 * - 将动作统一转交 command_sender / CommandService，复用校验、限频、审计与回执逻辑；
 * - 在未绑定 MqttClient 时提供安全空实现，供测试、预览和退出阶段使用。
 *
 * 线程模型与不变量：
 * - 按约定仅由 UI 主线程调用；Bind/Unbind 也必须与这些调用同线程；
 * - client_ 是不拥有所有权的裸指针，绑定期间其生命周期必须长于本门面的使用；
 * - 本类不缓存连接状态，按钮可用性等实时状态通过 MqttClient 当场查询。
 */
#pragma once

// std::uint32_t：指令编号、目标编号、难度等协议字段的本机参数类型。
#include <cstdint>

// 性能体系选择指令的 protobuf 类型。
#include <messages.pb.h>

// MQTT 客户端类型；本类只保存其非拥有指针。
#include "io/mqtt_client.hpp"

namespace RoboGo::io {

/**
 * @brief 能量机关激活动作在 UI 层的结果分类。
 * @note 与 RuneActivateSendResult 基本对应，但隐藏底层发送器类型，便于面板直接 switch。
 */
enum class RuneActionResult {
    Queued,        ///< 已通过发布出口提交；不代表裁判系统已执行或回执成功。
    NotConnected,  ///< 未绑定客户端，或 MQTT 尚未处于 Connected。
    RateLimited,   ///< 距上次成功提交不足能量机关的 100ms 最小间隔。
    PublishFailed, ///< 协议校验、序列化、指令服务预检或异步发布提交失败。
};

/**
 * @brief UI 动作门面：装配、通用指令、飞镖、哨兵、性能选择、地图标记与能量机关。
 *
 * 不变量：
 * - 所有动作都走既有 command_sender / CommandService，不另设协议绕过路径；
 * - client_==nullptr 时，除查询类接口返回安全值外，动作调用直接返回；
 * - 本类不是线程安全容器，不应从 IO 线程并发调用 Bind/Unbind 或动作方法。
 */
class CommandActions {
    // 公开接口区：供 UI 主线程执行动作和查询链路/冷却状态。
public:
    /**
     * @brief 获取进程内默认动作门面。
     * @return 函数内静态单例；首次调用时构造，初始未绑定。
     * @note 仅 UI 线程访问；Application 启动时 Bind，退出时 Unbind。
     */
    static CommandActions &Default();

    /**
     * @brief 绑定真实 MQTT 客户端。
     * @param client 客户端指针；nullptr 等价于 Unbind。
     * @note 不取得所有权；调用方必须保证客户端在解绑前保持存活。
     */
    void Bind(MqttClient *client);

    /**
     * @brief 解除绑定；此后普通动作静默忽略，能量机关返回 NotConnected。
     * @note 用于退出阶段防止向已销毁客户端继续提交动作。
     */
    void Unbind();

    /**
     * @brief 查询当前是否绑定了非空客户端指针。
     * @return true 表示已绑定；不代表 MQTT 当前已连接或订阅完成。
     */
    [[nodiscard]] bool IsBound() const;

    /**
     * @brief 提交装配指令。
     * @param difficulty 协议难度值，合法性由统一校验器检查。
     * @param operation 操作类型；具体取值语义由协议与 command_sender 注释说明。
     */
    void Assembly(uint32_t difficulty, uint32_t operation) const;

    /**
     * @brief 提交通用赛事指令。
     * @param cmd_type 通用指令类型编号。
     * @param param 指令附带参数，默认 0；含义随 cmd_type 变化，本层不解释。
     */
    void Common(uint32_t cmd_type, uint32_t param = 0) const;

    /**
     * @brief 提交飞镖控制/发射指令。
     * @param target_id 目标编号。
     * @param open 闸门或开关意图，具体字段语义按 DartCommand 协议。
     * @param launch_confirm 是否已完成 UI 发射二次确认；同时作为关键动作门禁依据。
     */
    void Dart(uint32_t target_id, bool open, bool launch_confirm) const;

    /**
     * @brief 提交哨兵控制指令。
     * @param command_id 哨兵指令编号；若等待回执，也用它与回执匹配。
     */
    void Sentry(uint32_t command_id) const;

    /**
     * @brief 提交机器人性能体系选择指令。
     * @param command 面板已经填好的性能选择消息；本层不修改其字段。
     */
    void Performance(const RobotPerformanceSelectionCommand &command) const;

    /**
     * @brief 立即发送一次地图标记，不要求先进入地图标记模式。
     * @param map_x 地图 X 坐标，字段单位与归一化范围由上层地图和校验器约定。
     * @param map_y 地图 Y 坐标。
     * @param include_sentry 群发范围是否包含哨兵。
     */
    void MapMarker(float map_x, float map_y, bool include_sentry) const;

    /**
     * @brief 查询能量机关激活链路是否可提交。
     * @return true 仅当已绑定且 MQTT 状态为 Connected；限频状态需另查 RuneCooldownMs。
     */
    [[nodiscard]] bool RuneLinkReady() const;

    /**
     * @brief 查询能量机关距离下次允许提交的剩余冷却时间。
     * @return 剩余毫秒，向上取整；0 表示限频窗口已结束。未绑定不影响该计时查询。
     */
    [[nodiscard]] long long RuneCooldownMs() const;

    /**
     * @brief 提交一次能量机关激活。
     * @return 动作结果；只有 Queued 表示已成功交给发布出口。
     * @note 只有成功提交才消耗限频配额；校验、连接或发布失败不占用下一次机会。
     */
    RuneActionResult ActivateRune() const;

    // 私有状态区：只保存非拥有客户端指针，不缓存连接状态。
private:
    /// 不拥有所有权的 MQTT 客户端；nullptr 表示未绑定，仅 UI 线程读写。
    MqttClient *client_ = nullptr;
};

}  // namespace RoboGo::io
