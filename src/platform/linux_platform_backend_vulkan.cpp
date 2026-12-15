// linux_platform_backend_vulkan.cpp：Vulkan 设备与交换链——实例校验、错误回调、窗口交换链创建与清理。
//
// 从 linux_platform_backend.cpp 拆出，Impl 声明见 linux_platform_backend_internal.hpp。
#include "linux_platform_backend_internal.hpp"
#include "app/perf_stats.hpp"
#include "platform/present_config.hpp"

namespace RoboGo::platform {

    /**
     * @brief GLFW 错误回调，将 GLFW 报错输出到日志。
     */
    void PlatformBackend::Impl::GlfwErrorCallback(const int error, const char *description) {
        // 输出 GLFW 报错
        SPDLOG_ERROR("GLFW错误 code={} description={}", error, description);
    }

    /**
     * @brief 检查 Vulkan 调用结果，非成功则记录错误，错误(<0)时直接终止进程。
     * @param err Vulkan 返回码；VK_SUCCESS 直接返回，非成功记日志，<0（错误）时调用 std::abort 终止。
     */
    void PlatformBackend::Impl::CheckVkResult(const VkResult err) {
        // 成功则无需任何处理
        if (err == VK_SUCCESS) {
            // 直接返回
            return;
        }
        // 记录非成功返回码
        SPDLOG_ERROR("Vulkan错误 result={}", static_cast<int>(err));
        // 负值表示致命错误，无法继续运行
        if (err < 0) {
            // 错误级直接终止进程
            std::abort();
        }
    }

#ifdef APP_USE_VULKAN_DEBUG_REPORT
    /**
     * @brief Vulkan 调试报告回调，将验证层/性能告警输出到日志。
     */
    VKAPI_ATTR VkBool32 VKAPI_CALL PlatformBackend::Impl::DebugReportCallback(VkDebugReportFlagsEXT flags,
                                                              // 出问题的对象类型（图像/缓冲/管线等）
                                                              VkDebugReportObjectTypeEXT object_type,
                                                              // 对象句柄的数值
                                                              uint64_t object,
                                                              // 触发位置
                                                              size_t location,
                                                              // 消息编码
                                                              int32_t message_code,
                                                              // 产生消息的层或扩展前缀
                                                              const char *layer_prefix,
                                                              // 消息正文
                                                              const char *message,
                                                              // 用户数据（此处为本后端指针）
                                                              void *user_data) {
        // 显式忽略未使用的参数，避免编译告警
        (void) flags;
        // 忽略对象类型参数
        (void) object_type;
        // 忽略对象句柄参数
        (void) object;
        // 忽略位置参数
        (void) location;
        // 忽略消息码参数
        (void) message_code;
        // 忽略层前缀参数
        (void) layer_prefix;
        // 忽略用户数据参数
        (void) user_data;
        // 把校验层/驱动的告警写入日志
        SPDLOG_WARN("Vulkan调试报告 message={}", message);
        // 返回 VK_FALSE 表示不中断引发该消息的 Vulkan 调用
        return VK_FALSE;
    }  // 回调必须返回 VK_FALSE，表示不中断调用
#endif

    /**
     * @brief 判断某 Vulkan 扩展是否在给定的扩展属性列表中可用。
     */
    [[nodiscard]] bool PlatformBackend::Impl::IsExtensionAvailable(const ImVector<VkExtensionProperties> &properties, const char *extension) {
        // 遍历可用的扩展属性列表
        for (const VkExtensionProperties &property: properties) {
            // 比较扩展名是否完全一致
            if (strcmp(property.extensionName, extension) == 0) {
                // 找到该扩展
                return true;
            }
        }
        // 未找到
        return false;
    }

    /**
     * @brief 校验表面支持并创建交换链窗口数据（选择表面格式/呈现模式/建立交换链）。
     * @param surface 由 GLFW 窗口创建的 Vulkan 表面；width/height —— 初始帧缓冲尺寸。
     * @note 思路：先确认队列族支持该表面，再选择 RGBA 表面格式与 FIFO 呈现模式，最后创建或调整交换链窗口。
     */
    void PlatformBackend::Impl::SetupVulkanWindow(const VkSurfaceKHR surface, const int width, const int height) {
        // 表面支持查询结果
        VkBool32 result = VK_FALSE;
        // 查询队列族是否支持该表面
        vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, queue_family_, surface, &result);
        // 队列族不支持该表面则无法呈现，属于致命错误
        if (result != VK_TRUE) {
            // 记录错误日志
            SPDLOG_CRITICAL("当前GPU不支持Vulkan窗口表面");
            // 无法补救，直接终止进程
            std::exit(-1);
        }

        // 优先尝试 B8G8R8A8 / R8G8B8A8 等常用格式，配合 sRGB 非线性色彩空间。
        const VkFormat request_surface_image_format[] = {
                // 首选 BGRA8（多数桌面平台的交换链原生格式）
                VK_FORMAT_B8G8R8A8_UNORM,
                // 其次 RGBA8
                VK_FORMAT_R8G8B8A8_UNORM,
                // 再次无 Alpha 的 BGR8
                VK_FORMAT_B8G8R8_UNORM,
                // 最后 RGB8
                VK_FORMAT_R8G8B8_UNORM,
        };
        // 期望的 sRGB 非线性色彩空间
        const VkColorSpaceKHR request_surface_color_space = VK_COLORSPACE_SRGB_NONLINEAR_KHR;
        // 把表面记录到交换链窗口数据
        main_window_data_.Surface = surface;
        // 由 ImGui 辅助函数从候选中选出实际支持的格式
        main_window_data_.SurfaceFormat = ImGui_ImplVulkanH_SelectSurfaceFormat(
                // 物理设备
                physical_device_,
                // 目标表面
                main_window_data_.Surface,
                // 候选格式数组
                request_surface_image_format,
                // 候选格式数量
                static_cast<size_t>(IM_ARRAYSIZE(request_surface_image_format)),
                // 期望的色彩空间
                request_surface_color_space);

        // 按配置选择呈现模式；候选链最后一项始终是必然支持的 FIFO。
        PresentModePreference preference = PresentModePreference::Fifo;
        if (!ParsePresentMode(performance_settings_.present_mode, preference)) {
            preference = PresentModePreference::Fifo;
        }
        const auto chain = PresentModeFallbackChain(preference);
        std::array<VkPresentModeKHR, chain.size()> present_modes{};
        for (std::size_t i = 0; i < chain.size(); ++i) {
            switch (chain[i]) {
                case PresentModePreference::FifoRelaxed:
                    present_modes[i] = VK_PRESENT_MODE_FIFO_RELAXED_KHR; break;
                case PresentModePreference::Mailbox:
                    present_modes[i] = VK_PRESENT_MODE_MAILBOX_KHR; break;
                case PresentModePreference::Immediate:
                    present_modes[i] = VK_PRESENT_MODE_IMMEDIATE_KHR; break;
                case PresentModePreference::Fifo:
                default:
                    present_modes[i] = VK_PRESENT_MODE_FIFO_KHR; break;
            }
        }
        main_window_data_.PresentMode = ImGui_ImplVulkanH_SelectPresentMode(
                physical_device_, main_window_data_.Surface, present_modes.data(),
                static_cast<int>(present_modes.size()));
        SPDLOG_INFO("Vulkan present mode requested={} actual={} min_images={}",
                    performance_settings_.present_mode,
                    static_cast<int>(main_window_data_.PresentMode), min_image_count_);
        const char *actual_name = "unknown";
        switch (main_window_data_.PresentMode) {
            case VK_PRESENT_MODE_FIFO_KHR: actual_name = "fifo"; break;
            case VK_PRESENT_MODE_FIFO_RELAXED_KHR: actual_name = "fifo_relaxed"; break;
            case VK_PRESENT_MODE_MAILBOX_KHR: actual_name = "mailbox"; break;
            case VK_PRESENT_MODE_IMMEDIATE_KHR: actual_name = "immediate"; break;
            default: break;
        }

        // 首次创建交换链窗口数据（Vulkan 实例）
        ImGui_ImplVulkanH_CreateOrResizeWindow(instance_,
                                              // 物理设备
                                              physical_device_,
                                              // 逻辑设备
                                              device_,
                                              // 交换链窗口数据结构
                                              &main_window_data_,
                                              // 队列族索引
                                              queue_family_,
                                              // 内存分配回调
                                              allocator_,
                                              // 初始宽度
                                              width,
                                              // 初始高度
                                              height,
                                              // 最小图像数
                                              min_image_count_,
                                              // 额外创建标志 0
                                              0);
        // 图像数要等 CreateOrResizeWindow 后才是实际值。
        RoboGo::app::perf::RecordPresentInfo(actual_name, main_window_data_.ImageCount);
    }

    /**
     * @brief 销毁交换链窗口数据并销毁 Vulkan 表面。
     */
    void PlatformBackend::Impl::CleanupVulkanWindow() {
        // 销毁交换链窗口数据
        ImGui_ImplVulkanH_DestroyWindow(instance_, device_, &main_window_data_, allocator_);
        // 表面句柄存在才需要销毁
        if (main_window_data_.Surface != VK_NULL_HANDLE) {
            // 销毁 Vulkan 表面
            vkDestroySurfaceKHR(instance_, main_window_data_.Surface, allocator_);
            // 复位表面句柄
            main_window_data_.Surface = VK_NULL_HANDLE;
        }
    }

    /**
     * @brief 释放 Vulkan 级资源（描述符池、采样器、命令池、调试回调、设备、实例）。
     * @note 思路：按创建逆序销毁，调试报告回调经由实例函数指针销毁。
     */
    void PlatformBackend::Impl::CleanupVulkan() {
        // 销毁描述符池
        vkDestroyDescriptorPool(device_, descriptor_pool_, allocator_);
        // 销毁采样器
        vkDestroySampler(device_, video_texture_sampler_, allocator_);
        // 销毁上传命令池
        vkDestroyCommandPool(device_, texture_upload_command_pool_, allocator_);

// 调试构建：销毁调试报告回调
#ifdef APP_USE_VULKAN_DEBUG_REPORT
        // 声明销毁回调的函数指针变量
        auto *destroy_debug_report_callback =
                // 通过实例函数指针取得扩展销毁函数地址
                reinterpret_cast<PFN_vkDestroyDebugReportCallbackEXT>(vkGetInstanceProcAddr(instance_, "vkDestroyDebugReportCallbackEXT"));
        // 销毁调试报告回调对象
        destroy_debug_report_callback(instance_, debug_report_, allocator_);
#endif

        // 销毁逻辑设备（必须晚于所有由它创建的资源）
        vkDestroyDevice(device_, allocator_);
        // 销毁 Vulkan 实例，断开与驱动的连接
        vkDestroyInstance(instance_, allocator_);
    }

}  // namespace RoboGo::platform
