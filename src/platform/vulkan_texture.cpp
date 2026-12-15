// vulkan_texture.cpp：纹理管理的公共部分——构造/销毁、图像与描述符生命周期、槽位查询。
#include "platform/vulkan_texture_internal.hpp"

#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "logging/logging.hpp"

#include <algorithm>
#include <cstring>

namespace RoboGo::platform::detail {

void VulkanTextureManagerImpl::CheckVkResult(const VkResult err) {
    if (err == VK_SUCCESS) return;
    SPDLOG_ERROR("Vulkan错误 result={}", static_cast<int>(err));
    if (err < 0) std::abort();
}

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
    return ++video_timeline_value_;
}

/**
 * @brief 在 CPU 侧等待时间线信号量达到指定值。
 * @note 未启用时间线信号量时直接返回 true，由围栏路径负责同步。
 */
VkResult VulkanTextureManagerImpl::WaitTimelineValue(const uint64_t value,
                                                     const std::uint64_t timeout_ns) const {
    if (!timeline_supported_ || value == 0 || video_timeline_ == VK_NULL_HANDLE) {
        return VK_SUCCESS;
    }
    VkSemaphoreWaitInfo wait_info = {};
    wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wait_info.semaphoreCount = 1;
    wait_info.pSemaphores = &video_timeline_;
    wait_info.pValues = &value;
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
        (void)WaitTimelineValue(std::max(texture.upload_value, texture.last_render_value),
                                UINT64_MAX);
    }
    // 有在途上传时先等待完成，避免释放仍在被 GPU 使用的 staging/命令缓冲。
    if (texture.upload_pending && texture.upload_fence != VK_NULL_HANDLE) {
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        texture.upload_pending = false;
    }
    // 上传围栏存在则销毁
    if (texture.upload_fence != VK_NULL_HANDLE) {
        vkDestroyFence(device_, texture.upload_fence, allocator_);
        texture.upload_fence = VK_NULL_HANDLE;
    }
    if (texture.upload_command != VK_NULL_HANDLE && texture_upload_command_pool_ != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device_, texture_upload_command_pool_, 1, &texture.upload_command);
        texture.upload_command = VK_NULL_HANDLE;
    }
    // 解除常驻映射
    if (texture.staging_mapped != nullptr && texture.staging_memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device_, texture.staging_memory);
        texture.staging_mapped = nullptr;
    }
    // 销毁常驻暂存缓冲
    if (texture.staging_buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, texture.staging_buffer, allocator_);
        texture.staging_buffer = VK_NULL_HANDLE;
    }
    // 释放常驻暂存显存
    if (texture.staging_memory != VK_NULL_HANDLE) {
        vkFreeMemory(device_, texture.staging_memory, allocator_);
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

void VulkanTextureManagerImpl::Initialize(const bool timeline_supported,
                                          const std::size_t ring_size,
                                          const bool merge_upload_render) {
    configured_ring_size_ = std::clamp(ring_size, std::size_t{3},
                                       LinuxDynamicTextureSet::kMaxRingSize);
    udp_video_textures_.ring_size = configured_ring_size_;
    merge_upload_enabled_ = merge_upload_render && timeline_supported;
    timeline_supported_ = false;
    if (timeline_supported) {
        VkSemaphoreTypeCreateInfo type_info = {};
        type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type_info.initialValue = 0;
        VkSemaphoreCreateInfo semaphore_info = {};
        semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semaphore_info.pNext = &type_info;
        if (vkCreateSemaphore(device_, &semaphore_info, allocator_, &video_timeline_) == VK_SUCCESS) {
            timeline_supported_ = true;
            video_timeline_value_ = 0;
        } else {
            video_timeline_ = VK_NULL_HANDLE;
        }
    }
    SPDLOG_INFO("Vulkan 时间线信号量 {}", timeline_supported_ ? "已启用" : "不可用，回退围栏等待");
}

void VulkanTextureManagerImpl::Shutdown() {
    DestroyDynamicTextureSet(udp_video_textures_);
    DestroyVulkanTexture(mini_map_texture_);
    DestroyVulkanTexture(mini_map_terrain_texture_);
    if (video_timeline_ != VK_NULL_HANDLE) {
        vkDestroySemaphore(device_, video_timeline_, allocator_);
        video_timeline_ = VK_NULL_HANDLE;
    }
}

VulkanTextureManager::VulkanTextureManager(VkPhysicalDevice physical_device, VkDevice device,
                                           VkQueue queue, VkCommandPool upload_command_pool,
                                           VkSampler sampler, VkAllocationCallbacks *allocator)
    : impl_(std::make_unique<VulkanTextureManagerImpl>()) {
    impl_->physical_device_ = physical_device;
    impl_->device_ = device;
    impl_->queue_ = queue;
    impl_->texture_upload_command_pool_ = upload_command_pool;
    impl_->video_texture_sampler_ = sampler;
    impl_->allocator_ = allocator;
}

VulkanTextureManager::~VulkanTextureManager() = default;

void VulkanTextureManager::Initialize(const bool timeline_supported, const std::size_t ring_size,
                                     const bool merge_upload_render) {
    impl_->Initialize(timeline_supported, ring_size, merge_upload_render);
}

void VulkanTextureManager::Shutdown() { impl_->Shutdown(); }

std::uint64_t VulkanTextureManager::independent_upload_submits() const {
    return impl_->independent_upload_submits_;
}

app::TextureView VulkanTextureManager::GetTextureView(const app::TextureSlot slot) const {
    return impl_->GetTextureView(slot);
}

bool VulkanTextureManager::timeline_supported() const { return impl_->timeline_supported_; }
VkSemaphore VulkanTextureManager::timeline_semaphore() const { return impl_->video_timeline_; }
uint64_t VulkanTextureManager::AllocateTimelineValue() {
    return impl_->AllocateTimelineValue();
}
bool VulkanTextureManager::WaitTimelineValue(const uint64_t value) const {
    return impl_->WaitTimelineValue(value, UINT64_MAX) == VK_SUCCESS;
}

}  // namespace RoboGo::platform::detail
