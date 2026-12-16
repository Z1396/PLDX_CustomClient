// vulkan_texture.cpp：纹理管理的公共部分——构造/销毁、图像与描述符生命周期、槽位查询。
//
// 上下游：接收应用层的 VideoFrame / DecodedImage，向 ImGui 主渲染提供描述符集和尺寸；
// 物理设备、逻辑设备、队列、上传命令池与采样器均由 Linux 平台后端注入。
// 关键约束：接口只在渲染主线程使用；销毁前等待时间线或 fence；管理器不拥有注入的
// 设备、队列、命令池和采样器；时间线创建失败时必须保持 fence 回退路径可用。
#include "platform/vulkan_texture_internal.hpp"

#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "logging/logging.hpp"

#include <algorithm>
#include <cstring>

namespace RoboGo::platform::detail {

/**
 * @brief 检查 Vulkan API 返回值，失败时打 ERROR 并对负值直接 abort（致命错误，无可恢复）。
 * @param err vk* 系列调用返回值；VK_SUCCESS 直接跳过。
 */
void VulkanTextureManagerImpl::CheckVkResult(const VkResult err) {
    // VK_SUCCESS 是唯一成功返回码，直接继续执行。
    if (err == VK_SUCCESS) return;
    // 先记录所有非成功结果；正值或非负值是否可恢复由具体调用路径判断。
    SPDLOG_ERROR("Vulkan错误 result={}", static_cast<int>(err));
    // 负值是 VK_ERROR_*，属于不可恢复的致命错误，直接中止避免后续 UB。
    if (err < 0) std::abort();
}

/**
 * @brief 在物理设备的全部内存类型中找出同时满足"属性掩码完整包含"和"类型在资源允许掩码内"的那一个。
 * @param type_filter vkGetBufferMemoryRequirements/vkGetImageMemoryRequirements 返回的 memoryTypeBits。
 * @param properties 需要包含的 VkMemoryPropertyFlags（如 HOST_VISIBLE | HOST_COHERENT）。
 * @return 匹配的内存类型索引；全部遍历完无匹配时返回 static_cast<uint32_t>(-1)。
 * @note 线性遍历（物理设备最多 32 种），热路径之外调用。
 */
uint32_t VulkanTextureManagerImpl::FindMemoryType(const uint32_t type_filter, const VkMemoryPropertyFlags properties) const {
    // 物理设备内存属性
    VkPhysicalDeviceMemoryProperties memory_properties;
    // 查询设备可用内存类型
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &memory_properties);
    // 遍历物理设备的全部内存类型
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
        // 属性位必须完整包含期望的属性
        if ((memory_properties.memoryTypes[i].propertyFlags & properties) == properties
            // 并且该内存类型必须在资源允许的掩码内
            && (type_filter & (1u << i))) {
            // 命中则返回该内存类型索引
            return i;
        }
    }
    // 无匹配时返回 -1，调用方应视为错误
    return static_cast<uint32_t>(-1);
}

/**
 * @brief 分配下一个时间线信号量值（只在主线程提交路径调用）。
 */
uint64_t VulkanTextureManagerImpl::AllocateTimelineValue() {
    // 先自增再返回，保证第一个有效时间线值为 1。
    return ++video_timeline_value_;
}

/**
 * @brief 在 CPU 侧等待时间线信号量达到指定值。
 * @note 未启用时间线信号量时直接返回 true，由围栏路径负责同步。
 */
VkResult VulkanTextureManagerImpl::WaitTimelineValue(const uint64_t value,
                                                     // 参数续行：等待超时（纳秒）。
                                                     const std::uint64_t timeout_ns) const {
    // 未启用时间线、等待值为 0 或句柄为空时无需 GPU 等待，直接返回成功。
    if (!timeline_supported_ || value == 0 || video_timeline_ == VK_NULL_HANDLE) {
        // 返回 VK_SUCCESS 让上层把该情况视为“没有待等待工作”。
        return VK_SUCCESS;
    }
    // 时间线等待信息先零初始化。
    VkSemaphoreWaitInfo wait_info = {};
    // 填写信号量等待结构类型。
    wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    // 本次只等待一个共享时间线信号量。
    wait_info.semaphoreCount = 1;
    // 指定共享视频时间线句柄。
    wait_info.pSemaphores = &video_timeline_;
    // 指定要达到的目标值；pValues 与信号量数组逐项对应。
    wait_info.pValues = &value;
    // 调用 vkWaitSemaphores，并把调用方给出的超时原样传给驱动。
    return vkWaitSemaphores(device_, &wait_info, timeout_ns);
}


/**
 * @brief 销毁一张 Vulkan 纹理占用的全部资源（描述符集、视图、图像、显存），并复位结构体字段。
 * @param texture 目标纹理（引用，所有句柄会被复位为空句柄）。
 * @note 思路：逐项判空后调用对应的 vkDestroy / vkFree 系列函数，最后把句柄置回 VK_NULL_HANDLE、宽高归零、ready 置 false，保证 texture 回到「未创建」状态可安全复用。
 */
void VulkanTextureManagerImpl::DestroyVulkanTexture(LinuxVideoTexture &texture) {
    // 时间线模式下先等最近一次上传/渲染完成，避免销毁仍在使用的图像与 staging。
    if (timeline_supported_) {
        // 等待该槽最近的上传与渲染时间线值都完成，避免销毁仍可能被 GPU 引用的资源。
        (void)WaitTimelineValue(std::max(texture.upload_value, texture.last_render_value),
                                // 等待超时参数续行：无限等待。
                                UINT64_MAX);
    }
    // 有在途上传时先等待完成，避免释放仍在被 GPU 使用的 staging/命令缓冲。
    if (texture.upload_pending && texture.upload_fence != VK_NULL_HANDLE) {
        // fence 回退路径在上传未完成时无限等待；此处忽略返回值，销毁流程仍继续，需作者确认错误处理是否充分。
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        // CPU 已确认等待结束，清除 fence 在途标记。
        texture.upload_pending = false;
    }
    // 上传围栏存在则销毁
    if (texture.upload_fence != VK_NULL_HANDLE) {
        // 销毁该槽复用的上传围栏。
        vkDestroyFence(device_, texture.upload_fence, allocator_);
        // 立即置空，避免重复销毁。
        texture.upload_fence = VK_NULL_HANDLE;
    }
    // 命令缓冲和上传命令池都有效时才执行释放。
    if (texture.upload_command != VK_NULL_HANDLE && texture_upload_command_pool_ != VK_NULL_HANDLE) {
        // 把该槽常驻上传命令缓冲归还给后端命令池。
        vkFreeCommandBuffers(device_, texture_upload_command_pool_, 1, &texture.upload_command);
        // 清空命令缓冲句柄，防止后续重复释放。
        texture.upload_command = VK_NULL_HANDLE;
    }
    // 解除常驻映射
    if (texture.staging_mapped != nullptr && texture.staging_memory != VK_NULL_HANDLE) {
        // 解除 staging 显存的 CPU 常驻映射；此后不得再写入 staging_mapped。
        vkUnmapMemory(device_, texture.staging_memory);
        // 映射指针置空，标记 CPU 不可再访问。
        texture.staging_mapped = nullptr;
    }
    // 销毁常驻暂存缓冲
    if (texture.staging_buffer != VK_NULL_HANDLE) {
        // 销毁主机可见的暂存缓冲。
        vkDestroyBuffer(device_, texture.staging_buffer, allocator_);
        // 清空暂存缓冲句柄。
        texture.staging_buffer = VK_NULL_HANDLE;
    }
    // 释放常驻暂存显存
    if (texture.staging_memory != VK_NULL_HANDLE) {
        // 释放暂存缓冲对应的主机可见显存。
        vkFreeMemory(device_, texture.staging_memory, allocator_);
        // 清空暂存显存句柄。
        texture.staging_memory = VK_NULL_HANDLE;
    }
    // 有描述符集则先从 ImGui 注销
    if (texture.descriptor_set != VK_NULL_HANDLE) {
        // 把描述符集归还给 ImGui 的描述符池
        ImGui_ImplVulkan_RemoveTexture(texture.descriptor_set);
    }
    // 图像视图存在则销毁
    if (texture.view != VK_NULL_HANDLE) {
        // 销毁图像视图
        vkDestroyImageView(device_, texture.view, allocator_);
    }
    // 图像存在则销毁
    if (texture.image != VK_NULL_HANDLE) {
        // 销毁图像
        vkDestroyImage(device_, texture.image, allocator_);
    }
    // 显存存在则释放
    if (texture.memory != VK_NULL_HANDLE) {
        // 释放显存
        vkFreeMemory(device_, texture.memory, allocator_);
    }  // 结束显存释放

    // 复位图像句柄
    texture.image = VK_NULL_HANDLE;
    // 复位视图句柄
    texture.view = VK_NULL_HANDLE;
    // 复位显存句柄
    texture.memory = VK_NULL_HANDLE;
    // 复位描述符集句柄
    texture.descriptor_set = VK_NULL_HANDLE;
    // 复位暂存缓冲句柄
    texture.staging_buffer = VK_NULL_HANDLE;
    // 复位暂存显存句柄
    texture.staging_memory = VK_NULL_HANDLE;
    // 复位映射指针
    texture.staging_mapped = nullptr;
    // 复位 flush 标记
    texture.staging_needs_flush = false;
    // 复位命令缓冲句柄
    texture.upload_command = VK_NULL_HANDLE;
    // 复位围栏句柄
    texture.upload_fence = VK_NULL_HANDLE;
    // 清除在途标记
    texture.upload_pending = false;
    // 复位时间线上传值
    texture.upload_value = 0;
    // 复位时间线渲染值
    texture.last_render_value = 0;
    // 宽度归零
    texture.width = 0;
    // 高度归零
    texture.height = 0;
    // 标记为不可用
    texture.ready = false;
}

/**
 * @brief 为已创建好的 Vulkan 图像视图登记 ImGui 描述符集，使其可作为纹理被 ImGui 绘制。
 * @param texture 已创建图像视图的纹理（引用，其 descriptor_set 会被写入）。
 * @note 思路：调用 ImGui_ImplVulkan_AddTexture，指定图像布局为 SHADER_READ_ONLY_OPTIMAL（只读采样），返回的 VkDescriptorSet
 *        即 ImGui 绘制时使用的纹理句柄。
 */
void VulkanTextureManagerImpl::CreateVideoDescriptorSet(LinuxVideoTexture &texture) {
    // 向 ImGui 登记纹理，返回可用的描述符集
    texture.descriptor_set = ImGui_ImplVulkan_AddTexture(
            // 被采样的图像视图
            texture.view,
            // 采样时图像必须处于只读布局
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

/**
 * @brief 由视频纹理构建供 ImGui 使用的 TextureView（描述符集句柄 + 像素尺寸）。
 * @param texture 源视频纹理（含描述符集与宽高）。
 * @note 思路：把 ImGui 描述符集（VkDescriptorSet）转为 ImTextureID 填入纹理引用，并携带宽高。
 * @return TextureView；若描述符集为空则返回仅含尺寸 0 的视图。
 */
RoboGo::app::TextureView VulkanTextureManagerImpl::BuildTextureView(const LinuxVideoTexture &texture) {
    // 构造供 ImGui 使用的纹理视图
    RoboGo::app::TextureView texture_view;
    // 描述符集有效时才提供可用的纹理引用
    if (texture.descriptor_set != VK_NULL_HANDLE) {
        // 描述符集转为 ImTextureID
        texture_view.texture_ref = ImTextureRef(reinterpret_cast<ImTextureID>(texture.descriptor_set));
    }
    // 携带像素尺寸
    texture_view.size = ImVec2(static_cast<float>(texture.width), static_cast<float>(texture.height));
    // 返回纹理视图
    return texture_view;
}

/**
 * @brief 获取指定纹理槽当前应显示的纹理视图。
 * @param slot 目标纹理槽。
 * @note 思路：动态纹理取 current_index 指向的一张，静态纹理直接取 mini_map_texture_。
 * @return TextureView（描述符集句柄 + 尺寸）；若无有效纹理返回空视图。
 */
app::TextureView VulkanTextureManagerImpl::GetTextureView(const app::TextureSlot slot) const {
    // 按槽位返回对应的纹理视图
    switch (slot) {
        // UDP 视频槽
        case RoboGo::app::TextureSlot::UdpVideo:
            // 取当前正在显示的那一张 UDP 纹理
            return BuildTextureView(udp_video_textures_.textures[udp_video_textures_.current_index]);
        // 小地图槽
        case RoboGo::app::TextureSlot::MiniMap:
            // 小地图是静态纹理，直接取它
            return BuildTextureView(mini_map_texture_);
        // 地形分层叠加槽
        case RoboGo::app::TextureSlot::MiniMapTerrain:
            // 叠加层同样是静态纹理
            return BuildTextureView(mini_map_terrain_texture_);
    }
    // 未命中任何槽位，返回空视图
    return {};
}

/**
 * @brief 初始化纹理管理器的运行时参数：纹理环容量、merge 模式、时间线信号量。
 * @param timeline_supported 物理设备是否支持 timeline semaphore；初始化失败仍会继续，但 merge 模式不可用。
 * @param ring_size UDP 视频动态纹理环槽数；会被 clamp 到 [3, kMaxRingSize]。
 * @param merge_upload_render 是否尝试把上传与主渲染合并提交（仅 timeline 可用时生效）。
 * @note timeline 信号量创建失败会优雅降级为 fence 等待，不会阻止管理器继续工作。
 */
void VulkanTextureManagerImpl::Initialize(const bool timeline_supported,
                                          // 参数续行：纹理环容量。
                                          const std::size_t ring_size,
                                          // 参数续行：是否合并上传与渲染提交。
                                          const bool merge_upload_render) {
    // 把实际环大小限制在 3 到 6 之间，防止配置过小导致复用等待或过大超出描述符预留。
    configured_ring_size_ = std::clamp(ring_size, std::size_t{3},
                                       // 环容量钳制到最大环大小。
                                       LinuxDynamicTextureSet::kMaxRingSize);
    // 同步到视频环状态，后续创建环时使用该实际容量。
    udp_video_textures_.ring_size = configured_ring_size_;
    // 合并上传只有在用户请求且时间线能力存在时才可能启用。
    merge_upload_enabled_ = merge_upload_render && timeline_supported;
    // 先把运行期时间线状态设为 false，只有创建成功后才重新置真。
    timeline_supported_ = false;
    // 设备支持时间线时才尝试创建，否则直接保留 fence 回退路径。
    if (timeline_supported) {
        // 时间线信号量类型创建信息先零初始化。
        VkSemaphoreTypeCreateInfo type_info = {};
        // 填写信号量类型结构的 sType。
        type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        // 指定创建的是 TIMELINE 而不是普通二值信号量。
        type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        // 时间线初始值为 0，与“无提交/无需等待”的保留值一致。
        type_info.initialValue = 0;
        // 普通信号量创建信息作为 pNext 链的根结构。
        VkSemaphoreCreateInfo semaphore_info = {};
        // 填写信号量创建信息的 sType。
        semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        // 把时间线类型信息链接到普通创建信息。
        semaphore_info.pNext = &type_info;
        // 只有创建返回 VK_SUCCESS 才认为时间线可用；失败时不阻断纹理管理器初始化。
        if (vkCreateSemaphore(device_, &semaphore_info, allocator_, &video_timeline_) == VK_SUCCESS) {
            // 标记后续上传与渲染可以使用时间线同步。
            timeline_supported_ = true;
            // 创建成功后把分配计数器归零，与信号量初始值保持一致。
            video_timeline_value_ = 0;
        // 创建失败走降级分支。
        } else {
            // 驱动可能改写句柄，失败后显式置空，禁止后续等待或提交使用。
            video_timeline_ = VK_NULL_HANDLE;
        }
    }
    // 输出最终同步路径，便于确认是否发生时间线创建失败回退。
    SPDLOG_INFO("Vulkan 时间线信号量 {}", timeline_supported_ ? "已启用" : "不可用，回退围栏等待");
}

/**
 * @brief 销毁纹理管理器持有的全部 GPU 资源（纹理环、静态纹理、时间线信号量）。
 * @note 调用顺序先销毁纹理环（内部每张纹理会先等待其在途上传完成），
 *       再销毁静态纹理（小地图/地形叠加），最后销毁时间线信号量。
 */
void VulkanTextureManagerImpl::Shutdown() {
    // 先销毁整个 UDP 视频环；其内部会逐槽等待在途 GPU 工作。
    DestroyDynamicTextureSet(udp_video_textures_);
    // 销毁小地图底图静态纹理。
    DestroyVulkanTexture(mini_map_texture_);
    // 销毁小地图地形叠加纹理。
    DestroyVulkanTexture(mini_map_terrain_texture_);
    // 共享时间线存在时最后销毁，确保前面的纹理等待不再需要它。
    if (video_timeline_ != VK_NULL_HANDLE) {
        // 销毁所有槽共用的时间线信号量。
        vkDestroySemaphore(device_, video_timeline_, allocator_);
        // 清空句柄，使重复 Shutdown 安全。
        video_timeline_ = VK_NULL_HANDLE;
    }
}

/**
 * @brief 构造：保存 Vulkan 设备对象到 impl_，但不创建任何 GPU 资源。
 * @param physical_device 物理设备句柄；impl_ 内部用于查询内存类型。
 * @param device 逻辑设备句柄；所有 vkCreate 系列 / vkAllocate 系列调用都通过它。
 * @param queue 上传队列（TRANSFER 族），merge 模式也用它提交上传命令。
 * @param upload_command_pool 上传命令缓冲池（PRIMARY 级别）。
 * @param sampler 采样器句柄（VkSampler）；描述符集创建时传入。
 * @param allocator Vulkan 分配回调；nullptr 时使用默认分配器。
 * @note 初始化和纹理创建都推迟到 Initialize() 与上传时，构造只做参数透传。
 */
VulkanTextureManager::VulkanTextureManager(VkPhysicalDevice physical_device, VkDevice device,
                                           // 构造参数续行：上传队列与命令缓冲池。
                                           VkQueue queue, VkCommandPool upload_command_pool,
                                           // 构造参数续行：采样器与分配回调。
                                           VkSampler sampler, VkAllocationCallbacks *allocator)
    // 初始化 PIMPL 实现对象。
    : impl_(std::make_unique<VulkanTextureManagerImpl>()) {
    // 保存物理设备，供后续内存类型查询使用。
    impl_->physical_device_ = physical_device;
    // 保存逻辑设备，纹理图像、缓冲和同步对象都通过它创建。
    impl_->device_ = device;
    // 保存上传与渲染共享队列；本管理器不负责队列选择。
    impl_->queue_ = queue;
    // 保存后端上传命令池，后续只分配和释放纹理命令缓冲。
    impl_->texture_upload_command_pool_ = upload_command_pool;
    // 保存后端采样器；当前描述符登记由 ImGui 使用固定布局。
    impl_->video_texture_sampler_ = sampler;
    // 保存可选分配回调，其生命周期由后端保证。
    impl_->allocator_ = allocator;
}

/** 析构：impl_ unique_ptr 自动销毁，其析构顺序已在 impl_ 内部 Shutdown 里处理。 */
VulkanTextureManager::~VulkanTextureManager() = default;

/** 委托 impl_->Initialize，设置纹理环容量与 merge 模式。 */
void VulkanTextureManager::Initialize(const bool timeline_supported, const std::size_t ring_size,
                                     // 参数续行：是否合并上传与渲染提交。
                                     const bool merge_upload_render) {
    // 把环大小、合并开关和时间线能力交给实现体完成实际初始化。
    impl_->Initialize(timeline_supported, ring_size, merge_upload_render);
}

/** 委托 impl_->Shutdown，销毁纹理环、静态纹理与时间线信号量。 */
void VulkanTextureManager::Shutdown() { impl_->Shutdown(); }

/** 独立上传提交次数计数器（merge 模式生效前可能大于 0）。 */
std::uint64_t VulkanTextureManager::independent_upload_submits() const {
    // 读取渲染线程维护的独立上传提交累计值。
    return impl_->independent_upload_submits_;
}

/** 从纹理环/静态纹理中取出指定槽位的 TextureView（描述符集 + 尺寸）。 */
app::TextureView VulkanTextureManager::GetTextureView(const app::TextureSlot slot) const {
    // 按应用层纹理槽取得当前描述符与尺寸快照。
    return impl_->GetTextureView(slot);
}

/** 是否启用了时间线信号量（物理设备支持且初始化成功）。 */
bool VulkanTextureManager::timeline_supported() const { return impl_->timeline_supported_; }
/** 时间线信号量句柄（未启用时为 VK_NULL_HANDLE），供渲染提交等待上传用。 */
VkSemaphore VulkanTextureManager::timeline_semaphore() const { return impl_->video_timeline_; }
/** 分配下一个时间线信号量值（只在主线程提交路径调用，不做多线程并发）。 */
uint64_t VulkanTextureManager::AllocateTimelineValue() {
    // 转发时间线值分配，调用方负责让返回值与一次提交对应。
    return impl_->AllocateTimelineValue();
}
/** CPU 侧等待时间线信号量达到指定值；未启用时直接返回 true（由围栏负责同步）。 */
bool VulkanTextureManager::WaitTimelineValue(const uint64_t value) const {
    // 无限等待指定时间线值，只有底层返回 VK_SUCCESS 才向公共接口报告 true。
    return impl_->WaitTimelineValue(value, UINT64_MAX) == VK_SUCCESS;
}

}  // namespace RoboGo::platform::detail
