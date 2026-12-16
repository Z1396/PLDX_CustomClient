// video_flow_policy_test.cpp：转换前丢帧水位与上传等待三态的边界测试。
//
// 测试策略：直接调用无副作用的策略函数，覆盖水位 0、低于/等于/高于阈值，
// 以及上传成功、超时、设备错误和不支持四条路径；不创建解码器或 GPU 资源。
#include "app/video_flow_policy.hpp"  // 被测的丢帧与上传等待分类策略。

#include <cstdio>  // 输出失败信息和最终统计。

namespace {
int checks = 0;    // 本文件执行的断言总数。
int failures = 0;  // 失败断言数，main 据此返回退出码。

// 布尔断言：累计检查并在失败时打印原因，不中断后续边界用例。
void Check(bool condition, const char *what) {
    ++checks;  // 每条断言都计入总数。
    // 条件不成立时累计失败并输出检查点。
    if (!condition) {
        ++failures;                     // 仅条件为 false 时增加失败数。
        std::printf("FAIL %s\n", what);  // 打印失败检查点，便于定位。
    }
}
}  // namespace

// 依次验证丢帧水位和上传等待分类，最后向 CTest 汇报结果。
int main() {
    using RoboGo::app::ClassifyUploadWait;       // 上传等待结果分类函数。
    using RoboGo::app::ShouldDropBeforeConvert;  // 转换前丢帧判定函数。
    using RoboGo::app::UploadWaitResult;         // 分类结果枚举。

    Check(!ShouldDropBeforeConvert(0, 2), "empty queue converts");       // 空队列不能误丢帧。
    Check(!ShouldDropBeforeConvert(1, 2), "below watermark converts");   // 低于水位继续转换。
    Check(ShouldDropBeforeConvert(2, 2), "at watermark drops before convert");  // 恰好到水位即丢弃。
    Check(ShouldDropBeforeConvert(3, 2), "above watermark drops before convert");  // 超过水位必须丢弃。
    Check(!ShouldDropBeforeConvert(1, 0), "zero watermark disables early drop");  // 0 是关闭策略的合法配置。

    Check(ClassifyUploadWait(0, true) == UploadWaitResult::Ready, "success ready");  // 等待成功映射为 Ready。
    Check(ClassifyUploadWait(2, true) == UploadWaitResult::Timeout, "timeout classified");  // 超时不能误报为成功。
    // 校验设备错误被独立分类而非超时。
    Check(ClassifyUploadWait(1, true) == UploadWaitResult::DeviceError,
          "device error not swallowed as timeout");  // 设备错误必须与超时区分。
    // 校验不支持 timeline 时走 NotSupported 分支。
    Check(ClassifyUploadWait(0, false) == UploadWaitResult::NotSupported,
          "fence path bypasses timeline wait");  // 不支持 timeline 等待时走独立的 NotSupported 分支。

    std::printf("video_flow_policy: %d checks, %d failed\n", checks, failures);  // 输出本文件汇总。
    return failures == 0 ? 0 : 1;  // 全部通过返回 0，否则返回 1。
}
