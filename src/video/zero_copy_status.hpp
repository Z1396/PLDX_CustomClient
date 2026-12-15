// zero_copy_status.hpp：零拷贝策略与状态文本的纯函数。
#pragma once

#include <string_view>

namespace RoboGo::video {

enum class ZeroCopyPolicy {
    Auto,
    Off,
    On,
};

[[nodiscard]] inline bool ParseZeroCopyPolicy(const std::string_view text,
                                              ZeroCopyPolicy &policy) {
    if (text == "auto") { policy = ZeroCopyPolicy::Auto; return true; }
    if (text == "off") { policy = ZeroCopyPolicy::Off; return true; }
    if (text == "on") { policy = ZeroCopyPolicy::On; return true; }
    return false;
}

// 当前构建没有 GPU 帧导入器。auto/on 都必须回退 CPU，并保留真实原因；
// 只有实际导入路径成功后才允许发布 active 状态。
[[nodiscard]] inline std::string_view ZeroCopyFallbackStatus(const ZeroCopyPolicy policy) {
    switch (policy) {
        case ZeroCopyPolicy::Off: return "cpu:off";
        case ZeroCopyPolicy::On: return "cpu:import-unavailable-requested";
        case ZeroCopyPolicy::Auto:
        default: return "cpu:no-vulkan-import";
    }
}

}  // namespace RoboGo::video
