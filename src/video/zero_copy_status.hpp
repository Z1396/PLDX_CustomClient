// zero_copy_status.hpp：零拷贝策略与状态文本的纯函数。
//
// 线程模型：全部为 inline 纯函数，可在任意线程调用；返回静态字符串，无分配。
// 上游：配置解析与视频渲染状态展示；下游：F12/JSONL 中的零拷贝策略和回退原因。
// 不变量：策略解析失败时不修改出参；状态文本只描述当前构建的真实能力，
//         请求 On 不等于实际启用，未知枚举按当前无导入路径的 Auto 语义处理。
#pragma once

// std::string_view：返回不拥有的状态文本。
#include <string_view>

namespace RoboGo::video {

// 配置文件允许的零拷贝策略。
enum class ZeroCopyPolicy {
    // 自动：优先尝试可用的零拷贝导入，不支持时回退 CPU。
    Auto,
    // 显式关闭：始终使用 CPU 转换/上传。
    Off,
    // 显式开启：仍需通过能力检查；不支持时安全回退并标明 requested。
    On,
};

/**
 * @brief 解析 zero_copy 配置字符串。
 * @param text 配置原文，只接受小写 auto/off/on。
 * @param policy 出参；仅解析成功时被改写。
 * @return true=识别成功；false=未知值，调用方应回退 Auto。
 */
[[nodiscard]] inline bool ParseZeroCopyPolicy(const std::string_view text,
                                              // 参数续行：零拷贝策略输出。
                                              ZeroCopyPolicy &policy) {
    // 依次精确匹配小写配置值；比较不会分配新字符串。
    // 自动策略。
    if (text == "auto") { policy = ZeroCopyPolicy::Auto; return true; }
    // 显式关闭。
    if (text == "off") { policy = ZeroCopyPolicy::Off; return true; }
    // 显式请求开启。
    if (text == "on") { policy = ZeroCopyPolicy::On; return true; }
    // 其他字符串不支持。
    return false;
}

/**
 * @brief 生成当前构建的零拷贝状态文本。
 * @param policy 用户选择的策略。
 * @return 静态状态字符串，供 F12/JSONL 展示。
 * @note 当前构建没有 GPU 帧导入器。auto/on 都必须回退 CPU，并保留真实原因；
 *       只有实际导入路径成功后才允许发布 active 状态。
 */
[[nodiscard]] inline std::string_view ZeroCopyFallbackStatus(const ZeroCopyPolicy policy) {
    // 按用户选择返回静态状态码；Auto 与未知值共用默认回退说明。
    switch (policy) {
        // 用户主动关闭，状态不是“不支持”，而是 off。
        case ZeroCopyPolicy::Off: return "cpu:off";
        // 用户要求 on，但当前没有可用 Vulkan 导入路径，明确标注“请求过但不可用”。
        case ZeroCopyPolicy::On: return "cpu:import-unavailable-requested";
        // auto 或未知枚举：当前构建没有 Vulkan 外部内存导入实现。
        case ZeroCopyPolicy::Auto:
        // 防御非法整数转换得到的未知策略，统一按自动回退处理。
        default: return "cpu:no-vulkan-import";
    }
}

}  // namespace RoboGo::video
