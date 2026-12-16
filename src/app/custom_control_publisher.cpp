// custom_control_publisher.cpp：CustomControl 敌方血量透传包的映射、节流发送与业务变化日志。
// 上游：主线程 State 中的 RobotStaticStatus/GlobalUnitStatus，以及发布时机；下游：MqttClient 的 CustomControl topic。
// 线程模型：仅由应用主循环/主线程调用，函数内静态计数器、上次载荷与日志计数无需加锁。
// 协议不变量：包格式必须与电控约定一致；血量按双方数组对半切分并钳位到 uint16，计数器回绕用于判断新鲜度。
// 待确认：文件头所述“5 个 uint16 小端血量槽 + 2 字节保留 + 1 字节调试计数”与实际 payload 布局的对应细节需作者确认。
// 自定义控制包（CustomControl）下发实现。
// 这 13 字节是客户端与机器人电控之间的私有约定：5 个 uint16 小端血量槽 + 2 字节保留 + 1 字节调试计数。
// 任何格式改动都必须与电控同步，否则机器人端会读错位。
//
// 线程模型：主线程每帧把最新敌情打包进快照（RefreshCustomControlPayload），
// 键鼠上报线程按 ~71Hz（协议上限 75Hz）取走快照并发布（PublishCustomControlFrame），
// 下行频率因此不再被 60Hz 渲染节拍限制。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "app/custom_control_publisher.hpp"
// BuildCustomControlPayload / 槽位与偏移常量
#include "custom_control_payload.hpp"
// 统一校验/发布出口，禁止绕过协议约束
#include "io/command_sender.hpp"
#include "logging/logging.hpp"

#include <mutex>

namespace {

// 待发快照：主线程写、键鼠上报线程读，13 字节拷贝加互斥量即可。
struct CustomControlSnapshot {
    std::mutex mutex;
    std::array<uint8_t, kCustomControlPayloadSize> data{};
    uint8_t counter = 0;
    bool valid = false;
};

CustomControlSnapshot g_snapshot;

}  // namespace

/**
 * @brief 按需刷新 CustomControl 待发快照（敌方血量透传包）
 * @param state 全局状态容器，保存战场状态、机器人静态信息等
 * @note 只打包不发送；发送由键鼠上报线程按 ~71Hz 调用 PublishCustomControlFrame 完成
 * @note 依赖全局战场状态 global_unit_status（protobuf消息，里面repeated robot_health是机器人血量数组）
 * @note 2027协议：每方4台机器人 [1重装,3步兵,4步兵,7哨兵]；旧协议：每方5台（2 号为保留位）
 * @note 包内包含一个自增uint8计数器，下位机用来判断包是否新鲜、丢包、时序错乱
 */
void RefreshCustomControlPayload(State &state) {
    // 前置校验：缺少【机器人静态信息】或者【全局战场状态】，没有敌方血量数据源，直接跳过本次刷新
    // 这两个快照必须同时就绪，否则无法正确解析、映射敌方血量
    if (!state.robot_static_status.has_value() || !state.global_unit_status.has_value()) {
        // 静态身份或全局血量快照缺失：没有可靠数据源，跳过本次发送。
        return;
    }

    // 拿到protobuf里repeated数组 robot_health：顺序【己方机器人血量 + 对方机器人血量】拼接
    const auto &robot_health = state.global_unit_status->robot_health();
    // 保存数组长度，后续需要据此判断协议版本、半区长度和旧协议槽位是否完整。
    const auto robot_health_size = robot_health.size();
    // 对半切分：前半段 = 己方，后半段 = 敌方
    const auto half_robot_health_size = robot_health_size / 2;

    // 基础防呆校验：
    // 1. 每方至少4个数据（2027标准最低要求）
    // 2. 总长度必须等于两半之和（防止奇数长度畸形包）
    if (half_robot_health_size < 4 || robot_health_size < half_robot_health_size * 2) {
        return;
    }

    // 目标输出数组：敌方血量，固定槽位，给到 BuildCustomControlPayload 组装载荷
    // kCustomControlRobotCount：包定义里支持的机器人数量（2027 是 5 个槽：重装、保留位、步兵3、步兵4、哨兵）
    // 零初始化，默认全部填0
    std::array<uint16_t, kCustomControlRobotCount> enemy_health{};

    // 半区恰有 4 项：按 2027 的 1/3/4/7 顺序映射到私有 5 槽载荷。
    if (half_robot_health_size == 4) {
        // ====================== 2027 新版协议分支 ======================
        // robot_health后半段敌方顺序：下标0→1号重装、1→3号步兵、2→4号步兵、3→7号哨兵
        // 输出enemy_health载荷槽位映射：
        // enemy_health[0] → 重装(1号)
        // enemy_health[1] → 保留位槽（协议附录二里 2 号是保留位，固定填 0）
        // enemy_health[2] → 步兵3(3号)
        // enemy_health[3] → 步兵4(4号)
        // enemy_health[4] → 哨兵(7号)
        constexpr int kEnemySlotFromIndex[4] = {0, 2, 3, 4};
        // 遍历新版协议敌方的四个血量项，逐个映射到载荷槽位。
        for (int k = 0; k < 4; k++) {
            // half_robot_health_size + k：取后半段敌方血量
            // 血量原始类型是uint32，下行包只用2字节uint16，所以上限钳位到65535，防止溢出截断负数
            const uint16_t hp = static_cast<uint16_t>(
                // 参数续行：敌方编号换算与血量钳制。
                std::min(robot_health[half_robot_health_size + k], uint32_t{65535}));
            // 映射到输出数组对应的槽位
            enemy_health[kEnemySlotFromIndex[k]] = hp;
        }
        // 2 号是协议保留位，该槽位固定填0
        enemy_health[1] = 0;
    // 非 4 项但总长度足以提供连续 5 个敌方槽位：走旧版顺序映射兼容分支。
    } else if (robot_health_size >= half_robot_health_size + static_cast<int>(kCustomControlRobotCount)) {
        // ====================== 旧协议容错分支 ======================
        // 旧协议每方≥5台机器人，直接按顺序依次取敌方5台血量，一一对应填入enemy_health
        for (size_t k = 0; k < kCustomControlRobotCount; k++) {
            // 计算当前旧协议槽位在敌方半区中的下标。
            const int enemy_index = half_robot_health_size + static_cast<int>(k);
            // 读取并钳位旧协议血量，再转换为载荷使用的 16 位值。
            const uint16_t hp = static_cast<uint16_t>(
                // 参数续行：敌方血量钳制到 65535。
                std::min(robot_health[enemy_index], uint32_t{65535}));
            // 旧协议按原顺序写入第 k 个载荷槽。
            enemy_health[k] = hp;
        }
    // 长度既不符合新版 4 项，也不足以读取旧版 5 项。
    } else {
        // 既不是2027的4台模式，长度又不够旧协议5台，协议版本无法识别，放弃刷新
        return;
    }

    // 组装原始二进制载荷（敌方血量数组 + 计数器占位 0 + 保留位等）；计数器由发送侧逐包递增
    const auto data = BuildCustomControlPayload(enemy_health, 0);
    // 写入快照供上报线程取用
    {
        std::lock_guard lock(g_snapshot.mutex);
        g_snapshot.data = data;
        g_snapshot.valid = true;
    }

    // ====================== 日志防抖逻辑（重点，避免日志洪水） ======================
    // 需求：只有载荷【业务内容真正变化】才打印INFO日志；
    // 注意：计数器由发送侧填写，不属于业务内容，对比时跳过该偏移
    // 静态变量，保存上一次打印的载荷
    static std::vector<uint8_t> last_logged_payload;
    // 连续无变化跳过的包计数
    static uint64_t unchanged_skips = 0;

    // 载荷长度变了直接判定为变更（协议改动）
    bool payload_changed = last_logged_payload.size() != data.size();
    // 只有长度相同才需要逐字节比较；长度不同已可判定业务载荷变化。
    if (!payload_changed) {
        // 长度相同，逐字节对比
        for (std::size_t index = 0; index < data.size(); ++index) {
            // 跳过计数器字节，这个字节每包自增，不算业务变化
            if (index == kCustomControlDebugCounterOffset) {
                // 调试计数器每包变化但不属于业务血量，比较时跳过该字节。
                continue;
            }
            // 发现任一非计数器字节不同：标记业务载荷已变化。
            if (data[index] != last_logged_payload[index]) {
                // 置位变化标志，供循环结束后的日志分支使用。
                payload_changed = true;
                // 已确认变化，停止继续比较剩余字节。
                break;
            }
        }
    }

    // 业务载荷变化（或长度变化）时输出一次 INFO，避免每包刷日志。
    if (payload_changed) {
        // 业务数据发生变化：打印日志，更新缓存，清零跳过计数
        SPDLOG_INFO("CustomControl 载荷更新: 重装={} 保留={} 步兵3={} 步兵4={} 哨兵={} 省略={}",
                    // 日志参数：五项敌方血量。
                    enemy_health[0], enemy_health[1], enemy_health[2], enemy_health[3], enemy_health[4],
                    // 日志参数：未变化跳过计数。
                    unchanged_skips);
        // 缓存本次完整载荷，作为下次业务变化比较的基准。
        last_logged_payload.assign(data.begin(), data.end());
        // 已打印变化，连续无变化包计数清零。
        unchanged_skips = 0;
    // 非变化分支：本包不打印 INFO。
    } else {
        // 业务数据完全没变：跳过打印，计数累加，防止日志刷屏淹没ERROR
        ++unchanged_skips;
    }
}

/**
 * @brief 发布一帧 CustomControl（键鼠上报线程调用，~71Hz）
 * @param mqtt_client MQTT客户端，用于把序列化后的protobuf消息发布到 "CustomControl" topic
 * @return true=已交给 MQTT 异步发布；false=尚无有效快照或发布失败
 * @note 计数字节在这里逐包自增，机器人端据此判断丢包/时序
 */
bool PublishCustomControlFrame(RoboGo::io::MqttClient &mqtt_client) {
    // 取快照并递增计数器；整个临界区只有一次 13 字节拷贝
    std::array<uint8_t, kCustomControlPayloadSize> data{};
    {
        std::lock_guard lock(g_snapshot.mutex);
        if (!g_snapshot.valid) {
            return false;
        }
        g_snapshot.counter = static_cast<uint8_t>(g_snapshot.counter + 1);
        g_snapshot.data[kCustomControlDebugCounterOffset] = g_snapshot.counter;
        data = g_snapshot.data;
    }

    // 填充protobuf消息，把原始二进制载荷塞进data字段
    CustomControl custom_control;
    custom_control.set_data(std::string(data.begin(), data.end()));

    // 走统一发布出口：71Hz 高频路径不逐包打 INFO，避免日志洪水
    return RoboGo::io::PublishCommand(mqtt_client, "CustomControl", custom_control, false);
}
