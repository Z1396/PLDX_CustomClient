// test_identity.cpp：robot_id 映射、指挥手登录槽位与消息元数据的回归。
//
// 断言与计数见 test_support.hpp；由 test_main.cpp 统一调度。
#include <cstdio>
#include <optional>
#include <string>
#include <array>
#include <cstdint>
#include <span>

#include "app/number_parser.hpp"
#include "app/robot_registry.hpp"
#include "app/team_util.hpp"
#include "custom_control_payload.hpp"
#include "io/controller_input.hpp"
#include "io/referee_frame.hpp"
#include "mqtt/event_formatter.hpp"
#include "mqtt/event_dedup.hpp"
#include "io/reconnect_backoff.hpp"
#include "protocol/message_metadata.hpp"
#include "protocol/outgoing_validator.hpp"
// PublishCommand 的唯一出口门禁测试
#include "io/command_sender.hpp"
#include "protocol/radar_wire.hpp"

#include "test_support.hpp"

namespace robo_test {

/**
 * @brief 用例 5：校验 robot_id → 中文兵种名与红蓝阵营判定。
 * @note 覆盖红方 1/3、蓝方 107、建筑 11/112、非法串 "abc" 与空串；
 *       边界规则为 id < 100 判红、>= 100 判蓝（用例含 99 红 / 100 蓝）。
 * @note 被测函数 GetRobotName() 与 IsRedRobotId()；UI 顶部胶囊与日志文案都走它们。
 */
void TestRobotIdMapping() {
    using RoboGo::app::robot_registry::GetRobotName;

    CheckStr(GetRobotName("1"), "红1", "id 1");
    CheckStr(GetRobotName("3"), "红3", "id 3");
    CheckStr(GetRobotName("107"), "蓝7", "id 107");
    CheckStr(GetRobotName("11"), "红前哨", "id 11");
    CheckStr(GetRobotName("110"), "蓝基地", "id 110");
    CheckStr(GetRobotName("abc"), "未知机器人", "non-numeric id");
    CheckStr(GetRobotName(""), "未知机器人", "empty id");

    Check(RoboGo::app::team_util::IsRedRobotId(1), "id 1 is red");
    Check(RoboGo::app::team_util::IsRedRobotId(99), "id 99 is red");
    Check(!RoboGo::app::team_util::IsRedRobotId(100), "id 100 is blue");
    Check(!RoboGo::app::team_util::IsRedRobotId(107), "id 107 is blue");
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
    using RoboGo::app::robot_registry::kLoginRobotIds;

    CheckEq(kLoginRobotIds[0][3], 6, "red commander slot is 6");
    CheckEq(kLoginRobotIds[1][3], 106, "blue commander slot is 106");

    // 其余三个槽位是常规兵种，不应被这条规则牵动。
    CheckEq(kLoginRobotIds[0][0], 1, "red slot 0 still heavy");
    CheckEq(kLoginRobotIds[0][1], 3, "red slot 1 still infantry 3");
    CheckEq(kLoginRobotIds[0][2], 4, "red slot 2 still infantry 4");
    CheckEq(kLoginRobotIds[1][0], 101, "blue slot 0 still heavy");
    CheckEq(kLoginRobotIds[1][1], 103, "blue slot 1 still infantry 3");
    CheckEq(kLoginRobotIds[1][2], 104, "blue slot 2 still infantry 4");

    // 蓝队 = 红队 +100，这条不变量对四个槽位同时成立。
    for (int slot = 0; slot < 4; ++slot) {
        CheckEq(kLoginRobotIds[1][slot], kLoginRobotIds[0][slot] + 100,
                "blue id == red id + 100");
    }

    // 兵种编号必须能落回「空中系统」，否则说明表里的数字和展示名已经脱节。
    // 注意 kRobotTypes 的下标是「兵种编号 - 1」（见 robot_registry.cpp 的 num - 1），
    // 所以这里直接走对外契约 GetRobotName()，比按下标去猜更可靠。
    CheckStr(RoboGo::app::robot_registry::GetRobotName("6"), "红6", "6 is aerial system");
    CheckStr(RoboGo::app::robot_registry::GetRobotName("106"), "蓝6", "106 is aerial system");
    Check(kLoginRobotIds[0][3] != 8 && kLoginRobotIds[1][3] != 108,
          "commander must not log in as dart (8 routes CustomControl to dart, not hangar)");
}

/**
 * @brief 用例：F07/F08/F14 32 条消息元数据契约。
 * @note 契约：9 上行 + 23 下行；23 个下行 topic 全部订阅并可找到元数据。
 */
void TestMessageMetadata() {
    using namespace RoboGo::protocol;

    const auto metadata = AllMessageMetadata();
    CheckEq(static_cast<long long>(metadata.size()), 32, "metadata: total 32 messages");

    int upstream = 0;
    int downstream = 0;
    int send_entries = 0;
    int subscribed = 0;
    for (const MessageMetadata &entry : metadata) {
        Check(!entry.topic.empty(), "metadata: topic non-empty");
        Check(!entry.field_summary.empty(), "metadata: field summary non-empty");
        Check(FindMessageMetadata(entry.topic) == &entry, "metadata: lookup returns same entry");
        if (entry.direction == MessageDirection::Upstream) {
            ++upstream;
            if (entry.client_usage == ClientUsage::SendEntry) ++send_entries;
        } else {
            ++downstream;
            if (entry.client_usage == ClientUsage::DownlinkReceive) ++subscribed;
        }
    }
    CheckEq(upstream, 9, "metadata: 9 upstream");
    CheckEq(downstream, 23, "metadata: 23 downstream");
    CheckEq(send_entries, 9, "metadata: all upstream have send entry");
    CheckEq(subscribed, 23, "metadata: 23 subscribed downstream");
    Check(FindMessageMetadata("NoSuchTopic") == nullptr, "metadata: unknown topic returns null");

    const MessageMetadata *byte_block = FindMessageMetadata("CustomByteBlock");
    Check(byte_block != nullptr, "metadata: CustomByteBlock present");
    Check(byte_block != nullptr && byte_block->client_usage == ClientUsage::DownlinkReceive,
          "metadata: CustomByteBlock subscribed");

    // 与 mqtt/mqtt_router.cpp 订阅表一致的 23 个 topic：每个都必须有元数据。
    constexpr std::array<std::string_view, 23> kSubscribedTopics{{
            "Buff", "CustomByteBlock", "DartSelectTargetStatusSync", "Event", "GameStatus",
            "GlobalLogisticsStatus", "GlobalSpecialMechanism", "GlobalUnitStatus",
            "MapClickInfo", "PenaltyInfo", "RadarInfoToClient", "RobotDynamicStatus",
            "RobotInjuryStat", "RobotModuleStatus", "RobotPathPlanInfo",
            "RobotPerformanceSelectionSync", "RobotPosition", "RobotRespawnStatus",
            "RobotStaticStatus", "RuneStatusSync", "SentryCtrlResult",
            "SentryStatusSync", "TechCoreMotionStateSync",
    }};
    for (const std::string_view topic : kSubscribedTopics) {
        const MessageMetadata *entry = FindMessageMetadata(topic);
        Check(entry != nullptr && entry->direction == MessageDirection::Downstream &&
                  entry->client_usage == ClientUsage::DownlinkReceive,
              "metadata: every subscribed topic has downstream metadata");
    }
}

}  // namespace robo_test
