// test_main.cpp：单元测试入口——按固定顺序调用各用例并汇总结果。
//
// 各用例已按主题拆到 test_ui_text / test_identity / test_referee / test_publish_gate，
// 断言与计数在 test_support.hpp；新增用例时只需在此声明并调用。
#include "test_support.hpp"

namespace robo_test {

void TestPayloadLayout();
void TestPublishThrottle();
void TestEventText();
void TestToastLevels();
void TestRobotIdMapping();
void TestCommanderLoginSlot();
void TestIntegerParsing();
void TestRefereeFrame();
void TestControllerInput();
void TestOutgoingValidator();
void TestReconnectBackoff();
void TestEventDedup();
void TestRadarWireFormats();
void TestMessageMetadata();
void TestPublishCommandGate();

}  // namespace robo_test

/**
 * @brief 按固定顺序跑完全部用例并汇报。
 * @return 0 表示全部通过，1 表示至少一条失败（CTest 据此判定）。
 */
int main() {
    robo_test::TestPayloadLayout();
    robo_test::TestPublishThrottle();
    robo_test::TestEventText();
    robo_test::TestToastLevels();
    robo_test::TestRobotIdMapping();
    robo_test::TestCommanderLoginSlot();
    robo_test::TestIntegerParsing();
    robo_test::TestRefereeFrame();
    robo_test::TestControllerInput();
    robo_test::TestOutgoingValidator();
    robo_test::TestReconnectBackoff();
    robo_test::TestEventDedup();
    robo_test::TestRadarWireFormats();
    robo_test::TestMessageMetadata();
    robo_test::TestPublishCommandGate();

    std::printf("%d checks, %d failed\n", robo_test::g_checks, robo_test::g_failed);
    return robo_test::g_failed == 0 ? 0 : 1;
}
