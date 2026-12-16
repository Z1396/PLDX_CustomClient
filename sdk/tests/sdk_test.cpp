// sdk_test.cpp：RM2027 SDK 内部编解码边界 + C ABI 异常路径测试。
//
// 不依赖网络服务；C ABI 的 start/stop 使用一个必然拒绝连接的本地端口，
// 仅验证线程启停与空指针/非法输入不会崩溃。
#include <chrono>
// std::fabs：浮点字段往返的近似比较。
#include <cmath>
// std::strcmp：校验 C ABI 返回的空字符串。
#include <cstring>
// 输出最终检查计数与失败信息。
#include <iostream>
// unique_ptr：解码消息所有权与提前返回。
#include <memory>
// 样本负载、JSON 与错误文本。
#include <string>
// std::this_thread::sleep_for：给后台 IO 线程留出启动时间。
#include <thread>

// 被测内部编码、解码、topic 映射和 JSON 接口。
#include "message_codec.hpp"
// 被测 C++ Client 生命周期。
#include "rm2027_sdk/client.hpp"
// 构造全部上行/下行具体消息。
#include "rm2027_sdk/messages.hpp"
// 被测 C ABI 与错误码。
#include "rm2027_sdk/rm2027_c.h"

// 匿名命名空间：测试辅助函数和全局计数仅本翻译单元可见。
namespace {

// 失败断言累计数；main 据此返回进程退出码。
int g_failures = 0;
// 执行的断言总数，包括失败断言。
int g_checks = 0;

// 统一断言：记录检查数，失败时打印用例名称但不立即中止。
void Check(const bool condition, const char *what) {
    // 每调用一次 Check 计为一个检查点。
    ++g_checks;
    // 条件为 false 表示被测行为不符合预期。
    if (!condition) {
        // 累计失败，最终让测试进程返回 1。
        ++g_failures;
        // 输出失败断言的中文说明，便于定位具体字段或路径。
        std::cerr << "[FAIL] " << what << '\n';
    }
}

// float 解码可能有舍入误差，使用 1e-4 绝对误差而不是直接比较。
bool Near(const float lhs, const float rhs) { return std::fabs(lhs - rhs) < 1e-4F; }

// 往返模板适用于九种具有 kType 的上行消息。
template <typename T>
// 验证“原生结构 -> protobuf -> 原生结构 -> protobuf”的稳定性。
void CheckRoundTrip(const T &original, const char *name) {
    // 保存第一次编码结果。
    std::string payload;
    // 保存解析错误。
    std::string error;
    // 断言原消息可被上行编码器接受并成功序列化。
    Check(rm2027::internal::EncodeMessage(original, payload, error), name);
    // 非空消息至少包含 protobuf 字段标签/值，防止把空输出误判为成功。
    Check(!payload.empty(), name);

    // 用静态类型标签解码刚生成的负载。
    auto decoded = rm2027::internal::DecodeMessage(T::kType, payload, error);
    // 断言解析成功并返回消息对象。
    Check(decoded != nullptr, name);
    // 无法继续检查空指针，避免后续解引用。
    if (!decoded) {
        // 提前结束本测试；失败已记录。
        return;
    }
    // 断言解码对象的多态类型标签正确。
    Check(decoded->message_type == T::kType, name);

    // 第二次序列化结果，用于逐字节比较。
    std::string reencoded;
    // 断言解码后的对象仍可重新编码。
    Check(rm2027::internal::EncodeMessage(*decoded, reencoded, error), name);
    // 两次编码逐字节一致，验证字段没有丢失或改变；protobuf 确定性来自当前生成代码的字段遍历顺序。
    Check(reencoded == payload, name);
}

// 覆盖九条上行、六条下行及未知 topic 的双向映射。
void TestTopicMapping() {
    // 引入消息类型枚举，缩短数组初始化。
    using rm2027::MessageType;
    // 枚举所有应允许上行发送的类型。
    const MessageType upstream[] = {
            // 键鼠与自定义通道。
            MessageType::KeyboardMouseControl, MessageType::CustomControl,
            // 地图与装配指令。
            MessageType::MapClickCmd,          MessageType::AssemblyCommand,
            // 性能选择与通用指令。
            MessageType::RobotPerformanceSelectionCommand, MessageType::CommonCommand,
            // 能量机关与飞镖。
            MessageType::RuneActivateCommand,  MessageType::DartCommand,
            // 哨兵指令，也是 IsUpstream 的枚举上界。
            MessageType::SentryCtrlCommand};
    // 逐个验证上行类型。
    for (const auto type : upstream) {
        // 取得下行 topic。
        const std::string_view topic = rm2027::internal::TopicOf(type);
        // 每个上行类型都必须有非空 topic。
        Check(!topic.empty(), "topic 非空");
        // 方向判定必须认可全部上行类型。
        Check(rm2027::internal::IsUpstream(type), "上行类型");
        // 反向查找输出，先零初始化。
        MessageType parsed{};
        // 反向解析必须成功且还原为原枚举。
        Check(rm2027::internal::TypeFromTopic(topic, parsed) && parsed == type, "topic 往返");
    }

    // 枚举六条内置下行消息。
    const MessageType downstream[] = {
            // 比赛与全局单位状态。
            MessageType::GameStatus,       MessageType::GlobalUnitStatus,
            // 后勤与事件。
            MessageType::GlobalLogisticsStatus, MessageType::Event,
            // 本车动态与雷达信息。
            MessageType::RobotDynamicStatus, MessageType::RadarInfoToClient};
    // 逐个验证下行类型。
    for (const auto type : downstream) {
        // 取得下行 topic。
        const std::string_view topic = rm2027::internal::TopicOf(type);
        // 下行元数据必须完整。
        Check(!topic.empty(), "下行 topic 非空");
        // 方向判定必须拒绝全部下行类型。
        Check(!rm2027::internal::IsUpstream(type), "下行类型");
        // 反向查找输出，先零初始化。
        MessageType parsed{};
        // 下行 topic 反向映射也必须准确。
        Check(rm2027::internal::TypeFromTopic(topic, parsed) && parsed == type, "下行 topic 往返");
    }

    // 未知 topic 测试的输出变量。
    MessageType unused{};
    // 不存在的 topic 必须返回 false。
    Check(!rm2027::internal::TypeFromTopic("NoSuchTopic", unused), "未知 topic 被拒绝");
}

// 为九条上行消息填入非默认值并执行往返，尽量覆盖有符号、bool、bytes、float 字段。
void TestUpstreamRoundTrip() {
    // 使用具体下行结构。
    using namespace rm2027;

    // 构造键鼠消息。
    KeyboardMouseControl keyboard;
    // 负 X 值覆盖有符号 int32 编码。
    keyboard.mouse_x = -12;
    // 正 Y 值。
    keyboard.mouse_y = 34;
    // 负滚轮值。
    keyboard.mouse_z = -5;
    // 左键 true。
    keyboard.left_button_down = true;
    // 右键 false；proto3 默认值可能不在线路上。
    keyboard.right_button_down = false;
    // 中键 true。
    keyboard.mid_button_down = true;
    // 高位与低位同时置位，覆盖 uint32 位掩码。
    keyboard.keyboard_value = 0x8001U;
    // 执行键鼠全字段往返断言。
    CheckRoundTrip(keyboard, "KeyboardMouseControl 往返");

    // 构造自定义字节消息。
    CustomControl custom;
    // 显式长度 3，包含 NUL 和 0xff，验证 bytes 不按 C 字符串截断。
    custom.data = std::string("\x00\x01\xff", 3);
    // bytes 往返必须保留全部字节及长度。
    CheckRoundTrip(custom, "CustomControl 往返");

    // 构造地图点击消息。
    MapClickCmd click;
    // 非 0/1 的发送范围值，验证按 uint32 而非 bool 处理。
    click.is_send_all = 2;
    // 固定 7 字节且含尾部 NUL，验证 robot_id 原始 bytes。
    click.robot_id = std::string("\x01\x03\x04\x07\x00\x00\x00", 7);
    // 填入模式值。
    click.mode = 4;
    // 填入对方 ID。
    click.enemy_id = 101;
    // ASCII 字符以整数值写入，验证 uint32 映射。
    click.ascii = 'C';
    // 地图标记类型。
    click.type = 1;
    // 可精确表示的正 float 坐标。
    click.map_x = 12.5F;
    // 可精确表示的负 float 坐标。
    click.map_y = -3.25F;
    // 执行地图消息完整往返。
    CheckRoundTrip(click, "MapClickCmd 往返");
    // 额外作用域：单独验证地图消息的关键字段类型与长度。
    {
        // 保存第一次编码结果。
        std::string payload;
        // 保存解析错误。
        std::string error;
        // 此处不重复检查编码返回值，CheckRoundTrip 已覆盖。
        rm2027::internal::EncodeMessage(click, payload, error);
        // 解码地图负载以检查具体字段。
        auto decoded = rm2027::internal::DecodeMessage(MapClickCmd::kType, payload, error);
        // 安全向下转型；类型错误时得到 nullptr。
        auto *value = dynamic_cast<MapClickCmd *>(decoded.get());
        // 断言对象类型正确且七个原始字节完整保留。
        Check(value != nullptr && value->robot_id.size() == 7, "MapClickCmd bytes 长度");
        // 断言两个坐标值在浮点误差内。
        Check(value != nullptr && Near(value->map_x, 12.5F) && Near(value->map_y, -3.25F),
              // 失败说明文字。
              "MapClickCmd float 字段");
        // 断言 ASCII 整数值未被当作字符串或其他字段。
        Check(value != nullptr && value->ascii == 'C', "MapClickCmd ascii 字段");
    }

    // 构造装配指令。
    AssemblyCommand assembly;
    // 操作码非零。
    assembly.operation = 1;
    // 难度值非零。
    assembly.difficulty = 2;
    // 验证两个 uint32 字段。
    CheckRoundTrip(assembly, "AssemblyCommand 往返");

    // 构造性能选择消息。
    RobotPerformanceSelectionCommand performance;
    // 发射体系选项。
    performance.shooter = 2;
    // 底盘体系选项。
    performance.chassis = 1;
    // 哨兵控制选项。
    performance.sentry_control = 1;
    // 验证三个独立字段没有错位。
    CheckRoundTrip(performance, "RobotPerformanceSelectionCommand 往返");

    // 构造通用指令。
    CommonCommand common;
    // 指令类型。
    common.cmd_type = 1;
    // 指令参数。
    common.param = 10;
    // 验证 cmd_type/param 映射。
    CheckRoundTrip(common, "CommonCommand 往返");

    // 构造能量机关指令。
    RuneActivateCommand rune;
    // 激活值 1，保持 uint32。
    rune.activate = 1;
    // 验证 activate 字段。
    CheckRoundTrip(rune, "RuneActivateCommand 往返");

    // 构造飞镖指令。
    DartCommand dart;
    // 目标 ID。
    dart.target_id = 3;
    // 闸门打开。
    dart.open = true;
    // 确认发射。
    dart.launch_confirm = true;
    // 验证目标 ID 与两个布尔字段。
    CheckRoundTrip(dart, "DartCommand 往返");

    // 构造哨兵指令。
    SentryCtrlCommand sentry;
    // 非零指令编号。
    sentry.command_id = 7;
    // 验证 command_id 字段。
    CheckRoundTrip(sentry, "SentryCtrlCommand 往返");
}

// 使用手工构造的 protobuf wire 字节验证下行字段映射、嵌套/repeated、默认值与错误处理。
void TestDownstreamDecode() {
    // 使用具体下行结构。
    using namespace rm2027;

    // Event: event_id=9, param="2,4"
    const std::string event_payload("\x08\x09\x12\x03" "2,4", 7);
    // 保存解析错误。
    std::string error;
    // 接收 Event 解码消息。
    auto event_message =
            // 按 Event 类型解析样本。
            rm2027::internal::DecodeMessage(MessageType::Event, event_payload, error);
    // 转型为 Event 以检查字段。
    auto *event = dynamic_cast<Event *>(event_message.get());
    // 断言两个字段的编号、varint 和 length-delimited 解码均正确。
    Check(event != nullptr && event->event_id == 9 && event->param == "2,4", "Event 解码");
    // 只有解码成功才检查 JSON。
    if (event != nullptr) {
        // 生成 Event 字段 JSON。
        const std::string json = rm2027::internal::FieldsToJson(*event);
        // JSON 必须包含无空格的 event_id 数值片段。
        Check(json.find("\"event_id\":9") != std::string::npos, "Event JSON id");
        // param 必须作为 JSON 字符串输出且保留逗号。
        Check(json.find("\"param\":\"2,4\"") != std::string::npos, "Event JSON param");
    }

    // Event: 带引号/换行，验证 JSON 转义。
    const std::string escaped_payload("\x08\x01\x12\x04\"\n\\x", 8);
    // 接收转义样本的解码结果。
    auto escaped_message =
            // 解析含特殊字符的 Event。
            rm2027::internal::DecodeMessage(MessageType::Event, escaped_payload, error);
    // 解析成功才生成 JSON。
    if (escaped_message) {
        // 执行 JSON 转义。
        const std::string json = rm2027::internal::FieldsToJson(*escaped_message);
        // 输出必须包含 \"、\n、\\ 三类转义，避免破坏 JSON 字符串。
        Check(json.find("\\\"\\n\\\\x") != std::string::npos, "Event JSON 转义");
    // 样本解析失败时不能静默跳过转义断言。
    } else {
        // 显式记录失败，保证该测试点总被执行。
        Check(false, "Event 转义样本解码");
    }

    // GameStatus: current_round=1, red_score=100
    const std::string game_payload("\x08\x01\x18\x64", 4);
    // 接收 GameStatus 解码结果。
    auto game_message =
            // 解析比赛状态样本。
            rm2027::internal::DecodeMessage(MessageType::GameStatus, game_payload, error);
    // 转型检查 GameStatus。
    auto *game = dynamic_cast<GameStatus *>(game_message.get());
    // 当前局数和红队比分必须按各自字段编号还原。
    Check(game != nullptr && game->current_round == 1 && game->red_score == 100,
          // 失败说明。
          "GameStatus 解码");

    // 空负载是合法的 proto3 消息，应得到默认值。
    auto empty_message = rm2027::internal::DecodeMessage(MessageType::GameStatus, "", error);
    // 空负载不应被当作解析错误；字段保持默认值。
    Check(empty_message != nullptr, "空 GameStatus 可解码");

    // 非法 wire type：应失败而不是崩溃。
    const std::string invalid_payload("\xff\xff\xff", 3);
    // 解码必须返回空 unique_ptr。
    Check(rm2027::internal::DecodeMessage(MessageType::GameStatus, invalid_payload, error) ==
                  // 与 nullptr 比较。
                  nullptr,
          // 失败说明。
          "非法负载被拒绝");

    // GlobalUnitStatus: field 11（packed repeated）两个 400。
    const std::string unit_payload("\x5a\x04\x90\x03\x90\x03", 6);
    // 接收 GlobalUnitStatus。
    auto unit_message =
            // 解析 packed repeated 字段。
            rm2027::internal::DecodeMessage(MessageType::GlobalUnitStatus, unit_payload, error);
    // 转型检查全局单位状态。
    auto *unit = dynamic_cast<GlobalUnitStatus *>(unit_message.get());
    // 必须解出两个元素。
    Check(unit != nullptr && unit->robot_health.size() == 2 &&
                  // 两个 400 的值和顺序均正确。
                  unit->robot_health[0] == 400 && unit->robot_health[1] == 400,
          // 失败说明。
          "GlobalUnitStatus packed 解码");
    // 解码成功才检查数组 JSON。
    if (unit != nullptr) {
        // 生成全局状态 JSON。
        const std::string json = rm2027::internal::FieldsToJson(*unit);
        // repeated 字段必须输出为逗号分隔的 JSON 数组。
        Check(json.find("\"robot_health\":[400,400]") != std::string::npos,
              // 失败说明。
              "GlobalUnitStatus JSON 数组");
    }

    // RadarInfoToClient: 一条嵌套记录 (x=10,y=20,highlight=1)。
    const std::string radar_payload("\x0a\x06\x08\x0a\x10\x14\x18\x01", 8);
    // 接收 RadarInfoToClient。
    auto radar_message =
            // 解析嵌套 repeated 雷达记录。
            rm2027::internal::DecodeMessage(MessageType::RadarInfoToClient, radar_payload, error);
    // 转型检查雷达消息。
    auto *radar = dynamic_cast<RadarInfoToClient *>(radar_message.get());
    // 必须得到一条记录。
    Check(radar != nullptr && radar->robots_info.size() == 1 &&
                  // X 坐标正确。
                  radar->robots_info[0].target_pos_x == 10 &&
                  // Y 坐标正确。
                  radar->robots_info[0].target_pos_y == 20 &&
                  // 高亮字段正确，验证嵌套字段编号没有错位。
                  radar->robots_info[0].is_high_light == 1,
          // 失败说明。
          "RadarInfoToClient 解码");
    // 解码成功才检查 JSON。
    if (radar != nullptr) {
        // 生成雷达 JSON。
        const std::string json = rm2027::internal::FieldsToJson(*radar);
        // 嵌套记录的 X 坐标应出现在 JSON 中。
        Check(json.find("\"target_pos_x\":10") != std::string::npos, "Radar JSON");
    }
}

// 覆盖 C ABI 参数校验、错误码、初始快照、回调注册与客户端生命周期；不依赖真实 broker。
void TestCAbiRobustness() {
    // host 是必填项，NULL 必须创建失败。
    Check(rm_client_new(nullptr, "1", "unit", 1) == nullptr, "C ABI host 为空返回 NULL");

    // 端口 1 预期连接失败但不影响句柄创建；使用本机地址避免外部网络依赖。
    rm2027_client *client = rm_client_new("127.0.0.1", "1", "sdk_unit", 1);
    // 合法参数应返回非空句柄。
    Check(client != nullptr, "C ABI 创建客户端");
    // 创建失败时不能继续调用。
    if (client == nullptr) {
        // 提前结束本测试；失败已记录。
        return;
    }

    // NULL topic 必须返回 INVALID_ARG 而不是崩溃。
    Check(rm_client_send_json(client, nullptr, "{}") == RM2027_ERR_INVALID_ARG, "C ABI topic 为空");
    // NULL JSON 同样返回 INVALID_ARG。
    Check(rm_client_send_json(client, "CommonCommand", nullptr) == RM2027_ERR_INVALID_ARG,
          // 失败说明。
          "C ABI json 为空");
    // 未登记 topic 返回 UNKNOWN_TOPIC。
    Check(rm_client_send_json(client, "NoSuchTopic", "{}") == RM2027_ERR_UNKNOWN_TOPIC,
          // 失败说明。
          "C ABI 未知 topic");
    // 已登记的下行消息不能通过上行发送接口。
    Check(rm_client_send_json(client, "GameStatus", "{}") == RM2027_ERR_UNSUPPORTED,
          // 失败说明。
          "C ABI 下行 topic 不能发送");
    // 语法错误 JSON 返回 INVALID_JSON。
    Check(rm_client_send_json(client, "CommonCommand", "{bad") == RM2027_ERR_INVALID_JSON,
          // 失败说明。
          "C ABI 非法 JSON");
    // 未知字段必须被白名单拒绝。
    Check(rm_client_send_json(client, "CommonCommand", "{\"bogus\":1}") ==
                  // 字段类型错误也归入 INVALID_JSON。
                  RM2027_ERR_INVALID_JSON,
          // 失败说明。
          "C ABI 未知字段");
    // 字符串不能作为 uint32 字段，验证类型校验。
    Check(rm_client_send_json(client, "CommonCommand", "{\"cmd_type\":\"x\"}") ==
                  // 字段类型错误也归入 INVALID_JSON。
                  RM2027_ERR_INVALID_JSON,
          // 失败说明。
          "C ABI 字段类型错误");
    // 合法字段在未连接时发送失败。
    Check(rm_client_send_json(client, "CommonCommand", "{\"cmd_type\":1,\"param\":10}") ==
                  // 当前实现将 send false 映射为 NOT_CONNECTED。
                  RM2027_ERR_NOT_CONNECTED,
          // 失败说明。
          "C ABI 未连接发送");
    // 失败后必须能取到非空错误 C 字符串。
    Check(rm_client_last_error(client) != nullptr && rm_client_last_error(client)[0] != '\0',
          // 失败说明。
          "C ABI last_error 非空");

    // 未启动且未收到消息时计数为零。
    Check(rm_client_message_count(client) == 0ULL, "C ABI 初始计数为 0");
    // 初始 topic 必须是空 C 字符串。
    Check(std::strcmp(rm_client_message_name(client), "") == 0, "C ABI 初始消息名为空");
    // 初始字段快照必须是合法空 JSON 对象。
    Check(std::strcmp(rm_client_message_fields_json(client), "{}") == 0, "C ABI 初始字段 JSON");

    // 取消注册应安全，user 也为空。
    rm_client_set_message_cb(client, nullptr, nullptr);
    // 空句柄注册/取消回调应直接返回而不崩溃。
    rm_client_set_message_cb(nullptr, nullptr, nullptr);

    // 启动 IO 线程本身应成功，即使 broker 不可达。
    Check(rm_client_start(client) == RM2027_OK, "C ABI start");
    // 短暂等待后台进入连接/退避路径，增加停止操作覆盖异步状态的机会。
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    // stop 应唤醒 IO 并回收线程。
    Check(rm_client_stop(client) == RM2027_OK, "C ABI stop 第一次");
    // 重复 stop 必须幂等返回 OK。
    Check(rm_client_stop(client) == RM2027_OK, "C ABI stop 第二次");
    // C++ Client 支持 stop 后重新创建 io_context 并启动。
    Check(rm_client_start(client) == RM2027_OK, "C ABI 重启");
    // 再次停止重启后的实例应成功。
    Check(rm_client_stop(client) == RM2027_OK, "C ABI 再次停止");

    // 销毁句柄并释放 SDK 客户端。
    rm_client_destroy(client);
    // 重复销毁/空指针安全
    rm_client_destroy(nullptr);

    // 空句柄 stop 返回 INVALID_ARG。
    Check(rm_client_stop(nullptr) == RM2027_ERR_INVALID_ARG, "C ABI stop(NULL)");
}

// 直接验证 C++ Client 的重复 start/stop 与移动后空实现之外的基本生命周期。
void TestClientLifecycle() {
    // 创建连接选项。
    rm2027::Client::Options options;
    // 仅使用本机地址。
    options.host = "127.0.0.1";
    // 不可用端口，避免依赖真实 broker。
    options.port = "1";
    // 设置独立 client id。
    options.client_id = "sdk_lifecycle";

    // 构造客户端但不启动。
    rm2027::Client client(options);
    // 注册类型回调，验证模板注册路径；回调不做任何事。
    client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus>) {});
    // 重复 start 应被 running.exchange 识别并直接返回。
    client.start();
    // 重复 start 无副作用
    client.start();
    // 启动后运行标志为 true。
    Check(client.is_running(), "Client 启动");
    // 重复 stop 应安全。
    client.stop();
    // 重复 stop 应安全。
    client.stop();
    // 停止后运行标志为 false。
    Check(!client.is_running(), "Client 停止");
    // 空 unique_ptr 必须返回 false，不能解引用。
    Check(!client.send(nullptr), "Client 发送空消息失败");
}

}  // namespace

// 按顺序执行全部测试组；每组内部记录失败但不抛出。
int main() {
    // topic 与方向映射。
    TestTopicMapping();
    // 上行字段与序列化往返。
    TestUpstreamRoundTrip();
    // 下行 wire 解码与 JSON。
    TestDownstreamDecode();
    // C ABI 参数、错误码与启停。
    TestCAbiRobustness();
    // C++ 客户端生命周期。
    TestClientLifecycle();

    // 输出汇总，供 CTest 日志与人工诊断。
    std::cout << "[sdk_test] " << g_checks << " checks, " << g_failures << " failed\n";
    // 全部断言通过返回 0，否则返回 1。
    return g_failures == 0 ? 0 : 1;
}
