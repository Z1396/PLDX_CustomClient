// linux_platform_backend_init.cpp：后端初始化与关闭——GLFW 窗口、Vulkan 引导、ImGui 后端、交换链尺寸同步。
//
// 上下游：应用启动流程经 PlatformBackend::Initialize 进入本文件；SetupVulkan 与
// SetupVulkanWindow 提供设备、交换链和表面，随后初始化 ImGui；Shutdown 负责反向释放。
// 关键约束：GLFW/Vulkan 早期失败要清理已创建资源；只在正尺寸且尺寸变化时重建交换链；
// 销毁纹理必须早于 ImGui、Vulkan 设备和窗口，且销毁前等待设备空闲。
//
// 从 linux_platform_backend.cpp 拆出，Impl 声明见 linux_platform_backend_internal.hpp。
#include "linux_platform_backend_internal.hpp"

// std::getenv：检测 WSL/WSLg 环境
#include <cstdlib>

namespace {

// WSLg 下 GLFW 会走 Wayland，而 Wayland 不提供服务端装饰：GLFW 只画一圈浅灰边条和标题条，
// 没有关闭按钮。检测到 WSLg 且 XWayland 可用（DISPLAY 非空）时，在 glfwInit 前强制选 X11，
// 由 WSLg 提供正常的系统标题栏。非 WSL 环境保持 GLFW 的自动选择，不改变真实 Linux 桌面的行为。
// 判断当前是否应在 glfwInit 前强制使用 X11；返回 true 表示处于 WSLg 且具备 XWayland 显示连接。
/** @brief 判断 WSLg 环境是否应在 GLFW 初始化前强制使用 X11。 */
bool ShouldForceX11ForWsl() {
    // 读取 WSL 发行版名称，非空是 WSL 环境的判据之一。
    const char *distro = std::getenv("WSL_DISTRO_NAME");
    // 读取 WSL 互操作套接字变量，作为发行版名称缺失时的另一项 WSL 判据。
    const char *interop = std::getenv("WSL_INTEROP");
    // 读取 Wayland 显示变量，非空表示当前存在 Wayland 会话。
    const char *wayland = std::getenv("WAYLAND_DISPLAY");
    // 读取 X11 显示变量，非空表示 XWayland 连接可用。
    const char *display = std::getenv("DISPLAY");
    // 发行版名称或 WSL 互操作信息任一有效，即认为运行在 WSL 中。
    const bool is_wsl = (distro != nullptr && distro[0] != '\0')
                        // 仅检查字符串非空，避免把已定义但为空的环境变量当成有效环境。
                        || (interop != nullptr && interop[0] != '\0');
    // 最终要求同时存在 WSL、Wayland 和 X11 显示；普通 Wayland 桌面不会被强制切换。
    return is_wsl && wayland != nullptr && wayland[0] != '\0'
           // DISPLAY 也必须非空，确保强制 X11 后确有可连接的 XWayland 显示服务。
           && display != nullptr && display[0] != '\0';
}

}  // namespace

// 平台后端初始化实现命名空间。
namespace RoboGo::platform {

    /**
     * @brief 初始化 Linux 后端（GLFW 窗口、Vulkan 实例/设备、交换链、ImGui 上下文）。
     * @note 思路：初始化 GLFW、按 DPI 缩放创建无 API 窗口，建立 Vulkan 实例/设备/表面/交换链，最后初始化 ImGui 的 GLFW/Vulkan 后端。
     */
    bool PlatformBackend::Impl::Initialize(const app::PerformanceSettings &performance) {
        // 保存启动时的性能配置，后续交换链重建、纹理环和 GPU 计时初始化都从这里读取。
        performance_settings_ = performance;
        // 把配置中的最小交换链图像数转换为 Vulkan 使用的无符号值。
        min_image_count_ = static_cast<uint32_t>(performance.swapchain_min_images);
        // 设置 GLFW 错误回调并初始化 GLFW 库。
        // glfwSetErrorCallback：设置 GLFW 全局错误回调函数，用于处理 GLFW 错误。如果触发错误回调，会终止程序执行。
        // 设置 GLFW 全局错误回调
        glfwSetErrorCallback(GlfwErrorCallback);
        // WSLg 的 Wayland 装饰只有浅灰边条、没有关闭按钮；在 glfwInit 前把平台锁定为 X11。
        const bool force_x11 = ShouldForceX11ForWsl();
        // 仅在 WSLg/XWayland 判定成立时设置 X11 初始化提示。
        if (force_x11) {
            // glfwInitHint：设置 GLFW 初始化提示，用于指定平台、窗口类型等。
            // GLFW_PLATFORM_X11：强制 GLFW 使用 X11 平台，而不是 Wayland。
            glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
        }
        // 初始化 GLFW 库，失败则无法继续
        if (!glfwInit()) {
            // 记录 GLFW 初始化失败
            SPDLOG_CRITICAL("glfwInit失败");
            // 初始化失败，终止
            return false;
        }
        // 仅在确实强制 X11 后输出提示，便于排查 WSLg 标题栏相关问题。
        if (force_x11) {
            // 记录本次 GLFW 平台选择及原因，不代表 Vulkan 初始化已经成功。
            SPDLOG_INFO("检测到 WSLg：已强制 GLFW 使用 X11（XWayland），恢复系统标题栏与关闭按钮");
        }

        // 告知 GLFW 不使用 OpenGL（由 Vulkan 自行管理图形 API），并按主显示器缩放创建窗口尺寸。
        // 启动闪屏治理：X11 下先隐藏窗口，等首帧真正提交后再映射，避免启动瞬间闪出
        // 未初始化交换链的黑屏/亮绿色；Wayland 必须先有 xdg toplevel 才能建交换链，保持原行为。
        defer_show_until_first_frame_ = glfwGetPlatform() == GLFW_PLATFORM_X11;
        if (defer_show_until_first_frame_) {
            // 创建后不立即映射到屏幕
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        }
        // 告知 GLFW 不使用 OpenGL，图形 API 由 Vulkan 自行管理
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        // 取主显示器内容缩放，用于窗口与字号
        main_scale_ = ImGui_ImplGlfw_GetContentScaleForMonitor(glfwGetPrimaryMonitor());
        // 窗口宽（按缩放换算）
        window_ = glfwCreateWindow(static_cast<int>(1280 * main_scale_),
                                   // 窗口高（按缩放换算）
                                   static_cast<int>(800 * main_scale_),
                                   // 窗口标题
                                   "RoboGo",
                                   // 共享窗口，无
                                   nullptr,
                                   // 指定显示器，无（用默认）
                                   nullptr);
        // 检查窗口是否创建成功
        if (window_ == nullptr) {
            // 记录窗口创建失败
            SPDLOG_CRITICAL("创建GLFW窗口失败");
            // 终止 GLFW
            glfwTerminate();
            // 窗口创建失败，终止
            return false;
        }
        // 检查当前环境是否提供 Vulkan 支持
        if (!glfwVulkanSupported()) {
            // 记录 Vulkan 不可用
            SPDLOG_CRITICAL("当前环境不支持Vulkan");
            // 销毁已创建的窗口
            glfwDestroyWindow(window_);
            // 清空窗口句柄
            window_ = nullptr;
            // 终止 GLFW
            glfwTerminate();
            // 不支持 Vulkan，终止
            return false;
        }  // 结束“不支持 Vulkan”分支
        // 记录窗口创建成功的日志
        SPDLOG_INFO("GLFW窗口创建成功 size={}x{} scale={}",
                    // 日志参数：窗口宽度（已按缩放换算）
                    static_cast<int>(1280 * main_scale_),
                    // 日志参数：窗口高度（已按缩放换算）
                    static_cast<int>(800 * main_scale_),
                    // 日志参数：DPI 内容缩放因子
                    main_scale_);

        // 收集 GLFW 要求的 Vulkan 实例扩展，供后续创建 Vulkan 实例使用。
        ImVector<const char *> extensions;
        // 输出参数：GLFW 要求的实例扩展数量
        uint32_t extensions_count = 0;
        // 取 GLFW 必需的实例扩展名列表（含窗口系统集成所需的扩展）
        const char **glfw_extensions = glfwGetRequiredInstanceExtensions(&extensions_count);
        // 把每个扩展名逐个收集到 ImVector 中
        for (uint32_t i = 0; i < extensions_count; ++i) {
            // 收集当前扩展名
            extensions.push_back(glfw_extensions[i]);
        }

        // 创建 Vulkan 实例、物理/逻辑设备、描述符池、上传命令池与采样器。
        // 创建 Vulkan 实例/设备/描述符池/采样器等核心对象
        SetupVulkan(extensions);

        // 由 GLFW 窗口创建 Vulkan 表面，并据此建立交换链窗口数据。
        // 由 GLFW 窗口创建出的 Vulkan 表面
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        // 把窗口挂到 Vulkan 表面
        VkResult err = glfwCreateWindowSurface(instance_, window_, allocator_, &surface);
        // 检查表面创建结果
        CheckVkResult(err);

        // 帧缓冲宽
        int width = 0;
        // 帧缓冲高
        int height = 0;
        // 查询当前帧缓冲像素尺寸
        glfwGetFramebufferSize(window_, &width, &height);
        // 按表面与尺寸建立交换链窗口数据
        SetupVulkanWindow(surface, width, height);

        // 初始化通用 ImGui 配置，再初始化 GLFW 与 Vulkan 两个 ImGui 后端。
        // 初始化通用 ImGui 样式/配置
        RoboGo::app::InitializeCommonImGui(main_scale_);

        // 初始化 ImGui 的 GLFW 后端（true=安装事件回调）
        ImGui_ImplGlfw_InitForVulkan(window_, true);
        // 组装 Vulkan 后端初始化信息并初始化。
        // 组装 ImGui 的 Vulkan 后端初始化信息
        ImGui_ImplVulkan_InitInfo init_info = {};
        // Vulkan 实例
        init_info.Instance = instance_;
        // 物理设备（GPU）
        init_info.PhysicalDevice = physical_device_;
        // 逻辑设备
        init_info.Device = device_;
        // 使用的队列族索引
        init_info.QueueFamily = queue_family_;
        // 图形/呈现队列
        init_info.Queue = queue_;
        // ImGui 描述符池
        init_info.DescriptorPool = descriptor_pool_;
        // 交换链最小图像数
        init_info.MinImageCount = min_image_count_;
        // 实际图像数
        init_info.ImageCount = main_window_data_.ImageCount;
        // Vulkan 分配器回调（默认空）
        init_info.Allocator = allocator_;
        // 渲染通道
        init_info.PipelineInfoMain.RenderPass = main_window_data_.RenderPass;
        // 子通道索引
        init_info.PipelineInfoMain.Subpass = 0;
        // 多重采样 1x（关闭）
        init_info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        // Vulkan 结果检查回调
        init_info.CheckVkResultFn = CheckVkResult;
        // 初始化 ImGui 的 Vulkan 后端
        ImGui_ImplVulkan_Init(&init_info);

        // 加载内嵌的 ImGui 字体
        RoboGo::app::LoadEmbeddedImGuiFont();
        // 标记后端初始化完成
        initialized_ = true;
        // 初始化成功
        return true;
    }

    /**
     * @brief 释放 Linux 后端所有资源（纹理、ImGui、Vulkan 设备/窗口、GLFW）。
     * @note 思路：先解除输入捕获并等待设备空闲，再释放视频纹理与 ImGui，最后清理 Vulkan 与 GLFW。
     */
    void PlatformBackend::Impl::Shutdown() {
        // 未初始化则没有需要释放的资源
        if (!initialized_) {
            // 提前返回，保证 Shutdown 可重复调用
            return;
        }

        // 退出输入捕获（恢复鼠标）
        SetGameInputCapture(false);

        // 等待设备空闲，确保没有在途命令后再释放资源。
        // 阻塞直到设备完成所有命令
        VkResult err = vkDeviceWaitIdle(device_);
        // 检查等待结果
        CheckVkResult(err);
        // 设备空闲后销毁时间戳查询池，确保没有 GPU 命令仍引用这些查询。
        gpu_timestamps_.Destroy(device_, allocator_);

        // 纹理管理器存在时先输出上传统计并释放纹理资源，再关闭 ImGui 和 Vulkan。
        if (textures_) {
            // 记录独立提交次数及是否请求合并上传，用于比较两条视频上传路径的性能。
            SPDLOG_INFO("视频提交统计 independent_upload_submits={} merge_upload={}",
                        // 读取实际独立 vkQueueSubmit 次数；合并上传不计入该计数。
                        textures_->independent_upload_submits(),
                        // 输出启动配置中的合并开关，而不是运行期时间线降级后的最终状态。
                        performance_settings_.merge_upload_render);
            // 销毁动态纹理环、静态纹理与时间线信号量
            textures_->Shutdown();
            // 释放纹理管理器（必须在 ImGui/Vulkan 销毁前完成）
            textures_.reset();
        }

        // 关闭 ImGui Vulkan 后端
        ImGui_ImplVulkan_Shutdown();
        // 关闭 ImGui GLFW 后端
        ImGui_ImplGlfw_Shutdown();
        // 销毁 ImGui 上下文
        ImGui::DestroyContext();

        // 销毁交换链窗口数据与表面
        CleanupVulkanWindow();
        // 释放 Vulkan 级资源
        CleanupVulkan();

        // 销毁 GLFW 窗口
        glfwDestroyWindow(window_);
        // 清空窗口句柄
        window_ = nullptr;
        // 终止 GLFW 库
        glfwTerminate();
        // 复位初始化标志
        initialized_ = false;
    }

    /**
     * @brief 开始新的一帧，按需重建交换链并处理窗口最小化暂停。
     * @note 思路：当帧缓冲尺寸变化或被标记重建时重新创建/调整交换链窗口；窗口最小化则返回 false 跳过本帧。
     */
    [[nodiscard]] bool PlatformBackend::Impl::BeginFrame() {
        // 帧缓冲宽
        int fb_width = 0;
        // 帧缓冲高
        int fb_height = 0;
        // 查询当前帧缓冲尺寸
        glfwGetFramebufferSize(window_, &fb_width, &fb_height);
        // 尺寸有效时才可能重建交换链
        if (fb_width > 0
            // 高度也必须有效
            && fb_height > 0
            // 被标记为需要重建
            && (swap_chain_rebuild_
                // 或者窗口宽度发生变化
                || main_window_data_.Width != fb_width
                // 或者窗口高度发生变化
                || main_window_data_.Height != fb_height)) {
            // 告知 ImGui 交换链最小图像数，重建时保持一致
            ImGui_ImplVulkan_SetMinImageCount(min_image_count_);
            // 重建或调整交换链窗口数据（Vulkan 实例）
            ImGui_ImplVulkanH_CreateOrResizeWindow(instance_,
                                                  // 物理设备
                                                  physical_device_,
                                                  // 逻辑设备
                                                  device_,
                                                  // 交换链窗口数据结构（表面/交换链/渲染通道都在其中）
                                                  &main_window_data_,
                                                  // 使用该队列族重建
                                                  queue_family_,
                                                  // 内存分配回调
                                                  allocator_,
                                                  // 新的帧缓冲宽度
                                                  fb_width,
                                                  // 新的帧缓冲高度
                                                  fb_height,
                                                  // 最小图像数
                                                  min_image_count_,
                                                  // 额外创建标志 0
                                                  0);
            // Frames 与 FrameSemaphores 是不同数组；SemaphoreCount 可能在重建时缩小，两者都要归零。
            main_window_data_.FrameIndex = 0;
            // 仅在配置启用 GPU 计时且查询池初始化失败时告警；Initialize 内部已处理禁用、周期无效和创建失败。
            main_window_data_.SemaphoreIndex = 0;
            // 清除重建标志
            swap_chain_rebuild_ = false;
        }
        // 窗口被最小化
        if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED) != 0) {
            // 暂停 10ms 避免空转
            ImGui_ImplGlfw_Sleep(10);
            // 本帧跳过渲染
            return false;
        }

        // 启动 ImGui 的 Vulkan 后端帧（准备描述符与缓冲）
        ImGui_ImplVulkan_NewFrame();
        // 启动 ImGui 的 GLFW 后端帧（采集鼠标键盘输入）
        ImGui_ImplGlfw_NewFrame();
        // 开始新的 ImGui 逻辑帧（重置绘制列表）
        ImGui::NewFrame();
        // 本帧可以正常渲染，返回 true
        return true;
    }

}  // namespace RoboGo::platform
