// linux_platform_backend_internal.hpp：Linux 平台后端 Impl 的共享声明。
//
// 平台后端已按职责拆成多个翻译单元（初始化、Vulkan 设备、交换链、每帧渲染），
// Impl 的成员声明与数据成员统一放在这里，定义分散在各 .cpp 中。
//
// 线程与所有权：Impl 的窗口、设备、交换链、纹理和时间戳池均只由渲染主线程访问。
// Shutdown 必须在设备空闲后按“纹理/ImGui -> 交换链 -> 设备/实例 -> GLFW”的顺序清理。
#pragma once

// 预编译标准库与常用依赖；本头继续依赖其中的 vector、memory、cstdint 等定义。
#include <pch.hpp>
// ImGui 核心类型、ImVector、ImDrawData 与上下文接口。
#include "imgui.h"
#ifndef GLFW_INCLUDE_VULKAN
// 让 GLFW 头同时引入 Vulkan 头
#define GLFW_INCLUDE_VULKAN
#endif
// GLFW 窗口、输入及 Vulkan 平台集成接口。
#include <GLFW/glfw3.h>
// ImGui 的 GLFW 平台后端，包括内容缩放与睡眠辅助函数。
#include "imgui_impl_glfw.h"
// ImGui 的 Vulkan 后端及 ImGui_ImplVulkanH 交换链辅助结构。
#include "imgui_impl_vulkan.h"

// 对外 PlatformBackend 类与 VideoUploadResult 等公共类型。
#include "platform/platform_backend.hpp"
// 可选 GPU timestamp 查询池，作为 Impl 的值成员随后端存活。
#include "platform/gpu_timestamp_pool.hpp"
// 静态纹理、动态视频环、上传队列、描述符与时间线同步的实际管理者。
#include "platform/vulkan_texture.hpp"
// 通用 ImGui 初始化、字体加载与样式设置。
#include "app/imgui_setup.hpp"
// SPDLOG 日志宏及项目日志封装。
#include "logging/logging.hpp"

// 在调试版本中开启 Vulkan 调试报告（用于捕获验证层告警/错误）。
#ifdef _DEBUG
// 调试构建下定义该宏，开启 Vulkan 调试报告
#define APP_USE_VULKAN_DEBUG_REPORT
#endif

// 平台层命名空间：Impl 是 PlatformBackend 的私有实现。
namespace RoboGo::platform {

// PlatformBackend::Impl —— Linux 后端的实际实现：GLFW 窗口 + Vulkan，承载所有图形资源。
// 多个 .cpp 中的成员函数定义共同组成完整实现；外部只能通过 PlatformBackend 转发调用。
struct PlatformBackend::Impl {
// 显式进入公共访问区段；保留原有访问声明，不改变类型布局或接口可见性。
public:
// 再次声明公共访问区段，下方是 PlatformBackend 转发调用的实现接口。
public:
    // 返回静态平台名称；不访问任何可变状态。
    /** @brief 返回 Linux 平台标识名称。 */
    [[nodiscard]] const char *application_name() const;

    // 按性能配置初始化 GLFW、Vulkan、交换链、纹理与 ImGui；只在初始化阶段调用。
    /** @brief 初始化窗口、Vulkan、交换链、纹理和 ImGui。 */
    bool Initialize(const app::PerformanceSettings &performance);

    // 等待 GPU 空闲并销毁全部资源；initialized_ 保证重复调用安全。
    /** @brief 等待设备空闲并按依赖顺序销毁全部资源。 */
    void Shutdown();

    // 泵取 GLFW 事件，并返回窗口是否仍应继续运行。
    /** @brief 泵取窗口事件并返回是否继续主循环。 */
    [[nodiscard]] bool ProcessEvents();

    // 处理尺寸变化/最小化并开始 ImGui 新帧；false 表示本帧不渲染。
    /** @brief 处理尺寸变化、最小化和 ImGui 新帧。 */
    [[nodiscard]] bool BeginFrame();

    // 录制、提交并呈现当前 ImGui 绘制数据，然后轮询和推进 GPU 计时槽。
    /** @brief 录制、提交并呈现当前帧，随后轮询 GPU 计时。 */
    void RenderFrame(ImDrawData *draw_data);

    // 切换光标隐藏/锁定状态；重复设置相同状态时直接返回。
    /** @brief 切换游戏鼠标捕获和普通光标模式。 */
    void SetGameInputCapture(const bool enabled);

    // 上传一帧 UDP 视频；wait_timeout_ms 只限制等待纹理环槽位。
    /** @brief 上传 UDP 视频帧并映射为公共三态结果。 */
    [[nodiscard]] PlatformBackend::VideoUploadResult UploadTexture(
            // Present 参数续行：槽位与视频帧。
            const RoboGo::app::TextureSlot slot, const RoboGo::app::VideoFrame &frame,
            // Present 参数续行：等待超时（毫秒）。
            double wait_timeout_ms);

    // 上传一张已解码静态图；具体允许的槽位由纹理管理器判断。
    /** @brief 上传静态解码图像。 */
    [[nodiscard]] bool UploadTexture(const RoboGo::app::TextureSlot slot, const RoboGo::resource::DecodedImage &image);

    // 查询槽位当前描述符集与尺寸；无纹理或管理器为空时返回空视图。
    /** @brief 查询指定槽的当前纹理视图。 */
    [[nodiscard]] RoboGo::app::TextureView GetTextureView(const RoboGo::app::TextureSlot slot) const;

// 以下为内部实现细节，不对外暴露
private:
    // GLFW 全局错误回调：把原生错误码与描述写入日志。
    /** @brief 记录 GLFW 原生错误。 */
    static void GlfwErrorCallback(const int error, const char *description);

    // Vulkan 返回码检查：成功直接返回，负值致命错误记录后中止进程。
    /** @brief 检查 Vulkan 返回码，致命错误直接中止。 */
    static void CheckVkResult(const VkResult err);

// 调试构建下才注册调试报告回调
#ifdef APP_USE_VULKAN_DEBUG_REPORT
    // Vulkan 调试报告回调：输出验证层消息，且返回 VK_FALSE 不中断原调用。
    /** @brief 接收并记录 Vulkan 调试报告。 */
    static VKAPI_ATTR VkBool32 VKAPI_CALL DebugReportCallback(VkDebugReportFlagsEXT flags,
                                                              // 消息涉及的对象类型。
                                                              VkDebugReportObjectTypeEXT object_type,
                                                              // 消息涉及对象的数值句柄。
                                                              uint64_t object,
                                                              // 消息在对象或命令中的位置。
                                                              size_t location,
                                                              // 验证层消息编号。
                                                              int32_t message_code,
                                                              // 产生消息的层或扩展前缀。
                                                              const char *layer_prefix,
                                                              // 验证层/驱动消息正文。
                                                              const char *message,
                                                              // 创建回调时传入的 Impl 指针。
                                                              void *user_data);
#endif

    // 在指定扩展属性列表中按完整名称查找；找到返回 true。
    /** @brief 按完整名称检查扩展是否可用。 */
    [[nodiscard]] static bool IsExtensionAvailable(const ImVector<VkExtensionProperties> &properties, const char *extension);

    // 创建实例、物理/逻辑设备、队列、描述符池、上传命令池、采样器和纹理管理器。
    /** @brief 创建 Vulkan 实例、设备、队列和共享基础设施。 */
    void SetupVulkan(ImVector<const char *> instance_extensions);

    // 校验表面、选择格式和呈现模式，并首次创建或调整交换链。
    /** @brief 选择表面格式和呈现模式并创建交换链。 */
    void SetupVulkanWindow(const VkSurfaceKHR surface, const int width, const int height);

    // 销毁交换链相关帧资源并销毁表面；须在设备空闲后调用。
    /** @brief 销毁交换链窗口数据和表面。 */
    void CleanupVulkanWindow();

    // 销毁描述符池、采样器、上传命令池、调试回调、设备和实例。
    /** @brief 销毁描述符池、采样器、命令池、设备和实例。 */
    void CleanupVulkan();

    // 获取交换链图像，等待/复用帧资源，录制并提交渲染命令。
    /** @brief 获取交换链图像并录制、提交主渲染命令。 */
    void FrameRender(ImDrawData *draw_data);

    // 等待渲染完成信号量并呈现图像，随后轮转呈现信号量索引。
    /** @brief 呈现完成帧并处理交换链重建状态。 */
    void FramePresent();

    // Vulkan 内存分配回调，为空表示使用驱动默认分配器
    VkAllocationCallbacks *allocator_ = nullptr;
    // 实例实际使用的 API 版本：按驱动能力选择 1.2 或回退 1.0。
    uint32_t instance_api_version_ = VK_API_VERSION_1_0;
    // Vulkan 实例，应用与 Vulkan 驱动的顶层连接句柄
    VkInstance instance_ = VK_NULL_HANDLE;
    // 选中的物理设备（GPU），不随逻辑设备销毁。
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
    // 交换链窗口数据，含表面、交换链、渲染通道、帧缓冲、命令池、围栏和信号量。
    ImGui_ImplVulkanH_Window main_window_data_ = {};
    // 交换链最小图像数，默认 2；实际值由驱动和配置共同决定。
    // 它是请求值，不能代替 CreateOrResizeWindow 后的 main_window_data_.ImageCount。
    uint32_t min_image_count_ = 2;
    // 启动时固定的性能设置，供交换链重建、纹理管理器、合并上传和 GPU 计时使用。
    app::PerformanceSettings performance_settings_{};
    // 可选 GPU timestamp 查询；默认不创建，不产生每帧查询/读回。
    detail::GpuTimestampPool gpu_timestamps_;
    // 交换链需重建标志，窗口尺寸变化或呈现失败时置位；重建完成后清除。
    bool swap_chain_rebuild_ = false;
    // 主显示器 DPI 内容缩放因子，用于窗口尺寸与字号缩放。
    float main_scale_ = 1.0f;
    // 静态纹理与 UDP 动态纹理环管理器；持有设备资源和上传同步状态。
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

// 结束平台层命名空间。
}  // namespace RoboGo::platform
