// linux_platform_backend_internal.hpp：Linux 平台后端 Impl 的共享声明。
//
// 平台后端已按职责拆成多个翻译单元（初始化、Vulkan 设备、交换链、每帧渲染），
// Impl 的成员声明与数据成员统一放在这里，定义分散在各 .cpp 中。
#pragma once

#include <pch.hpp>
#include "imgui.h"
#ifndef GLFW_INCLUDE_VULKAN
// 让 GLFW 头同时引入 Vulkan 头
#define GLFW_INCLUDE_VULKAN
#endif
#include <GLFW/glfw3.h>
#include "imgui_impl_glfw.h"
#include "imgui_impl_vulkan.h"

#include "platform/platform_backend.hpp"
#include "platform/gpu_timestamp_pool.hpp"
#include "platform/vulkan_texture.hpp"
#include "app/imgui_setup.hpp"
#include "logging/logging.hpp"

// 在调试版本中开启 Vulkan 调试报告（用于捕获验证层告警/错误）。
#ifdef _DEBUG
// 调试构建下定义该宏，开启 Vulkan 调试报告
#define APP_USE_VULKAN_DEBUG_REPORT
#endif

namespace RoboGo::platform {

// PlatformBackend::Impl —— Linux 后端的实际实现：GLFW 窗口 + Vulkan，承载所有图形资源。
struct PlatformBackend::Impl {
public:
public:
    [[nodiscard]] const char *application_name() const;

    bool Initialize(const app::PerformanceSettings &performance);

    void Shutdown();

    [[nodiscard]] bool ProcessEvents();

    [[nodiscard]] bool BeginFrame();

    void RenderFrame(ImDrawData *draw_data);

    void SetGameInputCapture(const bool enabled);

    [[nodiscard]] PlatformBackend::VideoUploadResult UploadTexture(
            const RoboGo::app::TextureSlot slot, const RoboGo::app::VideoFrame &frame,
            double wait_timeout_ms);

    [[nodiscard]] bool UploadTexture(const RoboGo::app::TextureSlot slot, const RoboGo::resource::DecodedImage &image);

    [[nodiscard]] RoboGo::app::TextureView GetTextureView(const RoboGo::app::TextureSlot slot) const;

// 以下为内部实现细节，不对外暴露
private:
    static void GlfwErrorCallback(const int error, const char *description);

    static void CheckVkResult(const VkResult err);

// 调试构建下才注册调试报告回调
#ifdef APP_USE_VULKAN_DEBUG_REPORT
    static VKAPI_ATTR VkBool32 VKAPI_CALL DebugReportCallback(VkDebugReportFlagsEXT flags,
                                                              VkDebugReportObjectTypeEXT object_type,
                                                              uint64_t object,
                                                              size_t location,
                                                              int32_t message_code,
                                                              const char *layer_prefix,
                                                              const char *message,
                                                              void *user_data);
#endif

    [[nodiscard]] static bool IsExtensionAvailable(const ImVector<VkExtensionProperties> &properties, const char *extension);

    void SetupVulkan(ImVector<const char *> instance_extensions);

    void SetupVulkanWindow(const VkSurfaceKHR surface, const int width, const int height);

    void CleanupVulkanWindow();

    void CleanupVulkan();

    void FrameRender(ImDrawData *draw_data);

    void FramePresent();

    // Vulkan 内存分配回调，为空表示使用驱动默认分配器
    VkAllocationCallbacks *allocator_ = nullptr;
    // 实例实际使用的 API 版本
    uint32_t instance_api_version_ = VK_API_VERSION_1_0;
    // Vulkan 实例，应用与 Vulkan 驱动的顶层连接句柄
    VkInstance instance_ = VK_NULL_HANDLE;
    // 选中的物理设备（GPU）
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    // 逻辑设备，创建/销毁各类 Vulkan 资源的句柄
    VkDevice device_ = VK_NULL_HANDLE;
    // 选中队列族的索引，static_cast<uint32_t>(-1) 表示尚未选定
    uint32_t queue_family_ = static_cast<uint32_t>(-1);
    // 图形/呈现队列，用于提交命令缓冲
    VkQueue queue_ = VK_NULL_HANDLE;
    // 描述符池，分配 ImGui 与视频纹理的描述符集
    VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
    // 命令池，分配视频纹理上传用的临时命令缓冲
    VkCommandPool texture_upload_command_pool_ = VK_NULL_HANDLE;
    // 采样器，定义视频纹理的过滤与寻址方式
    VkSampler video_texture_sampler_ = VK_NULL_HANDLE;
// 调试构建下才存在调试回调成员
#ifdef APP_USE_VULKAN_DEBUG_REPORT
    // 调试报告回调，用于接收验证层的告警与错误
    VkDebugReportCallbackEXT debug_report_ = VK_NULL_HANDLE;
#endif
    // GLFW 主窗口句柄
    GLFWwindow *window_ = nullptr;
    // 交换链窗口数据，含表面、交换链、渲染通道与帧缓冲
    ImGui_ImplVulkanH_Window main_window_data_ = {};
    // 交换链最小图像数，默认 2；实际值由驱动和配置共同决定。
    uint32_t min_image_count_ = 2;
    // 启动时固定的性能设置，供交换链重建和纹理管理器使用。
    app::PerformanceSettings performance_settings_{};
    // 可选 GPU timestamp 查询；默认不创建，不产生每帧查询/读回。
    detail::GpuTimestampPool gpu_timestamps_;
    // 交换链需重建标志，窗口尺寸变化或呈现失败时置位
    bool swap_chain_rebuild_ = false;
    // 主显示器 DPI 内容缩放因子，用于窗口尺寸与字号缩放
    float main_scale_ = 1.0f;
    // 静态纹理与 UDP 动态纹理环管理器
    std::unique_ptr<RoboGo::platform::detail::VulkanTextureManager> textures_;
    // 后端已完成 Vulkan/ImGui 初始化并可销毁资源的标志
    bool initialized_ = false;
    // X11 下延迟到首帧提交后再映射窗口，避免启动瞬间露出未初始化的黑/绿交换链内容。
    bool defer_show_until_first_frame_ = false;
    // 窗口是否已由首帧逻辑映射出来（仅 defer_show_until_first_frame_ 为真时使用）。
    bool window_revealed_ = false;
    // 游戏输入捕获状态，启用时窗口独占键鼠输入
    bool game_input_captured_ = false;
};

}  // namespace RoboGo::platform
