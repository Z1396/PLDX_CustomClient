// present_config.hpp：呈现模式文本解析与候选优先级（不依赖 Vulkan 类型，便于单测）。
//
// 本头文件只做配置值之间的纯转换，不接触窗口、表面或设备，也不拥有任何资源。
// 调用方先把用户配置解析为偏好枚举，再按回退链查询 Vulkan 实际支持的模式。
#pragma once

// std::array：编译期固定长度的候选模式序列。
#include <array>
// std::string_view：只读配置文本，不复制字符串，生命周期由调用方保证。
#include <string_view>

// 平台层命名空间：窗口、Vulkan 后端及与呈现相关的公共策略都在这里。
namespace RoboGo::platform {

// 用户可请求的呈现模式；枚举值只表示偏好，不代表设备一定支持。
enum class PresentModePreference {
    // 先进先出并与垂直同步对齐，通常不会撕裂，且 Vulkan 保证可用。
    Fifo,
    // FIFO 的松弛变体：错过垂直同步时允许立即呈现，可能撕裂。
    FifoRelaxed,
    // 邮箱模式：新帧替换待显示帧，通常低延迟且避免撕裂，但并非所有设备支持。
    Mailbox,
    // 立即呈现：不等待垂直同步，延迟最低但可能撕裂，也并非所有设备支持。
    Immediate,
};

/**
 * @brief 把配置文件中的呈现模式名称解析为枚举。
 * @param text 待解析的小写名称；调用方负责提供合法生命周期。
 * @param mode 解析成功时的输出值；失败时保持调用前的值不变。
 * @return true=名称已识别并写入 mode；false=未知名称。
 * @note 比较区分大小写；未知值由调用方回退到 FIFO。
 */
[[nodiscard]] inline bool ParsePresentMode(std::string_view text,
                                           // 函数参数续行：输出呈现模式。
                                           PresentModePreference &mode) {
    // 精确匹配 fifo：写入对应枚举，并立即报告解析成功。
    if (text == "fifo") { mode = PresentModePreference::Fifo; return true; }
    // 精确匹配 fifo_relaxed：写入松弛 FIFO，并结束解析。
    if (text == "fifo_relaxed") { mode = PresentModePreference::FifoRelaxed; return true; }
    // 精确匹配 mailbox：写入邮箱模式，并结束解析。
    if (text == "mailbox") { mode = PresentModePreference::Mailbox; return true; }
    // 精确匹配 immediate：写入立即模式，并结束解析。
    if (text == "immediate") { mode = PresentModePreference::Immediate; return true; }
    // 所有已知名称均不匹配：不修改输出参数，交由调用方使用默认值。
    return false;
}

/**
 * @brief 生成请求模式及其回退顺序。
 * @param requested 用户请求的呈现模式。
 * @return 固定三项的候选链；重复项表示没有更多不同的备选，FIFO 始终最后兜底。
 * @note 数组长度固定为 3，调用方逐项询问 Vulkan，不能假设前两项一定受支持。
 */
// 返回请求模式及其回退顺序；FIFO 始终最后兜底。
[[nodiscard]] inline std::array<PresentModePreference, 3> PresentModeFallbackChain(
        // 函数参数续行：请求的呈现模式。
        const PresentModePreference requested) {
    // 按请求类型选择不同的回退路径。
    switch (requested) {
        // 邮箱不可用时先尝试松弛 FIFO，再退回标准 FIFO。
        case PresentModePreference::Mailbox:
            // 返回“邮箱 -> 松弛 FIFO -> FIFO”的完整候选序列。
            return {PresentModePreference::Mailbox, PresentModePreference::FifoRelaxed,
                    // 兜底返回 Fifo。
                    PresentModePreference::Fifo};
        // 立即模式不可用时先尝试邮箱，再退回标准 FIFO。
        case PresentModePreference::Immediate:
            // 返回“立即 -> 邮箱 -> FIFO”的完整候选序列。
            return {PresentModePreference::Immediate, PresentModePreference::Mailbox,
                    // 兜底返回 Fifo。
                    PresentModePreference::Fifo};
        // 松弛 FIFO 不可用时直接退回标准 FIFO；后两项重复以保持数组长度一致。
        case PresentModePreference::FifoRelaxed:
            // 返回“松弛 FIFO -> FIFO -> FIFO”。
            return {PresentModePreference::FifoRelaxed, PresentModePreference::Fifo,
                    // 兜底返回 Fifo。
                    PresentModePreference::Fifo};
        // 标准 FIFO 及未知枚举值都只使用 FIFO；default 同时保证枚举外的值有确定结果。
        case PresentModePreference::Fifo:
        // 未知枚举值也落入 default，保证函数总有确定的 FIFO 候选链。
        default:
            // 三项均为 FIFO，因为它是 Vulkan 规范保证支持的最终兜底。
            return {PresentModePreference::Fifo, PresentModePreference::Fifo,
                    // 兜底返回 Fifo。
                    PresentModePreference::Fifo};
    }
}

/**
 * @brief 把呈现模式枚举转换为稳定的配置/日志文本。
 * @param mode 待转换的枚举值。
 * @return 静态字符串；未知枚举值返回 "unknown"，不会返回悬空指针。
 */
[[nodiscard]] inline std::string_view ToString(const PresentModePreference mode) {
    // 根据枚举值选择对应的小写名称。
    switch (mode) {
        // 标准 FIFO 的文本名称。
        case PresentModePreference::Fifo: return "fifo";
        // 松弛 FIFO 的文本名称。
        case PresentModePreference::FifoRelaxed: return "fifo_relaxed";
        // 邮箱模式的文本名称。
        case PresentModePreference::Mailbox: return "mailbox";
        // 立即模式的文本名称。
        case PresentModePreference::Immediate: return "immediate";
    }
    // 覆盖非法枚举值，保证函数所有控制路径都有返回值。
    return "unknown";
}

// 结束平台层命名空间。
}  // namespace RoboGo::platform
