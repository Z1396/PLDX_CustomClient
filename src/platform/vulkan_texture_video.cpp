// vulkan_texture_video.cpp：UDP 视频动态纹理环（创建、上传、轮换、销毁）。
#include "platform/vulkan_texture_internal.hpp"

#include "logging/logging.hpp"

#include <algorithm>
#include <cstring>

namespace RoboGo::platform::detail {

/**
 * @brief 为动态纹理创建常驻上传资源：主机可见 staging buffer、命令缓冲与围栏。
 * @note 思路：staging 内存在创建时映射一次并常驻；命令缓冲与围栏复用，每帧只 reset + 重录。
 *       优先选择 HOST_VISIBLE | HOST_COHERENT，找不到时退回 HOST_VISIBLE 并在提交前 flush。
 * @return true 创建成功；false 任一步失败（调用方负责销毁整个纹理槽）。
 */
bool VulkanTextureManagerImpl::CreatePersistentUploadResources(LinuxVideoTexture &texture,
                                                   const int width, const int height) {
    const VkDeviceSize buffer_size = static_cast<VkDeviceSize>(width) *
                                     static_cast<VkDeviceSize>(height) * 4u;
    VkBufferCreateInfo buffer_info = {};
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.size = buffer_size;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult err = vkCreateBuffer(device_, &buffer_info, allocator_, &texture.staging_buffer);
    if (err != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device_, texture.staging_buffer, &requirements);
    uint32_t memory_type = FindMemoryType(requirements.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    texture.staging_needs_flush = false;
    // 没有 coherent 类型时退回普通 host visible
    if (memory_type == static_cast<uint32_t>(-1)) {
        memory_type = FindMemoryType(requirements.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        texture.staging_needs_flush = true;
    }
    if (memory_type == static_cast<uint32_t>(-1)) {
        DestroyVulkanTexture(texture);
        return false;
    }

    VkMemoryAllocateInfo alloc_info = {};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = requirements.size;
    alloc_info.memoryTypeIndex = memory_type;
    err = vkAllocateMemory(device_, &alloc_info, allocator_, &texture.staging_memory);
    if (err != VK_SUCCESS) {
        DestroyVulkanTexture(texture);
        return false;
    }
    vkBindBufferMemory(device_, texture.staging_buffer, texture.staging_memory, 0);

    err = vkMapMemory(device_, texture.staging_memory, 0, buffer_size, 0, &texture.staging_mapped);
    if (err != VK_SUCCESS) {
        DestroyVulkanTexture(texture);
        return false;
    }

    VkCommandBufferAllocateInfo command_info = {};
    command_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    command_info.commandPool = texture_upload_command_pool_;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1;
    err = vkAllocateCommandBuffers(device_, &command_info, &texture.upload_command);
    if (err != VK_SUCCESS) {
        DestroyVulkanTexture(texture);
        return false;
    }

    VkFenceCreateInfo fence_info = {};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    err = vkCreateFence(device_, &fence_info, allocator_, &texture.upload_fence);
    if (err != VK_SUCCESS) {
        DestroyVulkanTexture(texture);
        return false;
    }
    return true;
}

/**
 * @brief 创建动态视频纹理环：按当前分辨率一次性创建全部常驻纹理与上传资源。
 * @note 每个槽位先用首帧填充，保证任意槽位被采样时都有合法内容。
 * @return true 创建成功；false 失败并清空整组纹理。
 */
bool VulkanTextureManagerImpl::CreateDynamicTextureRing(LinuxDynamicTextureSet &texture_set,
                                            const RoboGo::app::VideoFrame &frame) {
    for (std::size_t index = 0; index < LinuxDynamicTextureSet::kRingSize; ++index) {
        LinuxVideoTexture &texture = texture_set.textures[index];
        if (!CreateVulkanImage(frame.buffer.data(), frame.width, frame.height, texture)) {
            DestroyDynamicTextureSet(texture_set);
            return false;
        }
        CreateVideoDescriptorSet(texture);
        if (!CreatePersistentUploadResources(texture, frame.width, frame.height)) {
            DestroyDynamicTextureSet(texture_set);
            return false;
        }
        texture.ready = true;
    }
    texture_set.width = frame.width;
    texture_set.height = frame.height;
    texture_set.current_index = 0;
    texture_set.next_index = 1;
    SPDLOG_INFO("UDP 视频纹理环已创建 width={} height={} slots={}",
                frame.width, frame.height, LinuxDynamicTextureSet::kRingSize);
    return true;
}

/**
 * @brief 向动态纹理环的下一槽位写入新视频帧，并轮换 current/next 索引（Vulkan 版）。
 * @param texture_set 目标纹理环（引用，会被修改）；frame —— 新视频帧数据。
 * @note 思路：分辨率不变时只做 memcpy + 重录常驻命令缓冲 + 提交，不再创建/销毁 Vulkan 对象；
 *       分辨率变化时才销毁并重建整组纹理。支持时间线信号量时由渲染提交等待上传完成，
 *       否则回退到提交后等待围栏。
 * @return true 上传与轮换成功，false 尺寸非法/创建上传资源失败。
 */
bool VulkanTextureManagerImpl::UploadDynamicTexture(LinuxDynamicTextureSet &texture_set,
                                        const RoboGo::app::VideoFrame &frame) {
    if (frame.width <= 0 || frame.height <= 0) {
        return false;
    }
    const std::size_t expected_bytes = static_cast<std::size_t>(frame.width) *
                                       static_cast<std::size_t>(frame.height) * 4u;
    if (frame.buffer.size() < expected_bytes) {
        return false;
    }

    // 分辨率变化：整组重建（只在切换分辨率时发生，不在每帧热路径上）。
    if (texture_set.width != frame.width || texture_set.height != frame.height) {
        DestroyDynamicTextureSet(texture_set);
        return CreateDynamicTextureRing(texture_set, frame);
    }

    LinuxVideoTexture &texture = texture_set.textures[texture_set.next_index];
    if (timeline_supported_) {
        // CPU 只需等待该槽上一次上传拷贝完成，才能覆写 staging；
        // 上一次渲染是否结束交给下面的上传提交在 GPU 侧等待，避免阻塞主线程。
        if (!WaitTimelineValue(texture.upload_value)) {
            return false;
        }
    // 回退路径：等待上一次上传围栏
    } else if (texture.upload_pending) {
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        texture.upload_pending = false;
    }

    std::memcpy(texture.staging_mapped, frame.buffer.data(), expected_bytes);
    if (texture.staging_needs_flush) {
        VkMappedMemoryRange range = {};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = texture.staging_memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(device_, 1, &range);
    }

    if (!timeline_supported_) {
        vkResetFences(device_, 1, &texture.upload_fence);
    }
    vkResetCommandBuffer(texture.upload_command, 0);

    VkCommandBufferBeginInfo begin_info = {};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(texture.upload_command, &begin_info);

    // 上一次采样该纹理的渲染可能仍在 GPU 上执行：用 ALL_COMMANDS + MEMORY_READ 与其读操作建立依赖。
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = texture.image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(texture.upload_command,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region = {};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {static_cast<uint32_t>(frame.width),
                          static_cast<uint32_t>(frame.height), 1};
    vkCmdCopyBufferToImage(texture.upload_command, texture.staging_buffer, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(texture.upload_command,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(texture.upload_command);

    VkSubmitInfo submit_info = {};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &texture.upload_command;

    const uint64_t signal_value = timeline_supported_ ? AllocateTimelineValue() : 0;
    VkTimelineSemaphoreSubmitInfo timeline_submit = {};
    VkSemaphore upload_wait_semaphore = video_timeline_;
    uint64_t upload_wait_value = texture.last_render_value;
    VkPipelineStageFlags upload_wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const bool upload_waits_render = timeline_supported_ && texture.last_render_value > 0;
    if (timeline_supported_) {
        timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timeline_submit.signalSemaphoreValueCount = 1;
        timeline_submit.pSignalSemaphoreValues = &signal_value;
        submit_info.signalSemaphoreCount = 1;
        submit_info.pSignalSemaphores = &video_timeline_;
        submit_info.pNext = &timeline_submit;
        if (upload_waits_render) {
            // 上一次采样该槽位的渲染可能仍在 GPU 上执行：让拷贝在 TRANSFER 阶段等它结束，
            // 而不是在 CPU 上阻塞主线程。
            timeline_submit.waitSemaphoreValueCount = 1;
            timeline_submit.pWaitSemaphoreValues = &upload_wait_value;
            submit_info.waitSemaphoreCount = 1;
            submit_info.pWaitSemaphores = &upload_wait_semaphore;
            submit_info.pWaitDstStageMask = &upload_wait_stage;
        }
    }
    VkResult err = vkQueueSubmit(queue_, 1, &submit_info,
                                 timeline_supported_ ? VK_NULL_HANDLE : texture.upload_fence);
    if (err != VK_SUCCESS) {
        return false;
    }
    if (timeline_supported_) {
        // 不阻塞主线程：渲染提交会在采样前等待这个时间线值。
        texture.upload_value = signal_value;
        texture.upload_pending = false;
    } else {
        texture.upload_pending = true;
        // 回退路径：本帧马上要渲染这张纹理，必须等拷贝完成。
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        texture.upload_pending = false;
    }

    texture.ready = true;
    texture_set.current_index = texture_set.next_index;
    texture_set.next_index = (texture_set.next_index + 1) % LinuxDynamicTextureSet::kRingSize;
    return true;
}

/**
 * @brief 销毁纹理环中的全部纹理，用于后端析构或分辨率变化时释放显存。
 * @param texture_set 目标纹理环（引用，其全部槽位与尺寸状态都会被复位）。
 * @note 思路：遍历 textures 数组逐个调用 DestroyVulkanTexture，并把环尺寸/索引复位。
 */
void VulkanTextureManagerImpl::DestroyDynamicTextureSet(LinuxDynamicTextureSet &texture_set) {
    // 遍历集合中的全部纹理
    for (auto &texture: texture_set.textures) {
        // 销毁集合中的每张纹理
        DestroyVulkanTexture(texture);
    }
    // 复位环宽度
    texture_set.width = 0;
    // 复位环高度
    texture_set.height = 0;
    // 复位当前显示槽
    texture_set.current_index = 0;
    // 复位下一写入槽
    texture_set.next_index = 1;
}

bool VulkanTextureManagerImpl::UploadVideoFrame(const app::VideoFrame &frame) {
    return UploadDynamicTexture(udp_video_textures_, frame);
}

uint64_t VulkanTextureManagerImpl::CurrentVideoUploadValue() const {
    if (udp_video_textures_.width <= 0) return 0;
    return udp_video_textures_.textures[udp_video_textures_.current_index].upload_value;
}

void VulkanTextureManagerImpl::RecordVideoRenderValue(const uint64_t value) {
    if (udp_video_textures_.width <= 0) return;
    udp_video_textures_.textures[udp_video_textures_.current_index].last_render_value = value;
}

bool VulkanTextureManager::UploadVideoFrame(const app::VideoFrame &frame) {
    return impl_->UploadVideoFrame(frame);
}

uint64_t VulkanTextureManager::CurrentVideoUploadValue() const {
    return impl_->CurrentVideoUploadValue();
}

void VulkanTextureManager::RecordVideoRenderValue(const uint64_t value) {
    impl_->RecordVideoRenderValue(value);
}

}  // namespace RoboGo::platform::detail
