// present_timestamp_test.cpp：呈现模式回退链与 GPU timestamp 换算的纯函数测试。
//
// 测试策略：不创建 Vulkan 设备或交换链，直接验证配置字符串解析、回退链端点、
// timestamp 周期/符号边界、查询池容量、环形索引多圈回绕，以及零拷贝状态文案。
#include "platform/gpu_timestamps.hpp"  // GPU timestamp 毫秒换算与查询池数量规则。
#include "platform/present_config.hpp"  // 呈现模式解析与回退链。
#include "platform/ring_index_policy.hpp"  // 视频环形队列索引推进与容量合法性。
#include "video/zero_copy_status.hpp"   // 零拷贝策略解析和 CPU 回退状态。

#include <cstdio>  // 断言输出及最终统计。

// 顺序执行各纯函数边界检查，任一失败最终返回 1。
int main() {
    // 使用 RoboGo 顶层命名空间，简化后续类型引用。
    using namespace RoboGo;
    int checks = 0;    // 本函数内断言总数。
    int failures = 0;  // 失败数。
    // 记录并断言单个检查点：失败时打印失败项并累计失败数。
    const auto check = [&](bool condition, const char *what) {
        ++checks;  // 每条调用都计数。
        // 条件不成立时记为失败。
        if (!condition) {
            ++failures;                     // 条件为 false 时累计失败。
            std::printf("FAIL %s\n", what);  // 打印失败检查点。
        }
    };

    platform::PresentModePreference mode;  // 输出参数，由解析函数写入。
    // 校验 fifo 解析结果。
    check(platform::ParsePresentMode("fifo", mode) &&
              // 条件续行：Fifo 偏好映射为 Fifo。
              mode == platform::PresentModePreference::Fifo,
          "parse fifo");  // fifo 必须解析为 Fifo。
    // 校验 fifo_relaxed 解析结果。
    check(platform::ParsePresentMode("fifo_relaxed", mode) &&
              // 条件续行：FifoRelaxed 偏好映射为 Fifo。
              mode == platform::PresentModePreference::FifoRelaxed,
          "parse fifo relaxed");  // fifo_relaxed 必须保留独立偏好。
    // 校验 mailbox 解析结果。
    check(platform::ParsePresentMode("mailbox", mode) &&
              // 条件续行：Mailbox 偏好映射为 Mailbox。
              mode == platform::PresentModePreference::Mailbox,
          "parse mailbox");  // mailbox 解析。
    // 校验 immediate 解析结果。
    check(platform::ParsePresentMode("immediate", mode) &&
              // 条件续行：Immediate 偏好映射为 Immediate。
              mode == platform::PresentModePreference::Immediate,
          "parse immediate");  // immediate 解析。
    check(!platform::ParsePresentMode("vsync", mode), "invalid present rejected");  // 旧名称 vsync 不是合法配置值。

    // 生成 mailbox 的回退链并校验首尾端点。
    const auto mailbox_chain = platform::PresentModeFallbackChain(
            platform::PresentModePreference::Mailbox);  // 生成 mailbox 不可用时的有序回退链。
    // 首选 mailbox，最终兜底必须为 fifo。
    check(mailbox_chain[0] == platform::PresentModePreference::Mailbox &&
              // 条件续行：mailbox 不可用时退化为 Fifo。
              mailbox_chain[2] == platform::PresentModePreference::Fifo,
          "mailbox falls back to fifo");  // 首选必须是 mailbox，最终兜底必须是必然支持的 fifo。
    // 生成 immediate 的回退链并校验首尾端点。
    const auto immediate_chain = platform::PresentModeFallbackChain(
            platform::PresentModePreference::Immediate);  // 生成 immediate 的回退链。
    // 首选 immediate，最终兜底必须为 fifo。
    check(immediate_chain[0] == platform::PresentModePreference::Immediate &&
              // 条件续行：immediate 不可用时退化为 Fifo。
              immediate_chain[2] == platform::PresentModePreference::Fifo,
          "immediate falls back to fifo");  // immediate 同样必须以 fifo 收尾。

    // 校验纳秒到毫秒的基础换算。
    check(platform::TimestampTicksToMilliseconds(0, 1'000'000, 1.0f) == 1.0,
          "timestamp ns to ms");  // 1,000,000ns 应换算为 1ms。
    // 校验 timestampPeriod 参与换算。
    check(platform::TimestampTicksToMilliseconds(100, 200, 2.0f) == 0.0002,
          "timestamp period applied");  // 差值 100 ticks × 2ns/tick 得 200ns，再换算为 0.0002ms。
    // 结束早于开始应返回负值表示无效。
    check(platform::TimestampTicksToMilliseconds(200, 100, 1.0f) < 0.0,
          "reversed timestamp invalid");  // 结束早于开始表示无效时间区间，应返回负值。
    // period 为 0 时不可除，应返回无效值。
    check(platform::TimestampTicksToMilliseconds(0, 100, 0.0f) < 0.0,
          "zero period unavailable");  // period 为 0 时不能做除法，应报告无效。
    check(platform::QueryPoolCount(4) == 16, "query pool count");  // 每帧 upload/render 各需 begin/end，共 4 个查询，4 帧需 16 个。

    // 对 3~6 的每种环形容量分别验证索引回绕。
    for (std::size_t capacity = 3; capacity <= 6; ++capacity) {
        std::size_t index = 0;  // 每个容量都从槽位 0 开始。
        // 连续推进三整圈，检查每一步都在范围内。
        for (std::size_t step = 0; step < capacity * 3; ++step) {
            index = platform::NextVideoRingIndex(index, capacity);  // 连续推进三整圈。
            check(index < capacity, "ring index stays in bounds");  // 任何一步都不得越界。
        }
        check(index == 0, "ring wraps to zero after full cycles");  // 三整圈后必须回到 0。
        check(platform::ValidVideoRingCapacity(capacity), "valid ring capacity");  // 3~6 都是允许的池容量。
    }
    // 容量 2 与 7 均非法，必须被拒绝。
    check(!platform::ValidVideoRingCapacity(2) && !platform::ValidVideoRingCapacity(7),
          "invalid ring capacity rejected");  // 下限以下和上限以上都必须拒绝。

    video::ZeroCopyPolicy zero_copy = video::ZeroCopyPolicy::Off;  // 初始为 Off，验证解析会实际改写输出。
    // 校验 zero_copy=auto 解析。
    check(video::ParseZeroCopyPolicy("auto", zero_copy) &&
              // 条件续行：Auto 零拷贝策略解析。
              zero_copy == video::ZeroCopyPolicy::Auto,
          "zero copy auto parsed");  // auto 合法。
    // 校验 zero_copy=off 解析。
    check(video::ParseZeroCopyPolicy("off", zero_copy) &&
              // 条件续行：Off 零拷贝策略解析。
              zero_copy == video::ZeroCopyPolicy::Off,
          "zero copy off parsed");  // off 合法。
    // 校验 zero_copy=on 解析。
    check(video::ParseZeroCopyPolicy("on", zero_copy) &&
              // 条件续行：On 零拷贝策略解析。
              zero_copy == video::ZeroCopyPolicy::On,
          "zero copy on parsed");  // on 合法。
    // 非法枚举文本应被拒绝。
    check(!video::ParseZeroCopyPolicy("enabled", zero_copy),
          "invalid zero copy policy rejected");  // enabled 不是受支持的枚举文本。
    // 校验无零拷贝能力时三种策略各自的 CPU 回退原因文案。
    check(video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::Off) == "cpu:off" &&
              // 条件续行：On 策略回退状态为 import 不可用。
              video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::On) ==
                  // 续行：期望状态字符串。
                  "cpu:import-unavailable-requested" &&
              // 条件续行：Auto 策略回退状态为无 Vulkan 导入。
              video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::Auto) ==
                  // 续行：期望状态字符串。
                  "cpu:no-vulkan-import",
          "unsupported zero copy always reports CPU fallback");  // 三种策略在无零拷贝能力时必须给出各自明确的 CPU 回退原因。

    std::printf("present_timestamp: %d checks, %d failed\n", checks, failures);  // 输出统计。
    return failures == 0 ? 0 : 1;  // 任一失败返回非 0。
}
