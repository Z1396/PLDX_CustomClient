// present_config.hpp：呈现模式文本解析与候选优先级（不依赖 Vulkan 类型，便于单测）。
#pragma once

#include <array>
#include <string_view>

namespace RoboGo::platform {

enum class PresentModePreference {
    Fifo,
    FifoRelaxed,
    Mailbox,
    Immediate,
};

[[nodiscard]] inline bool ParsePresentMode(std::string_view text,
                                           PresentModePreference &mode) {
    if (text == "fifo") { mode = PresentModePreference::Fifo; return true; }
    if (text == "fifo_relaxed") { mode = PresentModePreference::FifoRelaxed; return true; }
    if (text == "mailbox") { mode = PresentModePreference::Mailbox; return true; }
    if (text == "immediate") { mode = PresentModePreference::Immediate; return true; }
    return false;
}

// 返回请求模式及其回退顺序；FIFO 始终最后兜底。
[[nodiscard]] inline std::array<PresentModePreference, 3> PresentModeFallbackChain(
        const PresentModePreference requested) {
    switch (requested) {
        case PresentModePreference::Mailbox:
            return {PresentModePreference::Mailbox, PresentModePreference::FifoRelaxed,
                    PresentModePreference::Fifo};
        case PresentModePreference::Immediate:
            return {PresentModePreference::Immediate, PresentModePreference::Mailbox,
                    PresentModePreference::Fifo};
        case PresentModePreference::FifoRelaxed:
            return {PresentModePreference::FifoRelaxed, PresentModePreference::Fifo,
                    PresentModePreference::Fifo};
        case PresentModePreference::Fifo:
        default:
            return {PresentModePreference::Fifo, PresentModePreference::Fifo,
                    PresentModePreference::Fifo};
    }
}

[[nodiscard]] inline std::string_view ToString(const PresentModePreference mode) {
    switch (mode) {
        case PresentModePreference::Fifo: return "fifo";
        case PresentModePreference::FifoRelaxed: return "fifo_relaxed";
        case PresentModePreference::Mailbox: return "mailbox";
        case PresentModePreference::Immediate: return "immediate";
    }
    return "unknown";
}

}  // namespace RoboGo::platform
