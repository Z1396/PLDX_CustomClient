// test_support.hpp：单元测试共享的断言与计数。
//
// 测试拆成多个翻译单元后，断言函数与通过/失败计数改为 inline，
// 保证整个测试可执行里只有一份计数状态。
#pragma once

#include <cstdio>
#include <string>

namespace robo_test {

// 全局计数：断言总数与失败数。单线程执行，无需原子量。
inline int g_failed = 0;
inline int g_checks = 0;

/**
 * @brief 布尔断言。
 * @note 思路：无论成功与否都累加 g_checks，失败时打印 FAIL 与用例名并累加 g_failed，不中断后续用例，便于一次跑完看到所有回归。
 */
inline void Check(bool ok, const char *what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL  %s\n", what);
    }
}

/**
 * @brief 整数断言，失败时同时打印期望值与实际值。
 * @note 参数：统一收窄成 long long，避免 uint16/int/uint64 混用时的重载歧义。
 */
inline void CheckEq(long long actual, long long expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s (expected %lld, got %lld)\n", what, expected, actual);
    }
}

/**
 * @brief 字符串断言，失败时分两行打印期望与实际（便于看中文文案差异）。
 */
inline void CheckStr(const std::string &actual, const std::string &expected, const char *what) {
    ++g_checks;
    if (actual != expected) {
        ++g_failed;
        std::printf("FAIL  %s\n        expected: %s\n        actual  : %s\n", what, expected.c_str(), actual.c_str());
    }
}


}  // namespace robo_test
