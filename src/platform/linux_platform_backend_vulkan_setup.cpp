// linux_platform_backend_vulkan_setup.cpp：Vulkan 实例与逻辑设备创建（含扩展/验证层与描述符池）。
//
// 上下游：GLFW 提供窗口系统所需实例扩展，本文件创建实例、物理/逻辑设备、队列及共享
// Vulkan 基础设施，随后构造纹理管理器并初始化可选的 GPU 时间戳池。
// 关键约束：低于 Vulkan 1.2 时回退 1.0 与 fence 同步；时间线特性必须先查询再启用；
// 描述符池需覆盖 ImGui、最多六个视频槽及两张静态纹理；注入资源由后端统一销毁。
//
// 从 linux_platform_backend.cpp 拆出，Impl 声明见 linux_platform_backend_internal.hpp。
#include "linux_platform_backend_internal.hpp"

namespace RoboGo::platform {

    /**
     * @brief 创建 Vulkan 实例、物理/逻辑设备、描述符池、纹理上传命令池与采样器。
     * @param instance_extensions GLFW 要求的实例级扩展列表（会被按需追加校验扩展），以值传递并在内部补充。
     * @note 思路：枚举可用扩展后创建实例（按需加验证层/可移植位），选取物理设备与队列族，再创建逻辑设备及相关资源。
     */
    void PlatformBackend::Impl::SetupVulkan(ImVector<const char *> instance_extensions) {
        // Vulkan 调用返回码
        VkResult err;

        // 实例创建信息（清零）
        VkInstanceCreateInfo create_info = {};
        // 填写结构体类型，Vulkan 依赖它做校验
        create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;

        // 在 1.2+ 驱动上启用核心时间线信号量；低版本驱动保持 1.0 API 并回退到围栏等待。
        // 实例 API 版本先按 Vulkan 1.0 处理，确保没有版本查询函数的旧驱动仍可继续。
        uint32_t instance_version = VK_API_VERSION_1_0;
        // 通过 vkGetInstanceProcAddr 获取实例版本查询函数；空实例参数用于查询全局函数。
        auto enumerate_instance_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                // 获取 vkEnumerateInstanceVersion 入口地址。
                vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
        // 函数指针非空才调用，避免在不支持该入口的旧加载器上间接调用空地址。
        if (enumerate_instance_version != nullptr) {
            // 让驱动写入其支持的最高实例 API 版本；返回码此处未检查，需作者确认是否可接受。
            enumerate_instance_version(&instance_version);
        }
        // 实例版本最高选 1.2；更高版本对当前功能没有额外需求，低于 1.2 时回退 1.0。
        instance_api_version_ = instance_version >= VK_API_VERSION_1_2
                                        // 支持 1.2 时请求 1.2，以便使用核心时间线信号量特性。
                                        ? VK_API_VERSION_1_2
                                        // 不支持 1.2 时明确使用 1.0，后续设备创建走 fence 兼容路径。
                                        : VK_API_VERSION_1_0;
        // 应用信息结构先零初始化，再填写实例创建所需字段。
        VkApplicationInfo application_info = {};
        // 标记应用信息结构类型，供驱动读取后续字段。
        application_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        // 向驱动报告应用名称 RoboGo。
        application_info.pApplicationName = "RoboGo";
        // 报告应用版本 1.0.0。
        application_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        // 引擎名称同样使用 RoboGo，便于驱动和诊断工具识别。
        application_info.pEngineName = "RoboGo";
        // 报告引擎版本 1.0.0。
        application_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        // 使用前面选定的实例 API 版本，避免请求超过驱动能力的版本。
        application_info.apiVersion = instance_api_version_;
        // 把应用信息链接到实例创建信息。
        create_info.pApplicationInfo = &application_info;

        // 枚举实例级扩展，据此补充必要的可选扩展（如属性查询 2、可移植枚举）。
        uint32_t properties_count = 0;
        // 用于存放实例级扩展属性列表
        ImVector<VkExtensionProperties> properties;
        // 第一次调用只查询可用扩展的数量
        vkEnumerateInstanceExtensionProperties(nullptr, &properties_count, nullptr);
        // 按数量预分配空间
        properties.resize(properties_count);
        // 第二次调用把扩展属性真正写入缓冲
        err = vkEnumerateInstanceExtensionProperties(nullptr, &properties_count, properties.Data);
        // 检查枚举结果
        CheckVkResult(err);

        // 可用则启用“设备属性查询 2”扩展（后续查询特性需要它）
        if (IsExtensionAvailable(properties, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            // 把它加入启用的扩展列表
            instance_extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        }
// 平台相关：可移植性枚举扩展（部分平台的 Vulkan 实现需要）
#ifdef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
        // 该平台提供此扩展时才启用
        if (IsExtensionAvailable(properties, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            // 加入扩展列表
            instance_extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            // 打开可移植设备枚举标志
            create_info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
#endif

// 调试构建：启用校验层与调试报告扩展
#ifdef APP_USE_VULKAN_DEBUG_REPORT
        // 要启用的层：Khronos 官方校验层
        const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
        // 启用 1 个层
        create_info.enabledLayerCount = 1;
        // 指向层名数组
        create_info.ppEnabledLayerNames = layers;
        // 追加调试报告扩展，用于接收校验层消息
        instance_extensions.push_back("VK_EXT_debug_report");
#endif

        // 启用扩展的数量
        create_info.enabledExtensionCount = static_cast<uint32_t>(instance_extensions.Size);
        // 指向扩展名数组
        create_info.ppEnabledExtensionNames = instance_extensions.Data;
        // 创建 Vulkan 实例（含前述收集的扩展与验证层）。
        err = vkCreateInstance(&create_info, allocator_, &instance_);
        // 检查实例创建结果
        CheckVkResult(err);

// 调试构建：注册调试报告回调
#ifdef APP_USE_VULKAN_DEBUG_REPORT
        // 通过实例函数指针创建调试报告回调（捕获验证层日志）。
        auto *create_debug_report_callback =
                // 通过实例函数指针取得扩展函数地址（该扩展不在核心头文件中声明）
                reinterpret_cast<PFN_vkCreateDebugReportCallbackEXT>(vkGetInstanceProcAddr(instance_, "vkCreateDebugReportCallbackEXT"));
        // 断言函数地址获取成功
        IM_ASSERT(create_debug_report_callback != nullptr);
        // 调试回调的创建信息（清零）
        VkDebugReportCallbackCreateInfoEXT debug_report_ci = {};
        // 填写结构体类型
        debug_report_ci.sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT;
        // 只关心错误级消息
        debug_report_ci.flags = VK_DEBUG_REPORT_ERROR_BIT_EXT
                                // 以及警告级消息
                                | VK_DEBUG_REPORT_WARNING_BIT_EXT
                                // 以及性能警告级消息
                                | VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT;
        // 指定回调函数
        debug_report_ci.pfnCallback = DebugReportCallback;
        // 把后端指针作为用户数据传入回调
        debug_report_ci.pUserData = this;
        // 创建调试报告回调对象
        err = create_debug_report_callback(instance_, &debug_report_ci, allocator_, &debug_report_);
        // 检查创建结果
        CheckVkResult(err);
#endif

        // 由 ImGui 辅助函数选择一块合适的 GPU
        physical_device_ = ImGui_ImplVulkanH_SelectPhysicalDevice(instance_);
        // 断言确实选中了物理设备
        IM_ASSERT(physical_device_ != VK_NULL_HANDLE);

        // 选择同时支持图形与呈现的队列族
        queue_family_ = ImGui_ImplVulkanH_SelectQueueFamilyIndex(physical_device_);
        // 断言队列族索引有效
        IM_ASSERT(queue_family_ != static_cast<uint32_t>(-1));

        // 逻辑设备要启用的扩展列表
        ImVector<const char *> device_extensions;
        // 交换链支持是呈现所必需的扩展
        device_extensions.push_back("VK_KHR_swapchain");
// 平台相关：可移植性子集扩展
#ifdef VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME
        // 复用变量，先清零
        properties_count = 0;
        // 查询设备级扩展数量
        vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &properties_count, nullptr);
        // 按数量预分配空间
        properties.resize(properties_count);
        // 把设备扩展属性写入缓冲
        vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &properties_count, properties.Data);
        // 设备支持该扩展时才启用
        if (IsExtensionAvailable(properties, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
            // 加入设备扩展列表
            device_extensions.push_back(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
        }
#endif

        // 查询并启用时间线信号量特性（仅 1.2+ 实例 API 可用）。
        // 时间线信号量特性结构先零初始化，再通过 features2.pNext 查询。
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features = {};
        // 标记该结构为物理设备时间线信号量特性。
        timeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        // 先假设不可用，只有查询确认 timelineSemaphore 为 VK_TRUE 才启用。
        bool timeline_supported = false;
        // 物理设备特性 2 查询及核心时间线特性只在 1.2+ 实例路径使用。
        if (instance_api_version_ >= VK_API_VERSION_1_2) {
            // 物理设备特性 2 结构用于链接扩展特性查询链。
            VkPhysicalDeviceFeatures2 features2 = {};
            // 标记物理设备特性 2 结构类型。
            features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            // 把时间线特性结构挂到查询链，驱动会填充其中的支持位。
            features2.pNext = &timeline_features;
            // 查询所选物理设备的特性；该入口无 VkResult 返回值，支持位以驱动填充结果为准。
            vkGetPhysicalDeviceFeatures2(physical_device_, &features2);
            // 只有驱动明确报告时间线信号量可用时才请求启用。
            timeline_supported = timeline_features.timelineSemaphore == VK_TRUE;
        }

        // 队列优先级：单队列取最高
        const float queue_priority[] = {1.0f};
        // 队列创建信息（清零）
        VkDeviceQueueCreateInfo queue_info = {};
        // 填写结构体类型
        queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        // 使用前面选定的队列族
        queue_info.queueFamilyIndex = queue_family_;
        // 只创建一个队列
        queue_info.queueCount = 1;
        // 指向优先级数组
        queue_info.pQueuePriorities = queue_priority;

        // 逻辑设备创建信息（清零）
        VkDeviceCreateInfo device_create_info = {};
        // 填写结构体类型
        device_create_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        // 创建 1 个队列
        device_create_info.queueCreateInfoCount = 1;
        // 指向队列创建信息
        device_create_info.pQueueCreateInfos = &queue_info;
        // 启用扩展的数量
        device_create_info.enabledExtensionCount = static_cast<uint32_t>(device_extensions.Size);
        // 指向扩展名数组
        device_create_info.ppEnabledExtensionNames = device_extensions.Data;
        // 仅在硬件支持时把时间线特性加入逻辑设备创建链。
        if (timeline_supported) {
            // 创建设备时同时请求时间线信号量特性
            device_create_info.pNext = &timeline_features;
        }
        // 创建逻辑设备
        err = vkCreateDevice(physical_device_, &device_create_info, allocator_, &device_);
        // 检查创建结果
        CheckVkResult(err);
        // 取出该队列族第 0 个队列的句柄
        vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

        // 8 是 ImGui 字体/图集的最低预留；UDP 环最多 6 槽，另有小地图与地形两张静态纹理。
        // maxSets 必须覆盖“一个描述符集合对应一张纹理”的实际分配，不能只按 4 槽估算。
        // 描述符池至少为 6 个 UDP 视频槽预留 sampled image 集合。
        constexpr uint32_t kMaxVideoRingSlots = 6;
        // 额外为小地图底图和地形叠加两张静态纹理预留集合。
        constexpr uint32_t kStaticTextureCount = 2;
        // sampled image 池容量取 ImGui 最低预留、视频环上限和两张静态纹理之和。
        const uint32_t sampled_image_pool_size =
                // IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE 是 ImGui 自身所需最低数量。
                IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE +
                // 视频与静态纹理均按一个描述符集合一张图估算，不能漏掉实际环槽。
                kMaxVideoRingSlots + kStaticTextureCount;
        // sampler 类型池采用与 sampled image 相同的总槽位上限。
        const uint32_t sampler_pool_size =
                // 保留 ImGui 对 sampler 描述符的最低需求。
                IMGUI_IMPL_VULKAN_MINIMUM_SAMPLER_POOL_SIZE +
                // 为每个动态或静态纹理可能使用的 sampler 描述符预留空间。
                kMaxVideoRingSlots + kStaticTextureCount;
        // 描述符池包含 sampled image 与 sampler 两种类型，数量分别由上面的容量公式给出。
        VkDescriptorPoolSize pool_sizes[] = {
                // 第一项为每张纹理的 sampled image 描述符预留数量。
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampled_image_pool_size},
                // 第二项为对应 sampler 描述符预留数量。
                {VK_DESCRIPTOR_TYPE_SAMPLER, sampler_pool_size},
        };
        // 描述符池创建信息（清零）
        VkDescriptorPoolCreateInfo pool_info = {};
        // 填写结构体类型
        pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        // 允许单独释放描述符集（纹理销毁时需要归还）
        pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        // 池尺寸条目数量
        pool_info.poolSizeCount = static_cast<uint32_t>(IM_ARRAYSIZE(pool_sizes));
        // 指向池尺寸数组
        pool_info.pPoolSizes = pool_sizes;
        // 最大描述符集数量，下面累加得到
        pool_info.maxSets = 0;
        // 遍历各描述符类型的数量
        for (const auto &pool_size : pool_sizes)
            // 累加得到池可分配的描述符集总数
            pool_info.maxSets += pool_size.descriptorCount;
        // 创建描述符池
        err = vkCreateDescriptorPool(device_, &pool_info, allocator_, &descriptor_pool_);
        // 检查创建结果
        CheckVkResult(err);

        // 创建用于纹理上传的专用命令池（可重置命令缓冲）。
        VkCommandPoolCreateInfo command_pool_info = {};
        // 填写结构体类型
        command_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        // 允许单独重置命令缓冲，便于反复录制上传命令
        command_pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        // 命令池归属的队列族
        command_pool_info.queueFamilyIndex = queue_family_;
        // 创建纹理上传专用的命令池
        err = vkCreateCommandPool(device_, &command_pool_info, allocator_, &texture_upload_command_pool_);
        // 检查创建结果
        CheckVkResult(err);

        // 创建线性过滤、钳制边缘的视频纹理采样器。
        VkSamplerCreateInfo sampler_info = {};
        // 填写结构体类型
        sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        // 放大时线性插值，视频缩放更平滑
        sampler_info.magFilter = VK_FILTER_LINEAR;
        // 缩小时同样线性插值
        sampler_info.minFilter = VK_FILTER_LINEAR;
        // Mip 之间线性混合（本纹理只有一级，影响很小）
        sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        // U 方向越界采样钳制到边缘，避免出现重复内容
        sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        // V 方向同样钳制
        sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        // W 方向同样钳制
        sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        // 最小 LOD 设得很小，等价于不做下限限制
        sampler_info.minLod = -1000.0f;
        // 最大 LOD 设得很大，等价于不做上限限制
        sampler_info.maxLod = 1000.0f;
        // 关闭各向异性过滤
        sampler_info.maxAnisotropy = 1.0f;
        // 创建视频纹理采样器
        err = vkCreateSampler(device_, &sampler_info, allocator_, &video_texture_sampler_);
        // 检查创建结果
        CheckVkResult(err);

        // 纹理管理独立成模块：图像/视图/显存/上传环/描述符都放在 VulkanTextureManager 内。
        textures_ = std::make_unique<RoboGo::platform::detail::VulkanTextureManager>(
                // 注入物理设备、逻辑设备、队列和上传命令池，纹理管理器不拥有这些基础设施。
                physical_device_, device_, queue_, texture_upload_command_pool_,
                // 注入后端统一创建的采样器和分配回调，保证纹理描述符与主渲染使用相同上下文。
                video_texture_sampler_, allocator_);
        // 配置纹理环与合并上传策略，并根据设备能力创建时间线信号量。
        textures_->Initialize(timeline_supported,
                              // 视频环大小来自性能配置，实现内部还会限制到支持范围。
                              static_cast<std::size_t>(performance_settings_.video_ring_size),
                              // 合并上传仅在请求开启且时间线实际可用时生效。
                              performance_settings_.merge_upload_render);
        // 性能开关与初始化结果共同决定是否启用 GPU 时间戳。
        if (performance_settings_.gpu_timestamps &&
            // enabled 实参固定为 true，因为外层已经检查用户配置；返回 false 表示不可用而非致命错误。
            !gpu_timestamps_.Initialize(device_, physical_device_, allocator_, true)) {
            // 初始化失败仅降级 GPU 指标，CPU 性能统计和正常渲染继续运行。
            SPDLOG_WARN("GPU timestamp 不可用，继续使用 CPU 性能指标");
        }
    }

}  // namespace RoboGo::platform
