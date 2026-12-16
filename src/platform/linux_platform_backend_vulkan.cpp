// linux_platform_backend_vulkan.cpp：Vulkan 设备与交换链——实例校验、错误回调、窗口交换链创建与清理。
//
// 上下游：初始化流程调用本文件建立表面与交换链，帧循环在尺寸或呈现状态变化时复用
// CreateOrResizeWindow，关闭流程调用 CleanupVulkanWindow/CleanupVulkan。
// 关键约束：队列族必须支持目标表面；呈现模式按请求和回退链选择；资源销毁须在设备空闲后，
// 销毁后清空句柄以保证重复清理安全。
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
        // 先把用户配置解析为呈现模式偏好；解析失败时保留默认 FIFO。
        if (!ParsePresentMode(performance_settings_.present_mode, preference)) {
            // 未知配置值回退到 Vulkan 保证支持的 FIFO，避免把非法枚举传给选择函数。
            preference = PresentModePreference::Fifo;
        }
        // 生成请求模式及有序回退链，FIFO 位于最终兜底位置。
        const auto chain = PresentModeFallbackChain(preference);
        // 创建与偏好链等长的 Vulkan 呈现模式数组，未填写项由值初始化清零。
        std::array<VkPresentModeKHR, chain.size()> present_modes{};
        // 逐项把平台偏好枚举转换为 Vulkan 呈现模式枚举。
        for (std::size_t i = 0; i < chain.size(); ++i) {
            // 按候选偏好选择对应的 Vulkan 常量。
            switch (chain[i]) {
                // FIFO 松弛模式对应 VK_PRESENT_MODE_FIFO_RELAXED_KHR。
                case PresentModePreference::FifoRelaxed:
                    // 写入松弛 FIFO 候选；同一行的 break 结束当前 switch 分支。
                    present_modes[i] = VK_PRESENT_MODE_FIFO_RELAXED_KHR; break;
                // 邮箱模式对应 VK_PRESENT_MODE_MAILBOX_KHR。
                case PresentModePreference::Mailbox:
                    // 写入邮箱候选并结束当前分支。
                    present_modes[i] = VK_PRESENT_MODE_MAILBOX_KHR; break;
                // 立即呈现模式对应 VK_PRESENT_MODE_IMMEDIATE_KHR。
                case PresentModePreference::Immediate:
                    // 写入立即呈现候选并结束当前分支。
                    present_modes[i] = VK_PRESENT_MODE_IMMEDIATE_KHR; break;
                // 标准 FIFO 以及未知枚举值统一映射到 VK_PRESENT_MODE_FIFO_KHR。
                case PresentModePreference::Fifo:
                // 标准 FIFO 与未知枚举值共用最终兜底分支。
                default:
                    // 写入标准 FIFO 候选并结束 switch。
                    present_modes[i] = VK_PRESENT_MODE_FIFO_KHR; break;
            }
        }
        // 交给 ImGui 辅助函数按数组顺序选择设备和表面实际支持的模式。
        main_window_data_.PresentMode = ImGui_ImplVulkanH_SelectPresentMode(
                // 选择呈现模式参数续行：物理设备与窗口表面。
                physical_device_, main_window_data_.Surface, present_modes.data(),
                // 选择呈现模式参数续行：候选模式与数量。
                static_cast<int>(present_modes.size()));
        // 记录配置请求值与最终选择结果，min_images 是请求的最小图像数而非最终实际数量。
        SPDLOG_INFO("Vulkan present mode requested={} actual={} min_images={}",
                    // 解析呈现模式参数续行：配置的呈现模式。
                    performance_settings_.present_mode,
                    // 解析呈现模式参数续行：默认呈现模式与最小图像数。
                    static_cast<int>(main_window_data_.PresentMode), min_image_count_);
        // 实际模式名称先设为 unknown，只有命中已知 Vulkan 枚举时才替换。
        const char *actual_name = "unknown";
        // 把驱动返回的实际呈现模式转换为稳定的统计/日志文本。
        switch (main_window_data_.PresentMode) {
            // 标准 FIFO 的统计名称。
            case VK_PRESENT_MODE_FIFO_KHR: actual_name = "fifo"; break;
            // 松弛 FIFO 的统计名称。
            case VK_PRESENT_MODE_FIFO_RELAXED_KHR: actual_name = "fifo_relaxed"; break;
            // 邮箱模式的统计名称。
            case VK_PRESENT_MODE_MAILBOX_KHR: actual_name = "mailbox"; break;
            // 立即模式的统计名称。
            case VK_PRESENT_MODE_IMMEDIATE_KHR: actual_name = "immediate"; break;
            // 驱动返回其他模式时保留 unknown，不猜测协议或扩展语义。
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
