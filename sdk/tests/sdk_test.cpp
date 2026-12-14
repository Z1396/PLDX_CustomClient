// sdk_test.cpp：RM2027 SDK 内部编解码边界 + C ABI 异常路径测试。
//
// 不依赖网络服务；C ABI 的 start/stop 使用一个必然拒绝连接的本地端口，
// 仅验证线程启停与空指针/非法输入不会崩溃。
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "message_codec.hpp"
#include "rm2027_sdk/client.hpp"
#include "rm2027_sdk/messages.hpp"
#include "rm2027_sdk/rm2027_c.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(const bool condition, const char *what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::cerr << "[FAIL] " << what << '\n';
    }
}

bool Near(const float lhs, const float rhs) { return std::fabs(lhs - rhs) < 1e-4F; }

template <typename T>
void CheckRoundTrip(const T &original, const char *name) {
    std::string payload;
    std::string error;
    Check(rm2027::internal::EncodeMessage(original, payload, error), name);
    Check(!payload.empty(), name);

    auto decoded = rm2027::internal::DecodeMessage(T::kType, payload, error);
    Check(decoded != nullptr, name);
    if (!decoded) {
        return;
    }
    Check(decoded->message_type == T::kType, name);

    std::string reencoded;
    Check(rm2027::internal::EncodeMessage(*decoded, reencoded, error), name);
    Check(reencoded == payload, name);
}

void TestTopicMapping() {
    using rm2027::MessageType;
    const MessageType upstream[] = {
            MessageType::KeyboardMouseControl, MessageType::CustomControl,
            MessageType::MapClickCmd,          MessageType::AssemblyCommand,
            MessageType::RobotPerformanceSelectionCommand, MessageType::CommonCommand,
            MessageType::RuneActivateCommand,  MessageType::DartCommand,
            MessageType::SentryCtrlCommand};
    for (const auto type : upstream) {
        const std::string_view topic = rm2027::internal::TopicOf(type);
        Check(!topic.empty(), "topic 非空");
        Check(rm2027::internal::IsUpstream(type), "上行类型");
        MessageType parsed{};
        Check(rm2027::internal::TypeFromTopic(topic, parsed) && parsed == type, "topic 往返");
    }

    const MessageType downstream[] = {
            MessageType::GameStatus,       MessageType::GlobalUnitStatus,
            MessageType::GlobalLogisticsStatus, MessageType::Event,
            MessageType::RobotDynamicStatus, MessageType::RadarInfoToClient};
    for (const auto type : downstream) {
        const std::string_view topic = rm2027::internal::TopicOf(type);
        Check(!topic.empty(), "下行 topic 非空");
        Check(!rm2027::internal::IsUpstream(type), "下行类型");
        MessageType parsed{};
        Check(rm2027::internal::TypeFromTopic(topic, parsed) && parsed == type, "下行 topic 往返");
    }

    MessageType unused{};
    Check(!rm2027::internal::TypeFromTopic("NoSuchTopic", unused), "未知 topic 被拒绝");
}

void TestUpstreamRoundTrip() {
    using namespace rm2027;

    KeyboardMouseControl keyboard;
    keyboard.mouse_x = -12;
    keyboard.mouse_y = 34;
    keyboard.mouse_z = -5;
    keyboard.left_button_down = true;
    keyboard.right_button_down = false;
    keyboard.mid_button_down = true;
    keyboard.keyboard_value = 0x8001U;
    CheckRoundTrip(keyboard, "KeyboardMouseControl 往返");

    CustomControl custom;
    custom.data = std::string("\x00\x01\xff", 3);
    CheckRoundTrip(custom, "CustomControl 往返");

    MapClickCmd click;
    click.is_send_all = 2;
    click.robot_id = std::string("\x01\x03\x04\x07\x00\x00\x00", 7);
    click.mode = 4;
    click.enemy_id = 101;
    click.ascii = 'C';
    click.type = 1;
    click.map_x = 12.5F;
    click.map_y = -3.25F;
    CheckRoundTrip(click, "MapClickCmd 往返");
    {
        std::string payload;
        std::string error;
        rm2027::internal::EncodeMessage(click, payload, error);
        auto decoded = rm2027::internal::DecodeMessage(MapClickCmd::kType, payload, error);
        auto *value = dynamic_cast<MapClickCmd *>(decoded.get());
        Check(value != nullptr && value->robot_id.size() == 7, "MapClickCmd bytes 长度");
        Check(value != nullptr && Near(value->map_x, 12.5F) && Near(value->map_y, -3.25F),
              "MapClickCmd float 字段");
        Check(value != nullptr && value->ascii == 'C', "MapClickCmd ascii 字段");
    }

    AssemblyCommand assembly;
    assembly.operation = 1;
    assembly.difficulty = 2;
    CheckRoundTrip(assembly, "AssemblyCommand 往返");

    RobotPerformanceSelectionCommand performance;
    performance.shooter = 2;
    performance.chassis = 1;
    performance.sentry_control = 1;
    CheckRoundTrip(performance, "RobotPerformanceSelectionCommand 往返");

    CommonCommand common;
    common.cmd_type = 1;
    common.param = 10;
    CheckRoundTrip(common, "CommonCommand 往返");

    RuneActivateCommand rune;
    rune.activate = 1;
    CheckRoundTrip(rune, "RuneActivateCommand 往返");

    DartCommand dart;
    dart.target_id = 3;
    dart.open = true;
    dart.launch_confirm = true;
    CheckRoundTrip(dart, "DartCommand 往返");

    SentryCtrlCommand sentry;
    sentry.command_id = 7;
    CheckRoundTrip(sentry, "SentryCtrlCommand 往返");
}

void TestDownstreamDecode() {
    using namespace rm2027;

    // Event: event_id=9, param="2,4"
    const std::string event_payload("\x08\x09\x12\x03" "2,4", 7);
    std::string error;
    auto event_message =
            rm2027::internal::DecodeMessage(MessageType::Event, event_payload, error);
    auto *event = dynamic_cast<Event *>(event_message.get());
    Check(event != nullptr && event->event_id == 9 && event->param == "2,4", "Event 解码");
    if (event != nullptr) {
        const std::string json = rm2027::internal::FieldsToJson(*event);
        Check(json.find("\"event_id\":9") != std::string::npos, "Event JSON id");
        Check(json.find("\"param\":\"2,4\"") != std::string::npos, "Event JSON param");
    }

    // Event: 带引号/换行，验证 JSON 转义。
    const std::string escaped_payload("\x08\x01\x12\x04\"\n\\x", 8);
    auto escaped_message =
            rm2027::internal::DecodeMessage(MessageType::Event, escaped_payload, error);
    if (escaped_message) {
        const std::string json = rm2027::internal::FieldsToJson(*escaped_message);
        Check(json.find("\\\"\\n\\\\x") != std::string::npos, "Event JSON 转义");
    } else {
        Check(false, "Event 转义样本解码");
    }

    // GameStatus: current_round=1, red_score=100
    const std::string game_payload("\x08\x01\x18\x64", 4);
    auto game_message =
            rm2027::internal::DecodeMessage(MessageType::GameStatus, game_payload, error);
    auto *game = dynamic_cast<GameStatus *>(game_message.get());
    Check(game != nullptr && game->current_round == 1 && game->red_score == 100,
          "GameStatus 解码");

    // 空负载是合法的 proto3 消息，应得到默认值。
    auto empty_message = rm2027::internal::DecodeMessage(MessageType::GameStatus, "", error);
    Check(empty_message != nullptr, "空 GameStatus 可解码");

    // 非法 wire type：应失败而不是崩溃。
    const std::string invalid_payload("\xff\xff\xff", 3);
    Check(rm2027::internal::DecodeMessage(MessageType::GameStatus, invalid_payload, error) ==
                  nullptr,
          "非法负载被拒绝");

    // GlobalUnitStatus: field 11（packed repeated）两个 400。
    const std::string unit_payload("\x5a\x04\x90\x03\x90\x03", 6);
    auto unit_message =
            rm2027::internal::DecodeMessage(MessageType::GlobalUnitStatus, unit_payload, error);
    auto *unit = dynamic_cast<GlobalUnitStatus *>(unit_message.get());
    Check(unit != nullptr && unit->robot_health.size() == 2 &&
                  unit->robot_health[0] == 400 && unit->robot_health[1] == 400,
          "GlobalUnitStatus packed 解码");
    if (unit != nullptr) {
        const std::string json = rm2027::internal::FieldsToJson(*unit);
        Check(json.find("\"robot_health\":[400,400]") != std::string::npos,
              "GlobalUnitStatus JSON 数组");
    }

    // RadarInfoToClient: 一条嵌套记录 (x=10,y=20,highlight=1)。
    const std::string radar_payload("\x0a\x06\x08\x0a\x10\x14\x18\x01", 8);
    auto radar_message =
            rm2027::internal::DecodeMessage(MessageType::RadarInfoToClient, radar_payload, error);
    auto *radar = dynamic_cast<RadarInfoToClient *>(radar_message.get());
    Check(radar != nullptr && radar->robots_info.size() == 1 &&
                  radar->robots_info[0].target_pos_x == 10 &&
                  radar->robots_info[0].target_pos_y == 20 &&
                  radar->robots_info[0].is_high_light == 1,
          "RadarInfoToClient 解码");
    if (radar != nullptr) {
        const std::string json = rm2027::internal::FieldsToJson(*radar);
        Check(json.find("\"target_pos_x\":10") != std::string::npos, "Radar JSON");
    }
}

void TestCAbiRobustness() {
    Check(rm_client_new(nullptr, "1", "unit", 1) == nullptr, "C ABI host 为空返回 NULL");

    rm2027_client *client = rm_client_new("127.0.0.1", "1", "sdk_unit", 1);
    Check(client != nullptr, "C ABI 创建客户端");
    if (client == nullptr) {
        return;
    }

    Check(rm_client_send_json(client, nullptr, "{}") == RM2027_ERR_INVALID_ARG, "C ABI topic 为空");
    Check(rm_client_send_json(client, "CommonCommand", nullptr) == RM2027_ERR_INVALID_ARG,
          "C ABI json 为空");
    Check(rm_client_send_json(client, "NoSuchTopic", "{}") == RM2027_ERR_UNKNOWN_TOPIC,
          "C ABI 未知 topic");
    Check(rm_client_send_json(client, "GameStatus", "{}") == RM2027_ERR_UNSUPPORTED,
          "C ABI 下行 topic 不能发送");
    Check(rm_client_send_json(client, "CommonCommand", "{bad") == RM2027_ERR_INVALID_JSON,
          "C ABI 非法 JSON");
    Check(rm_client_send_json(client, "CommonCommand", "{\"bogus\":1}") ==
                  RM2027_ERR_INVALID_JSON,
          "C ABI 未知字段");
    Check(rm_client_send_json(client, "CommonCommand", "{\"cmd_type\":\"x\"}") ==
                  RM2027_ERR_INVALID_JSON,
          "C ABI 字段类型错误");
    Check(rm_client_send_json(client, "CommonCommand", "{\"cmd_type\":1,\"param\":10}") ==
                  RM2027_ERR_NOT_CONNECTED,
          "C ABI 未连接发送");
    Check(rm_client_last_error(client) != nullptr && rm_client_last_error(client)[0] != '\0',
          "C ABI last_error 非空");

    Check(rm_client_message_count(client) == 0ULL, "C ABI 初始计数为 0");
    Check(std::strcmp(rm_client_message_name(client), "") == 0, "C ABI 初始消息名为空");
    Check(std::strcmp(rm_client_message_fields_json(client), "{}") == 0, "C ABI 初始字段 JSON");

    rm_client_set_message_cb(client, nullptr, nullptr);
    rm_client_set_message_cb(nullptr, nullptr, nullptr);

    Check(rm_client_start(client) == RM2027_OK, "C ABI start");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    Check(rm_client_stop(client) == RM2027_OK, "C ABI stop 第一次");
    Check(rm_client_stop(client) == RM2027_OK, "C ABI stop 第二次");
    Check(rm_client_start(client) == RM2027_OK, "C ABI 重启");
    Check(rm_client_stop(client) == RM2027_OK, "C ABI 再次停止");

    rm_client_destroy(client);
    // 重复销毁/空指针安全
    rm_client_destroy(nullptr);

    Check(rm_client_stop(nullptr) == RM2027_ERR_INVALID_ARG, "C ABI stop(NULL)");
}

void TestClientLifecycle() {
    rm2027::Client::Options options;
    options.host = "127.0.0.1";
    options.port = "1";
    options.client_id = "sdk_lifecycle";

    rm2027::Client client(options);
    client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus>) {});
    client.start();
    // 重复 start 无副作用
    client.start();
    Check(client.is_running(), "Client 启动");
    client.stop();
    client.stop();
    Check(!client.is_running(), "Client 停止");
    Check(!client.send(nullptr), "Client 发送空消息失败");
}

}  // namespace

int main() {
    TestTopicMapping();
    TestUpstreamRoundTrip();
    TestDownstreamDecode();
    TestCAbiRobustness();
    TestClientLifecycle();

    std::cout << "[sdk_test] " << g_checks << " checks, " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}
