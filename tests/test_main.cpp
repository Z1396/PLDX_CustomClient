// test_main.cpp：单元测试入口——按固定顺序调用各用例并汇总结果。
//
// 测试策略：各用例分布在多个翻译单元中，共用 test_support.hpp 的 inline 计数；
// 本文件只负责前置声明、顺序调度和最终退出码，不包含具体业务断言。
// 各用例已按主题拆到 test_ui_text / test_identity / test_referee / test_publish_gate，
// 断言与计数在 test_support.hpp；新增用例时只需在此声明并调用。
#include "test_support.hpp"  // 共享断言计数 g_checks/g_failed 与输出工具。

namespace robo_test {

// 以下定义位于其他测试 TU；前置声明保持轻量，避免引入业务头文件和额外依赖。
void TestPayloadLayout();       // CustomControl 私有载荷字节布局。
void TestEventText();           // 事件中文文案、级别和未知事件兜底。
void TestToastLevels();         // 顶部提示的分级与过滤。
void TestRobotIdMapping();      // robot_id 名称和红蓝阵营映射。
void TestCommanderLoginSlot();  // 指挥手登录槽位约定。
void TestIntegerParsing();      // 整数解析正常值与错误分类。
void TestRefereeFrame();        // 裁判帧 CRC、组帧、半包与重同步。
void TestControllerInput();     // 手柄解码、按键映射和摇杆边界。
void TestOutgoingValidator();   // 下行协议字段长度与数量上限。
void TestReconnectBackoff();    // MQTT 重连退避曲线和上限。
void TestEventDedup();          // 事件去重时间窗与环形容量。
void TestRadarWireFormats();    // 雷达 nested/flat 编解码及非法输入。
void TestMessageMetadata();     // 32 条消息元数据和订阅契约。
void TestPublishCommandGate();  // 唯一发布出口的校验门禁。

}  // namespace robo_test

/**
 * @brief 按固定顺序跑完全部用例并汇报。
 * @return 0 表示全部通过，1 表示至少一条失败（CTest 据此判定）。
 */
int main() {
    robo_test::TestPayloadLayout();       // 先验证最基础的私有协议字节布局。
    robo_test::TestEventText();           // 验证事件文案与级别。
    robo_test::TestToastLevels();         // 验证 toast 入队过滤。
    robo_test::TestRobotIdMapping();      // 验证 robot_id 映射。
    robo_test::TestCommanderLoginSlot();  // 验证登录槽位。
    robo_test::TestIntegerParsing();      // 验证通用数字解析。
    robo_test::TestRefereeFrame();        // 验证裁判系统串口协议。
    robo_test::TestControllerInput();     // 验证手柄输入。
    robo_test::TestOutgoingValidator();   // 验证下行消息边界。
    robo_test::TestReconnectBackoff();    // 验证断线重连退避。
    robo_test::TestEventDedup();          // 验证事件去重。
    robo_test::TestRadarWireFormats();    // 验证两种雷达线格式。
    robo_test::TestMessageMetadata();     // 验证消息表与订阅元数据。
    robo_test::TestPublishCommandGate();  // 最后验证所有发布都经过同一门禁。

    std::printf("%d checks, %d failed\n", robo_test::g_checks, robo_test::g_failed);  // 输出跨 TU 累计结果。
    return robo_test::g_failed == 0 ? 0 : 1;  // 任一用例失败都会让 CTest 失败。
}
