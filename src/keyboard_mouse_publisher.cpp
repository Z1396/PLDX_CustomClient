// keyboard_mouse_publisher.cpp：按固定周期向裁判系统上报 KeyboardMouseControl，并处理地图标记下发。
//
// 从 keyboard_mouse_state_manager.cpp 拆出：渲染循环只把按键状态与鼠标增量写进原子变量，
// 由本文件的独立线程按固定周期取走并发送，上报频率与画面刷新率解耦。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include <messages.pb.h>
// [/pch-split]
#include "keyboard_mouse_state_manager.hpp"
// 跨 TU 共享的原子状态与常量
#include "keyboard_mouse_state_internal.hpp"
// 统一校验/发布出口，禁止绕过协议约束
#include "io/command_sender.hpp"
// CustomControl 快照发布（与键鼠共用同一 71Hz 节拍）
#include "app/custom_control_publisher.hpp"

namespace keyboard_mouse_detail = RoboGo::keyboard_mouse_detail;

// 引入共享状态命名空间，简化对 g_state 的访问。
using namespace keyboard_mouse_detail;

/**
 * @brief 在地图标记模式下，向裁判系统发送一次地图点击标记指令(MapClickCmd)。
 * @note 思路：校验标记模式 -> 填充 Protobuf 字段 -> 序列化并发布；发送后保持标记模式，由操作手手动退出。
 */
static void PublishMapClick(RoboGo::io::MqttClient &mqtt_client, float map_x, float map_y, bool include_sentry) {
    // 构造地图点击指令 Protobuf 消息
    MapClickCmd map_click_cmd;
    // 协议 2.2.18：1=除哨兵，2=包含哨兵
    map_click_cmd.set_is_send_all(include_sentry ? 2 : 1);
    // robot_id 固定 7 字节。只有 is_send_all=0（指定客户端）时才需要逐字节填目标 ID
    // （红方填 1/7、蓝方填 101/107，后续补 0）；这里是群发（1/2），范围已由 is_send_all 决定，
    // 按协议保持 7 字节全 0 即可。
    // 固定 7 字节占位（群发时协议允许全 0）
    std::string robot_id(7, 0x00);
    // 写入 robot_id 字段
    map_click_cmd.set_robot_id(robot_id);
    // 设置标记类型(1=攻击)
    map_click_cmd.set_mode(1);
    // 敌方 ID(0 表示不适用)
    map_click_cmd.set_enemy_id(0);
    // ASCII 字段(0 表示不适用)
    map_click_cmd.set_ascii(0);
    // 标记模式(1=地图)
    map_click_cmd.set_type(1);
    // 设置地图 X 坐标
    map_click_cmd.set_map_x(map_x);
    // 设置地图 Y 坐标
    map_click_cmd.set_map_y(map_y);

    // 走统一指令服务：3s 限频、协议校验与审计都由 CommandService 负责。
    if (!RoboGo::io::SendMapClickCommand(mqtt_client, map_click_cmd)) {
        // 常见原因是 3s 限频或断链；F3 指令审计可见具体 Rejected 记录。
        SPDLOG_DEBUG("地图标记未发布 map_x={} map_y={}", map_x, map_y);
    }
}

/**
 * @brief 标记模式下发送一次地图标记（保留"必须先进入标记模式"的原有约束）。
 */
// mqtt_client 用于发布消息
void send_map_marker(RoboGo::io::MqttClient &mqtt_client, float map_x, float map_y) {
    // 模式校验：只有处于标记模式才允许发送
    if (!g_state.marker_mode_enabled) {
        // 记录告警，便于发现异常调用
        SPDLOG_WARN("忽略地图标记请求，因为当前不在标记模式");
        // 非标记模式直接忽略，避免误发
        return;
    }

    // 复用公共下发实现
    PublishMapClick(mqtt_client, map_x, map_y, g_state.marker_mode_include_sentry);

    // 注意：这里**不再**自动退出标记模式。
    // 早先的写法是"发完立刻 exit"，操作手看到的是"点一下模式就没了、地图上什么都没留下"，
    // 会误以为点击没生效。现在保持模式直到操作手在面板里手动退出，方便连续打几个点
    // （进攻/防御/警戒），同时由小地图画出标记点做可视化确认。
}

/**
 * @brief 指挥台点地图时直接下发标记，不要求先切标记模式。
 */
void send_map_marker_now(RoboGo::io::MqttClient &mqtt_client, float map_x, float map_y, bool include_sentry) {
    // 直接走公共下发实现
    PublishMapClick(mqtt_client, map_x, map_y, include_sentry);
}

/**
 * @brief 把采样到的键鼠状态打包成一条 KeyboardMouseControl 并发布（只有上报线程调用）。
 * @note 思路：一次性取走累计位移（exchange 归零），按键位掩码直接读；不在比赛模式时清空累计值，避免下次进入比赛模式时把这一段位移一次性甩给机器人。
 */
static void PublishKeyboardMouseOnce() {
    // 线程已启动但客户端还没绑定（理论上不会发生）
    if (g_state.publisher_client == nullptr) {
        // 直接返回
        return;
    }

    // 读取比赛模式开关，决定本周期是否上报以及断链时是否告警。
    const bool in_game_mode = g_state.game_mode_enabled.load(std::memory_order_acquire);

    // 断链失效安全：不再发送，并清零按键状态；重连后不会把断链前的“按住”状态带回去。
    if (g_state.publisher_client->get_connection_state() != RoboGo::io::MqttClient::ConnectionState::Connected) {
        // 断链时立即清零待发送按键/位移，避免恢复后残留。
        release_all_inputs();
        // 比赛中的断链直接判定控制失效；赛前断链不告警。只在状态翻转时记一条，避免 71Hz 刷屏。
        if (in_game_mode && !g_state.control_watchdog_expired.exchange(true, std::memory_order_acq_rel)) {
            // 仅在首次进入控制失效时打一条错误日志，避免 71Hz 刷屏。
            SPDLOG_ERROR("控制看门狗触发：MQTT 断链，已释放按键并停止上报");
        // 赛前断链不算控制失效，直接清除旧告警标志。
        } else if (!in_game_mode) {
            // 清除失效标志，回到正常未告警状态。
            g_state.control_watchdog_expired.store(false, std::memory_order_release);
        }
        // 断链期间不发送并结束本周期。
        return;
    }

    // 非比赛模式
    if (!in_game_mode) {
        // 清空 X/Y/Z/滚轮/按键，避免残留
        release_all_inputs();
        // 赛前不告警
        g_state.control_watchdog_expired.store(false, std::memory_order_release);
        // 不上报
        return;
    }

    // 取走本周期累计位移：exchange 保证"取走"与 UI 线程的 fetch_add 不丢不重。
    // 单包位移限幅：正常 14ms 内人手最多挪几个像素到几十像素，500 已经非常宽松。
    // 限幅的意义是兜住"极端卡顿/休眠唤醒/采样线程被挂起"这类情况：
    // 没有限幅时，攒下的几千位移会一次性发给机器人，云台会猛地甩到一边（现场很难解释）。
    // 单包最大位移（像素）
    constexpr float kMaxMouseDeltaPerPacket = 500.0f;
    // 从定点累加量还原成浮点像素，再做单包限幅；定点保留了 <1 像素的微调余量，不会像原来那样被截断。
    const float scale = static_cast<float>(kMouseDeltaFixedScale);
    // 取走并清零 X 方向累计位移，再还原为像素。
    const float raw_mouse_x = static_cast<float>(g_state.pending_mouse_x.exchange(0, std::memory_order_acq_rel)) / scale;
    // 取走并清零 Y 方向累计位移，再还原为像素。
    const float raw_mouse_y = static_cast<float>(g_state.pending_mouse_y.exchange(0, std::memory_order_acq_rel)) / scale;
    // 限幅后的 X
    const int32_t mouse_x = static_cast<int32_t>(std::clamp(raw_mouse_x, -kMaxMouseDeltaPerPacket, kMaxMouseDeltaPerPacket));
    // 限幅后的 Y
    const int32_t mouse_y = static_cast<int32_t>(std::clamp(raw_mouse_y, -kMaxMouseDeltaPerPacket, kMaxMouseDeltaPerPacket));
    // 滚轮位移
    const int32_t mouse_z = g_state.pending_mouse_z.exchange(0, std::memory_order_acq_rel);
    // 键盘位掩码
    const uint32_t keyboard_value = g_state.pending_keyboard_value.load(std::memory_order_relaxed);
    // 鼠标按键掩码
    const uint32_t buttons = g_state.pending_buttons.load(std::memory_order_relaxed);

    // 构造键鼠控制 Protobuf 消息
    KeyboardMouseControl keyboard_mouse_control;
    // 设置 X 方向累计位移(已乘灵敏度)
    keyboard_mouse_control.set_mouse_x(mouse_x);
    // Y 轴取反以匹配裁判系统坐标系
    keyboard_mouse_control.set_mouse_y(-mouse_y);
    // 设置滚轮位移
    keyboard_mouse_control.set_mouse_z(mouse_z);
    // 左键按下状态
    keyboard_mouse_control.set_left_button_down((buttons & kButtonLeft) != 0);
    // 右键按下状态
    keyboard_mouse_control.set_right_button_down((buttons & kButtonRight) != 0);
    // 中键按下状态
    keyboard_mouse_control.set_mid_button_down((buttons & kButtonMid) != 0);
    // 打包后的 32 位键盘值
    keyboard_mouse_control.set_keyboard_value(keyboard_value);

    // 走统一发布出口：71Hz 高频路径不逐包打 INFO。
    const bool published = RoboGo::io::PublishCommand(
            *g_state.publisher_client, "KeyboardMouseControl", keyboard_mouse_control, false);
    // 记录本次发布时刻，用于刷新或判断控制看门狗。
    const int64_t now_ns = NowSteadyNs();
    // 发布成功：刷新最近成功时刻并清除失效告警。
    if (published) {
        // 更新最近一次成功发布时间戳。
        g_state.last_control_ok_ns.store(now_ns, std::memory_order_relaxed);
        // 若此前处于失效状态，则清除并准备打恢复日志。
        if (g_state.control_watchdog_expired.exchange(false, std::memory_order_acq_rel)) {
            // 只在从失效恢复为正常的那一次记录恢复日志。
            SPDLOG_INFO("控制链路已恢复：KeyboardMouseControl 重新发布成功");
        }
        // 发布成功直接结束本周期。
        return;
    }

    // 发布失败不逐包打日志：71Hz 下会瞬间刷屏。只记“首次进入失效”那一次，
    // 300ms 窗口内的偶发失败由看门狗统一裁决。
    const int64_t last_ok_ns = g_state.last_control_ok_ns.load(std::memory_order_relaxed);
    // 计算距上次成功发布的时长；从未成功则视为已超时。
    const int64_t age_ns = last_ok_ns > 0 ? now_ns - last_ok_ns : kControlWatchdogTimeoutNs + 1;
    // 超过 300ms 未成功发布判定控制失效。
    if (age_ns > kControlWatchdogTimeoutNs) {
        // 仅在首次失效时置位并告警，避免重复刷屏。
        if (!g_state.control_watchdog_expired.exchange(true, std::memory_order_acq_rel)) {
            // 输出控制失效告警日志。
            SPDLOG_ERROR("控制看门狗触发：{} ms 内无成功上报，已释放按键", age_ns / 1'000'000);
        }
        // 不再把可能“按住”的状态继续发给机器人
        release_all_inputs();
    }
}

/**
 * @brief 键鼠上报线程主循环：按固定周期取走采样值并发送，与渲染帧率完全解耦。
 */
static void KeyboardMousePublishLoop() {
    // 单调时钟：不受系统时间调整影响
    using clock = std::chrono::steady_clock;
    // 下一次唤醒时刻（绝对时间，避免累计漂移）
    auto next_wake = clock::now();

    // 直到 stop 请求
    while (g_state.publisher_running.load(std::memory_order_acquire)) {
        // 推进到下一个周期
        next_wake += kPublishPeriod;
        // 睡到目标时刻（已把系统定时器精度调到 1ms）
        std::this_thread::sleep_until(next_wake);
        // 实际唤醒时刻
        const auto now = clock::now();
        // 落后超过一个周期（系统卡顿/休眠唤醒）
        if (now - next_wake > kPublishPeriod) {
            // 重新对齐，避免"补发风暴"把链路打爆
            next_wake = now;
        }  // 结束落后重对齐判断
        // 打包并发送一帧
        PublishKeyboardMouseOnce();
        // 同一节拍顺带下发 CustomControl（协议上限 75Hz，本线程 ~71Hz）；
        // 载荷由主线程每帧刷新，尚未就绪时内部直接跳过。
        PublishCustomControlFrame(*g_state.publisher_client);
    }  // 结束主循环
}

// 鼠标位移由 Linux 平台后端/ImGui 捕获后调用 accumulate_relative_mouse_delta 累加。

/**
 * @brief 启动键鼠上报线程（进程内只启动一次）。参数 mqtt_client：发布用的客户端，调用方必须保证其生命周期长于本线程（application 里先 stop 再停 MQTT）
 *        。
 */
void start_keyboard_mouse_publisher(RoboGo::io::MqttClient &mqtt_client) {
    // 已启动则不重复创建
    if (g_state.publisher_running.exchange(true, std::memory_order_acq_rel)) {
        // 直接返回
        return;
    }
    // 绑定客户端（线程退出前不会被清空）
    g_state.publisher_client = &mqtt_client;
    // 鼠标位移由平台后端（Linux: ImGui MouseDelta）直接累加到原子量，
    // 这里只需要一个按固定周期打包发布的上报线程，不再另起光标采样线程。
    // 启动上报线程
    g_state.publisher_thread = std::thread(KeyboardMousePublishLoop);
    // 记录实际配置，便于现场核对频率
    SPDLOG_INFO("键鼠上报线程已启动 period_ms={} expected_hz={}",
                // 周期毫秒
                kPublishPeriod.count(),
                // 预期频率（71Hz，低于协议 75Hz 上限）
                1000 / kPublishPeriod.count());
}  // start_keyboard_mouse_publisher 结束

/**
 * @brief 停止键鼠上报线程并回收（幂等）。
 */
void stop_keyboard_mouse_publisher() {
    // 未启动或已停止
    if (!g_state.publisher_running.exchange(false, std::memory_order_acq_rel)) {
        // 直接返回
        return;
    }
    // 线程可连接才需要 join
    if (g_state.publisher_thread.joinable()) {
        // 最多等一个上报周期（14ms）
        g_state.publisher_thread.join();
    }
    // 解绑客户端，防止悬空指针被误用
    g_state.publisher_client = nullptr;
    // 记录线程生命周期
    SPDLOG_INFO("键鼠上报线程已退出");
}  // stop_keyboard_mouse_publisher 结束
