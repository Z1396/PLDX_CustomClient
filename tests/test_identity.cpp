// test_identity.cpp：robot_id 映射、指挥手登录槽位与消息元数据的回归。
//
// 测试策略：用固定 id 表验证名称、阵营边界和红蓝槽位偏移；遍历全部消息元数据，
// 核对总数、方向、发送/订阅用途及指针查找一致性，再用显式的 23 个线上 topic
// 对照订阅契约。无需连接 MQTT 或启动 UI。
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
#include <cstdio>   // 共用测试的标准输入输出依赖。
#include <optional> // 共用业务头中的可选值类型。
#include <string>   // robot_id、topic 与字段摘要字符串。
#include <array>    // 登录槽位表和显式 topic 数组。
#include <cstdint>  // 固定宽度整数。
#include <span>     // 字节视图类型。

#include "app/number_parser.hpp"    // 通用数字解析接口。
#include "app/robot_registry.hpp"   // 被测 robot_id 名称与登录槽位表。
#include "app/team_util.hpp"        // 被测红蓝阵营判断。
#include "custom_control_payload.hpp"  // 自定义控制载荷类型。
#include "io/controller_input.hpp"  // 手柄输入接口。
#include "io/referee_frame.hpp"     // 裁判帧接口。
#include "mqtt/event_formatter.hpp" // 事件格式化接口。
#include "mqtt/event_dedup.hpp"     // 事件去重接口。
#include "io/reconnect_backoff.hpp" // 重连退避接口。
#include "protocol/message_metadata.hpp"  // 被测消息元数据及查找。
#include "protocol/outgoing_validator.hpp"  // 下行校验接口。
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"    // 发布命令接口。
#include "protocol/radar_wire.hpp" // 雷达线格式。

#include "test_support.hpp"  // 共享断言函数与计数。

namespace robo_test {

/**
 * @brief 用例 5：校验 robot_id → 中文兵种名与红蓝阵营判定。
 * @note 覆盖红方 1/3、蓝方 107、建筑 11/112、非法串 "abc" 与空串；
 *       边界规则为 id < 100 判红、>= 100 判蓝（用例含 99 红 / 100 蓝）。
 * @note 被测函数 GetRobotName() 与 IsRedRobotId()；UI 顶部胶囊与日志文案都走它们。
 */
void TestRobotIdMapping() {
    using RoboGo::app::robot_registry::GetRobotName;  // id 到中文名称的映射函数。

    CheckStr(GetRobotName("1"), "红1", "id 1");  // 红方英雄 1。
    CheckStr(GetRobotName("3"), "红3", "id 3");  // 红方步兵 3。
    CheckStr(GetRobotName("107"), "蓝7", "id 107");  // 蓝方 107 对应编号 7。
    CheckStr(GetRobotName("11"), "红前哨", "id 11");  // 红方建筑名称。
    CheckStr(GetRobotName("110"), "蓝基地", "id 110");  // 蓝方基地名称。
    CheckStr(GetRobotName("abc"), "未知机器人", "non-numeric id");  // 非数字 id 必须走未知兜底。
    CheckStr(GetRobotName(""), "未知机器人", "empty id");  // 空 id 不得解析成 0 或误识别。

    Check(RoboGo::app::team_util::IsRedRobotId(1), "id 1 is red");  // 小红方 id。
    Check(RoboGo::app::team_util::IsRedRobotId(99), "id 99 is red");  // 红方区间上界 99。
    Check(!RoboGo::app::team_util::IsRedRobotId(100), "id 100 is blue");  // 100 是蓝方区间起点。
    Check(!RoboGo::app::team_util::IsRedRobotId(107), "id 107 is blue");  // 普通蓝方 id。
}

/**
 * @brief 用例 6：锁定「指挥手登哪个槽位」这条规则约定。
 * @note 2027 规则：机库/空中系统的 CustomControl(0x0311) 只认 clientID = 6；飞镖与哨兵的指令
 *       消息体里没有目标字段，服务器按消息类型路由，所以登 6 也能发。因此指挥手槽位必须是 6/106。
 * @note 这个值改错的后果是静默的：登录照样成功、MQTT 照样连上，但机库永远收不到自定义控制包，
 *       现场只会表现为"舱门打不开"，极难定位。所以用测试把它钉住。
 * @note 反向断言：指挥手槽位不能是 8 —— 2027 飞镖发射架没有图传发送端，登 8 收不到 0x0311 回传。
 */
void TestCommanderLoginSlot() {
    using RoboGo::app::robot_registry::kLoginRobotIds;  // [红/蓝][四个登录槽位] 的 id 表。

    CheckEq(kLoginRobotIds[0][3], 6, "red commander slot is 6");  // 红方第 4 槽必须为 6。
    CheckEq(kLoginRobotIds[1][3], 106, "blue commander slot is 106");  // 蓝方对应槽必须为 106。

    // 其余三个槽位是常规兵种，不应被这条规则牵动。
    CheckEq(kLoginRobotIds[0][0], 1, "red slot 0 still heavy");  // 红方槽 0 保持 1。
    CheckEq(kLoginRobotIds[0][1], 3, "red slot 1 still infantry 3");  // 红方槽 1 保持 3。
    CheckEq(kLoginRobotIds[0][2], 4, "red slot 2 still infantry 4");  // 红方槽 2 保持 4。
    CheckEq(kLoginRobotIds[1][0], 101, "blue slot 0 still heavy");  // 蓝方槽 0 保持 101。
    CheckEq(kLoginRobotIds[1][1], 103, "blue slot 1 still infantry 3");  // 蓝方槽 1 保持 103。
    CheckEq(kLoginRobotIds[1][2], 104, "blue slot 2 still infantry 4");  // 蓝方槽 2 保持 104。

    // 蓝队 = 红队 +100，这条不变量对四个槽位同时成立。
    for (int slot = 0; slot < 4; ++slot) {
        // 校验蓝方 id 恒等于红方 id + 100。
        CheckEq(kLoginRobotIds[1][slot], kLoginRobotIds[0][slot] + 100,
                "blue id == red id + 100");  // 每个槽位都必须满足阵营偏移 100。
    }

    // 兵种编号必须能落回「空中系统」，否则说明表里的数字和展示名已经脱节。
    // 注意 kRobotTypes 的下标是「兵种编号 - 1」（见 robot_registry.cpp 的 num - 1），
    // 所以这里直接走对外契约 GetRobotName()，比按下标去猜更可靠。
    CheckStr(RoboGo::app::robot_registry::GetRobotName("6"), "红6", "6 is aerial system");  // 6 的展示名必须仍是空中系统。
    CheckStr(RoboGo::app::robot_registry::GetRobotName("106"), "蓝6", "106 is aerial system");  // 106 同样映射空中系统。
    // 校验指挥手槽位不得为飞镖槽位 8/108。
    Check(kLoginRobotIds[0][3] != 8 && kLoginRobotIds[1][3] != 108,
          "commander must not log in as dart (8 routes CustomControl to dart, not hangar)");  // 防止误改成飞镖槽位。
}

/**
 * @brief 用例：F07/F08/F14 32 条消息元数据契约。
 * @note 契约：9 上行 + 23 下行；23 个下行 topic 全部订阅并可找到元数据。
 */
void TestMessageMetadata() {
    // 引入协议命名空间。
    using namespace RoboGo::protocol;

    const auto metadata = AllMessageMetadata();  // 获取静态消息元数据表。
    CheckEq(static_cast<long long>(metadata.size()), 32, "metadata: total 32 messages");  // 总数锁定为 32。

    int upstream = 0;     // 上行消息计数。
    int downstream = 0;   // 下行消息计数。
    int send_entries = 0;  // 标记为可发送入口的上行数量。
    int subscribed = 0;   // 标记为需要接收订阅的下行数量。
    // 遍历全部消息元数据逐条核对。
    for (const MessageMetadata &entry : metadata) {
        Check(!entry.topic.empty(), "metadata: topic non-empty");  // 每条元数据必须有 topic。
        Check(!entry.field_summary.empty(), "metadata: field summary non-empty");  // 每条必须有字段说明供 UI 展示。
        Check(FindMessageMetadata(entry.topic) == &entry, "metadata: lookup returns same entry");  // 按 topic 查找必须返回同一静态条目地址。
        // 上行消息：计数并核对发送入口标记。
        if (entry.direction == MessageDirection::Upstream) {
            ++upstream;  // 统计上行。
            if (entry.client_usage == ClientUsage::SendEntry) ++send_entries;  // 上行还必须标记发送入口。
        // 下行消息：计数并核对订阅标记。
        } else {
            ++downstream;  // 非 Upstream 的已定义方向按 Downstream 统计。
            if (entry.client_usage == ClientUsage::DownlinkReceive) ++subscribed;  // 下行还必须标记接收订阅。
        }
    }
    CheckEq(upstream, 9, "metadata: 9 upstream");  // 官方上行共 9 条。
    CheckEq(downstream, 23, "metadata: 23 downstream");  // 官方下行共 23 条。
    CheckEq(send_entries, 9, "metadata: all upstream have send entry");  // 9 条上行全部可作为发送入口。
    CheckEq(subscribed, 23, "metadata: 23 subscribed downstream");  // 23 条下行全部需要订阅。
    Check(FindMessageMetadata("NoSuchTopic") == nullptr, "metadata: unknown topic returns null");  // 未知 topic 必须返回空指针。

    const MessageMetadata *byte_block = FindMessageMetadata("CustomByteBlock");  // 单独检查高频自定义字节块。
    Check(byte_block != nullptr, "metadata: CustomByteBlock present");  // 元数据必须存在。
    // 校验高频字节块标记为下行接收。
    Check(byte_block != nullptr && byte_block->client_usage == ClientUsage::DownlinkReceive,
          "metadata: CustomByteBlock subscribed");  // 且必须标记为下行接收。

    // 与 mqtt/mqtt_router.cpp 订阅表一致的 23 个 topic：每个都必须有元数据。
    constexpr std::array<std::string_view, 23> kSubscribedTopics{{
            // 期望下行元数据条目续行。
            "Buff", "CustomByteBlock", "DartSelectTargetStatusSync", "Event", "GameStatus",
            // 期望下行元数据条目续行。
            "GlobalLogisticsStatus", "GlobalSpecialMechanism", "GlobalUnitStatus",
            // 期望下行元数据条目续行。
            "MapClickInfo", "PenaltyInfo", "RadarInfoToClient", "RobotDynamicStatus",
            // 期望下行元数据条目续行。
            "RobotInjuryStat", "RobotModuleStatus", "RobotPathPlanInfo",
            // 期望下行元数据条目续行。
            "RobotPerformanceSelectionSync", "RobotPosition", "RobotRespawnStatus",
            // 期望下行元数据条目续行。
            "RobotStaticStatus", "RuneStatusSync", "SentryCtrlResult",
            // 期望下行元数据条目结束。
            "SentryStatusSync", "TechCoreMotionStateSync",
    }};  // 显式列出 topic，避免仅靠元数据表自证完整。
    // 遍历显式订阅清单逐一核对元数据。
    for (const std::string_view topic : kSubscribedTopics) {
        const MessageMetadata *entry = FindMessageMetadata(topic);  // 按线上订阅名查找。
        // 校验每个订阅 topic 都有对应的下行元数据。
        Check(entry != nullptr && entry->direction == MessageDirection::Downstream &&
                  // 条件续行：元数据标记为下行接收用途。
                  entry->client_usage == ClientUsage::DownlinkReceive,
              "metadata: every subscribed topic has downstream metadata");  // 每个显式 topic 都必须是可订阅下行。
    }
}

}  // namespace robo_test
