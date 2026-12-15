// present_timestamp_test.cpp：呈现模式回退链与 GPU timestamp 换算的纯函数测试。
#include "platform/gpu_timestamps.hpp"
#include "platform/present_config.hpp"
#include "platform/ring_index_policy.hpp"
#include "video/zero_copy_status.hpp"

#include <cstdio>

int main() {
    using namespace RoboGo;
    int checks = 0;
    int failures = 0;
    const auto check = [&](bool condition, const char *what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::printf("FAIL %s\n", what);
        }
    };

    platform::PresentModePreference mode;
    check(platform::ParsePresentMode("fifo", mode) &&
              mode == platform::PresentModePreference::Fifo,
          "parse fifo");
    check(platform::ParsePresentMode("fifo_relaxed", mode) &&
              mode == platform::PresentModePreference::FifoRelaxed,
          "parse fifo relaxed");
    check(platform::ParsePresentMode("mailbox", mode) &&
              mode == platform::PresentModePreference::Mailbox,
          "parse mailbox");
    check(platform::ParsePresentMode("immediate", mode) &&
              mode == platform::PresentModePreference::Immediate,
          "parse immediate");
    check(!platform::ParsePresentMode("vsync", mode), "invalid present rejected");

    const auto mailbox_chain = platform::PresentModeFallbackChain(
            platform::PresentModePreference::Mailbox);
    check(mailbox_chain[0] == platform::PresentModePreference::Mailbox &&
              mailbox_chain[2] == platform::PresentModePreference::Fifo,
          "mailbox falls back to fifo");
    const auto immediate_chain = platform::PresentModeFallbackChain(
            platform::PresentModePreference::Immediate);
    check(immediate_chain[0] == platform::PresentModePreference::Immediate &&
              immediate_chain[2] == platform::PresentModePreference::Fifo,
          "immediate falls back to fifo");

    check(platform::TimestampTicksToMilliseconds(0, 1'000'000, 1.0f) == 1.0,
          "timestamp ns to ms");
    check(platform::TimestampTicksToMilliseconds(100, 200, 2.0f) == 0.0002,
          "timestamp period applied");
    check(platform::TimestampTicksToMilliseconds(200, 100, 1.0f) < 0.0,
          "reversed timestamp invalid");
    check(platform::TimestampTicksToMilliseconds(0, 100, 0.0f) < 0.0,
          "zero period unavailable");
    check(platform::QueryPoolCount(4) == 16, "query pool count");

    for (std::size_t capacity = 3; capacity <= 6; ++capacity) {
        std::size_t index = 0;
        for (std::size_t step = 0; step < capacity * 3; ++step) {
            index = platform::NextVideoRingIndex(index, capacity);
            check(index < capacity, "ring index stays in bounds");
        }
        check(index == 0, "ring wraps to zero after full cycles");
        check(platform::ValidVideoRingCapacity(capacity), "valid ring capacity");
    }
    check(!platform::ValidVideoRingCapacity(2) && !platform::ValidVideoRingCapacity(7),
          "invalid ring capacity rejected");

    video::ZeroCopyPolicy zero_copy = video::ZeroCopyPolicy::Off;
    check(video::ParseZeroCopyPolicy("auto", zero_copy) &&
              zero_copy == video::ZeroCopyPolicy::Auto,
          "zero copy auto parsed");
    check(video::ParseZeroCopyPolicy("off", zero_copy) &&
              zero_copy == video::ZeroCopyPolicy::Off,
          "zero copy off parsed");
    check(video::ParseZeroCopyPolicy("on", zero_copy) &&
              zero_copy == video::ZeroCopyPolicy::On,
          "zero copy on parsed");
    check(!video::ParseZeroCopyPolicy("enabled", zero_copy),
          "invalid zero copy policy rejected");
    check(video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::Off) == "cpu:off" &&
              video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::On) ==
                  "cpu:import-unavailable-requested" &&
              video::ZeroCopyFallbackStatus(video::ZeroCopyPolicy::Auto) ==
                  "cpu:no-vulkan-import",
          "unsupported zero copy always reports CPU fallback");

    std::printf("present_timestamp: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
