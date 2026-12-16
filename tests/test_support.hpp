// test_support.hpp：单元测试共享的断言与计数。
//
// 测试拆成多个翻译单元后，断言函数与通过/失败计数改为 inline，
// 保证整个测试可执行里只有一份计数状态。
// 线程模型：测试均在单线程内顺序执行，因此两个计数器不需要 atomic。
#pragma once

// std::printf：失败时输出断言信息。
#include <cstdio>
// std::string：字符串断言的参数类型。
#include <string>

// 测试公共工具命名空间，避免与业务代码符号冲突。
namespace robo_test {

// 全局计数：断言总数与失败数。单线程执行，无需原子量。
// inline 变量保证多个 TU 包含本头后仍共享同一实体（C++17 起）。
inline int g_failed = 0;  // 失败断言数，main 据此决定退出码。
inline int g_checks = 0;  // 已执行断言数，用于输出总检查量。

/**
 * @brief 布尔断言。
 * @param ok 实际条件；true 表示通过。
 * @param what 失败时打印的用例说明。
 * @note 无论成功与否都累加 g_checks，失败时打印 FAIL 与用例名并累加 g_failed，
 *       不中断后续用例，便于一次跑完看到所有回归。
 */
inline void Check(bool ok, const char *what) {
    // 每调用一次代表执行了一条检查。
    ++g_checks;
    // 只有条件为 false 才记录失败。
    if (!ok) {
        // 失败数 +1，最终 main 据此返回非 0。
        ++g_failed;
        // 输出失败用例名，便于直接定位。
        std::printf("FAIL  %s\n", what);
    }
}

/**
 * @brief 整数断言，失败时同时打印期望值与实际值。
 * @param actual 实际值。
 * @param expected 期望值。
 * @param what 用例说明。
 * @note 参数统一收窄成 long long，避免 uint16/int/uint64 混用时的重载歧义；
 *       测试数据均在 long long 安全范围内。
 */
inline void CheckEq(long long actual, long long expected, const char *what) {
    // 与 Check 相同，先累计检查总数。
    ++g_checks;
    // 比较实际值与期望值。
    if (actual != expected) {
        // 记录失败。
        ++g_failed;
        // 按“期望值/实际值”顺序输出，和函数参数顺序保持一致。
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);
    }
}

/**
 * @brief 字符串断言，失败时分两行打印期望与实际（便于看中文文案差异）。
 * @param actual 程序实际生成的字符串。
 * @param expected 测试期望的字符串。
 * @param what 用例说明。
 */
inline void CheckStr(const std::string &actual, const std::string &expected, const char *what) {
    // 累计检查数。
    ++g_checks;
    // std::string 逐字符比较，区分大小写与空白。
    if (actual != expected) {
        // 记录失败数。
        ++g_failed;
        // 分别打印期望与实际，避免只看到“不相等”却无法定位文案差异。
        std::printf("FAIL  %s\n        expected: %s\n        actual  : %s\n", what, expected.c_str(), actual.c_str());
    }
}


}  // namespace robo_test
