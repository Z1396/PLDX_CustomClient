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
    VkPhysicalDeviceMemoryProperties memory_properties;  // 物理设备内存属性
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &memory_properties);  // 查询设备可用内存类型
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {  // 遍历物理设备的全部内存类型
        if ((memory_properties.memoryTypes[i].propertyFlags & properties) == properties  // 属性位必须完整包含期望的属性
            && (type_filter & (1u << i))) {  // 并且该内存类型必须在资源允许的掩码内
            return i;  // 命中则返回该内存类型索引
        }
    }
    return static_cast<uint32_t>(-1);  // 无匹配时返回 -1，调用方应视为错误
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
bool VulkanTextureManagerImpl::WaitTimelineValue(const uint64_t value) const {
    if (!timeline_supported_ || value == 0 || video_timeline_ == VK_NULL_HANDLE) {
        return true;
    }
    VkSemaphoreWaitInfo wait_info = {};
    wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wait_info.semaphoreCount = 1;
    wait_info.pSemaphores = &video_timeline_;
    wait_info.pValues = &value;
    return vkWaitSemaphores(device_, &wait_info, UINT64_MAX) == VK_SUCCESS;
}

/**
 * @brief 从内存 RGBA 像素创建 Vulkan 图像并上传（经暂存缓冲 + 命令缓冲拷贝，含布局屏障转换）。
 * @param data 源像素（RGBA8）；width/height —— 尺寸；texture —— 输出纹理（引用，成功时填充图像/视图/显存）。
 * @note 思路：建设备本地图像并分配显存，建图像视图；再用可映射的暂存缓冲写入像素，提交拷贝与屏障命令后等待完成。
 * @return true 创建并上传成功，false 任一步（图像/显存/视图/缓冲/映射）失败。
 */
bool VulkanTextureManagerImpl::CreateVulkanImage(const uint8_t *data, const int width, const int height, LinuxVideoTexture &texture) {
    VkResult err;  // Vulkan 调用返回码

    VkImageCreateInfo image_info = {};  // 图像创建信息（清零）
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;  // 填写结构体类型
    image_info.imageType = VK_IMAGE_TYPE_2D;  // 2D 纹理
    image_info.extent.width = static_cast<uint32_t>(width);  // 图像宽度
    image_info.extent.height = static_cast<uint32_t>(height);  // 图像高度
    image_info.extent.depth = 1;  // 深度为 1（2D 图像）
    image_info.mipLevels = 1;  // 只有一级 Mip
    image_info.arrayLayers = 1;  // 只有一层数组
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;  // RGBA8 无符号归一化格式，与上传的像素数据一致
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;  // 最优瓦片布局，采样效率最高
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // 初始布局未定义，原有内容不需要保留
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;  // 用途：可被采样 + 可作为传输目标写入
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;  // 独占队列族，不需要跨队列共享
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;  // 不做多重采样

    // 创建设备本地图像（最优瓦片布局，初态未定义，作为采样与传输目标）。
    err = vkCreateImage(device_, &image_info, allocator_, &texture.image);
    if (err != VK_SUCCESS) {  // 创建失败则返回
        return false;  // 上报失败
    }

    // 查询图像内存需求，为其在设备本地内存中分配并绑定显存。
    VkMemoryRequirements image_memory_requirements;
    vkGetImageMemoryRequirements(device_, texture.image, &image_memory_requirements);  // 查询图像的内存大小与允许的内存类型掩码

    VkMemoryAllocateInfo image_alloc_info = {};  // 显存分配信息（清零）
    image_alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;  // 填写结构体类型
    image_alloc_info.allocationSize = image_memory_requirements.size;  // 分配大小取图像的内存需求
    image_alloc_info.memoryTypeIndex = FindMemoryType(image_memory_requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);  // 选择设备本地（显存）内存类型

    err = vkAllocateMemory(device_, &image_alloc_info, allocator_, &texture.memory);  // 分配显存
    if (err != VK_SUCCESS) {  // 分配失败则回收已创建的图像
        vkDestroyImage(device_, texture.image, allocator_);  // 销毁刚创建的图像
        texture.image = VK_NULL_HANDLE;  // 复位句柄
        return false;  // 上报失败
    }

    vkBindImageMemory(device_, texture.image, texture.memory, 0);  // 把显存绑定到图像

    // 为图像创建 2D 图像视图（仅颜色面、单层 Mip），供采样使用。
    VkImageViewCreateInfo view_info = {};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;  // 填写结构体类型
    view_info.image = texture.image;  // 指明为哪张图像创建视图
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;  // 视图类型为 2D
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;  // 视图格式与图像格式一致
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;  // 只访问颜色面
    view_info.subresourceRange.levelCount = 1;  // 覆盖 1 级 Mip
    view_info.subresourceRange.layerCount = 1;  // 覆盖 1 层数组
    err = vkCreateImageView(device_, &view_info, allocator_, &texture.view);  // 创建图像视图
    if (err != VK_SUCCESS) {  // 创建失败则回收图像与显存
        vkDestroyImage(device_, texture.image, allocator_);  // 销毁图像
        vkFreeMemory(device_, texture.memory, allocator_);  // 释放显存
        texture.image = VK_NULL_HANDLE;  // 复位图像句柄
        texture.memory = VK_NULL_HANDLE;  // 复位显存句柄
        return false;  // 上报失败
    }

    // 创建可映射的暂存缓冲（主机可见），用于把像素从 CPU 侧送入 GPU。
    VkBufferCreateInfo staging_buffer_info = {};
    staging_buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;  // 填写结构体类型
    staging_buffer_info.size = static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * 4u;  // 缓冲大小 = 宽 × 高 × 4（RGBA 每像素 4 字节）
    staging_buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;  // 作为拷贝源使用
    staging_buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;  // 独占队列族

    VkBuffer staging_buffer = VK_NULL_HANDLE;  // 暂存缓冲句柄
    err = vkCreateBuffer(device_, &staging_buffer_info, allocator_, &staging_buffer);  // 创建暂存缓冲
    if (err != VK_SUCCESS) {  // 创建失败则回收纹理相关资源
        DestroyVulkanTexture(texture);  // 销毁已创建的图像、视图与显存
        return false;  // 上报失败
    }

    VkMemoryRequirements staging_memory_requirements;  // 暂存缓冲的内存需求
    vkGetBufferMemoryRequirements(device_, staging_buffer, &staging_memory_requirements);  // 查询缓冲的内存大小与允许的内存类型

    VkMemoryAllocateInfo staging_alloc_info = {};  // 显存分配信息（清零）
    staging_alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;  // 填写结构体类型
    staging_alloc_info.allocationSize = staging_memory_requirements.size;  // 分配大小取缓冲的内存需求
    staging_alloc_info.memoryTypeIndex = FindMemoryType(staging_memory_requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);  // 选择主机可见内存，CPU 才能映射写入

    VkDeviceMemory staging_memory = VK_NULL_HANDLE;  // 暂存缓冲的显存句柄
    err = vkAllocateMemory(device_, &staging_alloc_info, allocator_, &staging_memory);  // 分配主机可见显存
    if (err != VK_SUCCESS) {  // 分配失败则回收已创建资源
        vkDestroyBuffer(device_, staging_buffer, allocator_);  // 销毁暂存缓冲
        DestroyVulkanTexture(texture);  // 销毁纹理相关资源
        return false;  // 上报失败
    }

    vkBindBufferMemory(device_, staging_buffer, staging_memory, 0);  // 把显存绑定到暂存缓冲

    void *mapped_data = nullptr;  // 映射后 CPU 侧可写指针
    err = vkMapMemory(device_, staging_memory, 0, staging_buffer_info.size, 0, &mapped_data);  // 映射显存到 CPU 地址空间
    if (err != VK_SUCCESS) {  // 映射失败则回收全部临时资源
        vkFreeMemory(device_, staging_memory, allocator_);  // 释放显存
        vkDestroyBuffer(device_, staging_buffer, allocator_);  // 销毁缓冲
        DestroyVulkanTexture(texture);  // 销毁纹理相关资源
        return false;  // 上报失败
    }
    memcpy(mapped_data, data, static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);  // 把 RGBA 像素拷入暂存缓冲
    vkUnmapMemory(device_, staging_memory);  // 取消映射（数据已落入显存）

    VkCommandBufferAllocateInfo command_buffer_alloc_info = {};  // 命令缓冲分配信息（清零）
    command_buffer_alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;  // 填写结构体类型
    command_buffer_alloc_info.commandPool = texture_upload_command_pool_;  // 从上传专用的命令池分配
    command_buffer_alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;  // 主命令缓冲（可直接提交给队列）
    command_buffer_alloc_info.commandBufferCount = 1;  // 只分配 1 个

    VkCommandBuffer command_buffer = VK_NULL_HANDLE;  // 命令缓冲句柄
    err = vkAllocateCommandBuffers(device_, &command_buffer_alloc_info, &command_buffer);  // 分配命令缓冲
    if (err != VK_SUCCESS) {  // 分配失败则回收临时资源
        vkFreeMemory(device_, staging_memory, allocator_);  // 释放暂存显存
        vkDestroyBuffer(device_, staging_buffer, allocator_);  // 销毁暂存缓冲
        DestroyVulkanTexture(texture);  // 销毁纹理相关资源
        return false;  // 上报失败
    }

    VkCommandBufferBeginInfo begin_info = {};  // 命令缓冲开始信息（清零）
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;  // 填写结构体类型
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;  // 一次性提交
    vkBeginCommandBuffer(command_buffer, &begin_info);  // 开始录制命令

    VkImageMemoryBarrier barrier = {};  // 图像内存屏障（清零）
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;  // 填写结构体类型
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // 旧布局未定义，旧内容不需要保留
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;  // 新布局：作为拷贝目标
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;  // 不涉及队列族之间的所有权转移
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;  // 不涉及队列族之间的所有权转移
    barrier.image = texture.image;  // 屏障作用的目标图像
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;  // 只涉及颜色面
    barrier.subresourceRange.levelCount = 1;  // 覆盖 1 级 Mip
    barrier.subresourceRange.layerCount = 1;  // 覆盖 1 层数组
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;  // 之后该图像将被传输写入
    vkCmdPipelineBarrier(command_buffer,  // 提交屏障，把图像转为传输目标布局
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,  // 源阶段：管线最前端
                         VK_PIPELINE_STAGE_TRANSFER_BIT,  // 目的阶段：传输阶段
                         0,  // 不使用依赖标志
                         0, nullptr,  // 无全局内存屏障
                         0, nullptr,  // 无缓冲内存屏障
                         1, &barrier);  // 1 个图像内存屏障

    VkBufferImageCopy region = {};  // 拷贝区域描述（清零）
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;  // 目标为颜色面
    region.imageSubresource.layerCount = 1;  // 拷贝 1 层
    region.imageExtent = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1};  // 拷贝范围等于整张图像
    vkCmdCopyBufferToImage(command_buffer,  // 把缓冲中的数据拷贝到图像
                           staging_buffer,  // 拷贝源：暂存缓冲
                           texture.image,  // 拷贝目标：图像
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,  // 目标图像当前必须处于传输目标布局
                           1,  // 1 个拷贝区域
                           &region);  // 指向区域描述

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;  // 旧布局：传输目标
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;  // 新布局：着色器只读采样
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;  // 之前是传输写入操作
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;  // 之后是着色器读取操作
    vkCmdPipelineBarrier(command_buffer,  // 提交屏障，把图像转为可采样布局
                         VK_PIPELINE_STAGE_TRANSFER_BIT,  // 源阶段：传输
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,  // 目的阶段：片元着色器
                         0,  // 不使用依赖标志
                         0, nullptr,  // 无全局内存屏障
                         0, nullptr,  // 无缓冲内存屏障
                         1, &barrier);  // 1 个图像内存屏障

    vkEndCommandBuffer(command_buffer);

    VkSubmitInfo submit_info = {};  // 提交信息（清零）
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;  // 填写结构体类型
    submit_info.commandBufferCount = 1;  // 提交 1 个命令缓冲
    submit_info.pCommandBuffers = &command_buffer;  // 指向该命令缓冲

    VkFence fence = VK_NULL_HANDLE;  // 临时围栏句柄
    VkFenceCreateInfo fence_info = {};  // 围栏创建信息（清零）
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;  // 填写结构体类型
    vkCreateFence(device_, &fence_info, allocator_, &fence);  // 创建围栏，用于等待上传完成

    vkQueueSubmit(queue_, 1, &submit_info, fence);  // 提交命令并绑定围栏
    vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);  // 阻塞等待上传完成
    vkDestroyFence(device_, fence, allocator_);  // 销毁临时围栏

    vkFreeCommandBuffers(device_, texture_upload_command_pool_, 1, &command_buffer);  // 把命令缓冲归还命令池
    vkFreeMemory(device_, staging_memory, allocator_);  // 释放暂存显存
    vkDestroyBuffer(device_, staging_buffer, allocator_);  // 销毁暂存缓冲

    texture.width = width;  // 记录纹理宽度
    texture.height = height;  // 记录纹理高度
    return true;  // 创建并上传成功
}

/**
 * @brief 销毁一张 Vulkan 纹理占用的全部资源（描述符集、视图、图像、显存），并复位结构体字段。
 * @param texture 目标纹理（引用，所有句柄会被复位为空句柄）。
 * @note 思路：逐项判空后调用对应的 vkDestroy / vkFree 系列函数，最后把句柄置回 VK_NULL_HANDLE、宽高归零、ready 置 false，保证 texture 回到「未创建」状态可安全复用。
 */
void VulkanTextureManagerImpl::DestroyVulkanTexture(LinuxVideoTexture &texture) {
    // 时间线模式下先等最近一次上传/渲染完成，避免销毁仍在使用的图像与 staging。
    if (timeline_supported_) {
        (void)WaitTimelineValue(std::max(texture.upload_value, texture.last_render_value));
    }
    // 有在途上传时先等待完成，避免释放仍在被 GPU 使用的 staging/命令缓冲。
    if (texture.upload_pending && texture.upload_fence != VK_NULL_HANDLE) {
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        texture.upload_pending = false;
    }
    if (texture.upload_fence != VK_NULL_HANDLE) {  // 上传围栏存在则销毁
        vkDestroyFence(device_, texture.upload_fence, allocator_);
        texture.upload_fence = VK_NULL_HANDLE;
    }
    if (texture.upload_command != VK_NULL_HANDLE && texture_upload_command_pool_ != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device_, texture_upload_command_pool_, 1, &texture.upload_command);
        texture.upload_command = VK_NULL_HANDLE;
    }
    if (texture.staging_mapped != nullptr && texture.staging_memory != VK_NULL_HANDLE) {  // 解除常驻映射
        vkUnmapMemory(device_, texture.staging_memory);
        texture.staging_mapped = nullptr;
    }
    if (texture.staging_buffer != VK_NULL_HANDLE) {  // 销毁常驻暂存缓冲
        vkDestroyBuffer(device_, texture.staging_buffer, allocator_);
        texture.staging_buffer = VK_NULL_HANDLE;
    }
    if (texture.staging_memory != VK_NULL_HANDLE) {  // 释放常驻暂存显存
        vkFreeMemory(device_, texture.staging_memory, allocator_);
        texture.staging_memory = VK_NULL_HANDLE;
    }
    if (texture.descriptor_set != VK_NULL_HANDLE) {  // 有描述符集则先从 ImGui 注销
        ImGui_ImplVulkan_RemoveTexture(texture.descriptor_set);  // 把描述符集归还给 ImGui 的描述符池
    }
    if (texture.view != VK_NULL_HANDLE) {  // 图像视图存在则销毁
        vkDestroyImageView(device_, texture.view, allocator_);  // 销毁图像视图
    }
    if (texture.image != VK_NULL_HANDLE) {  // 图像存在则销毁
        vkDestroyImage(device_, texture.image, allocator_);  // 销毁图像
    }
    if (texture.memory != VK_NULL_HANDLE) {  // 显存存在则释放
        vkFreeMemory(device_, texture.memory, allocator_);  // 释放显存
    }  // 结束显存释放

    texture.image = VK_NULL_HANDLE;  // 复位图像句柄
    texture.view = VK_NULL_HANDLE;  // 复位视图句柄
    texture.memory = VK_NULL_HANDLE;  // 复位显存句柄
    texture.descriptor_set = VK_NULL_HANDLE;  // 复位描述符集句柄
    texture.staging_buffer = VK_NULL_HANDLE;  // 复位暂存缓冲句柄
    texture.staging_memory = VK_NULL_HANDLE;  // 复位暂存显存句柄
    texture.staging_mapped = nullptr;  // 复位映射指针
    texture.staging_needs_flush = false;  // 复位 flush 标记
    texture.upload_command = VK_NULL_HANDLE;  // 复位命令缓冲句柄
    texture.upload_fence = VK_NULL_HANDLE;  // 复位围栏句柄
    texture.upload_pending = false;  // 清除在途标记
    texture.upload_value = 0;  // 复位时间线上传值
    texture.last_render_value = 0;  // 复位时间线渲染值
    texture.width = 0;  // 宽度归零
    texture.height = 0;  // 高度归零
    texture.ready = false;  // 标记为不可用
}

/**
 * @brief 为已创建好的 Vulkan 图像视图登记 ImGui 描述符集，使其可作为纹理被 ImGui 绘制。
 * @param texture 已创建图像视图的纹理（引用，其 descriptor_set 会被写入）。
 * @note 思路：调用 ImGui_ImplVulkan_AddTexture，指定图像布局为 SHADER_READ_ONLY_OPTIMAL（只读采样），返回的 VkDescriptorSet
 *        即 ImGui 绘制时使用的纹理句柄。
 */
void VulkanTextureManagerImpl::CreateVideoDescriptorSet(LinuxVideoTexture &texture) {
    texture.descriptor_set = ImGui_ImplVulkan_AddTexture(  // 向 ImGui 登记纹理，返回可用的描述符集
            texture.view,  // 被采样的图像视图
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);  // 采样时图像必须处于只读布局
}

/**
 * @brief 由视频纹理构建供 ImGui 使用的 TextureView（描述符集句柄 + 像素尺寸）。
 * @param texture 源视频纹理（含描述符集与宽高）。
 * @note 思路：把 ImGui 描述符集（VkDescriptorSet）转为 ImTextureID 填入纹理引用，并携带宽高。
 * @return TextureView；若描述符集为空则返回仅含尺寸 0 的视图。
 */
RoboGo::app::TextureView VulkanTextureManagerImpl::BuildTextureView(const LinuxVideoTexture &texture) {
    RoboGo::app::TextureView texture_view;  // 构造供 ImGui 使用的纹理视图
    if (texture.descriptor_set != VK_NULL_HANDLE) {  // 描述符集有效时才提供可用的纹理引用
        texture_view.texture_ref = ImTextureRef(reinterpret_cast<ImTextureID>(texture.descriptor_set));  // 描述符集转为 ImTextureID
    }
    texture_view.size = ImVec2(static_cast<float>(texture.width), static_cast<float>(texture.height));  // 携带像素尺寸
    return texture_view;  // 返回纹理视图
}

/**
 * @brief 获取指定纹理槽当前应显示的纹理视图。
 * @param slot 目标纹理槽。
 * @note 思路：动态纹理取 current_index 指向的一张，静态纹理直接取 mini_map_texture_。
 * @return TextureView（描述符集句柄 + 尺寸）；若无有效纹理返回空视图。
 */
app::TextureView VulkanTextureManagerImpl::GetTextureView(const app::TextureSlot slot) const {
    switch (slot) {  // 按槽位返回对应的纹理视图
        case RoboGo::app::TextureSlot::UdpVideo:  // UDP 视频槽
            return BuildTextureView(udp_video_textures_.textures[udp_video_textures_.current_index]);  // 取当前正在显示的那一张 UDP 纹理
        case RoboGo::app::TextureSlot::MiniMap:  // 小地图槽
            return BuildTextureView(mini_map_texture_);  // 小地图是静态纹理，直接取它
        case RoboGo::app::TextureSlot::MiniMapTerrain:  // 地形分层叠加槽
            return BuildTextureView(mini_map_terrain_texture_);  // 叠加层同样是静态纹理
    }
    return {};  // 未命中任何槽位，返回空视图
}

void VulkanTextureManagerImpl::Initialize(const bool timeline_supported) {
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

void VulkanTextureManager::Initialize(const bool timeline_supported) {
    impl_->Initialize(timeline_supported);
}

void VulkanTextureManager::Shutdown() { impl_->Shutdown(); }

app::TextureView VulkanTextureManager::GetTextureView(const app::TextureSlot slot) const {
    return impl_->GetTextureView(slot);
}

bool VulkanTextureManager::timeline_supported() const { return impl_->timeline_supported_; }
VkSemaphore VulkanTextureManager::timeline_semaphore() const { return impl_->video_timeline_; }
uint64_t VulkanTextureManager::AllocateTimelineValue() {
    return impl_->AllocateTimelineValue();
}
bool VulkanTextureManager::WaitTimelineValue(const uint64_t value) const {
    return impl_->WaitTimelineValue(value);
}

}  // namespace RoboGo::platform::detail
