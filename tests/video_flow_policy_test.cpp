// video_flow_policy_test.cpp：转换前丢帧水位与上传等待三态的边界测试。
#include "app/video_flow_policy.hpp"

#include <cstdio>

namespace {
int checks = 0;
int failures = 0;

void Check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}
}  // namespace

int main() {
    using RoboGo::app::ClassifyUploadWait;
    using RoboGo::app::ShouldDropBeforeConvert;
    using RoboGo::app::UploadWaitResult;

    Check(!ShouldDropBeforeConvert(0, 2), "empty queue converts");
    Check(!ShouldDropBeforeConvert(1, 2), "below watermark converts");
    Check(ShouldDropBeforeConvert(2, 2), "at watermark drops before convert");
    Check(ShouldDropBeforeConvert(3, 2), "above watermark drops before convert");
    Check(!ShouldDropBeforeConvert(1, 0), "zero watermark disables early drop");

    Check(ClassifyUploadWait(0, true) == UploadWaitResult::Ready, "success ready");
    Check(ClassifyUploadWait(2, true) == UploadWaitResult::Timeout, "timeout classified");
    Check(ClassifyUploadWait(1, true) == UploadWaitResult::DeviceError,
          "device error not swallowed as timeout");
    Check(ClassifyUploadWait(0, false) == UploadWaitResult::NotSupported,
          "fence path bypasses timeline wait");

    std::printf("video_flow_policy: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
