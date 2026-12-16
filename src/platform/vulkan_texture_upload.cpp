// vulkan_texture_upload.cpp：单张纹理的创建与上传（设备本地图像 + 暂存缓冲 + 命令缓冲拷贝）。
//
// 从 vulkan_texture.cpp 拆出；VulkanTextureManagerImpl 的声明见 vulkan_texture_internal.hpp，
// 其余生命周期/描述符逻辑仍在 vulkan_texture.cpp。
//
// 上下游：静态纹理与动态视频环都调用本文件创建图像；成功后交由描述符登记和渲染采样。
// 关键约束：宽高与 RGBA 数据由调用方保证；临时 staging、命令缓冲、围栏必须在返回前释放，
// 任一创建失败都要回收本次已建立的图像、视图和设备内存。
#include "platform/vulkan_texture_internal.hpp"

// memcpy：暂存缓冲写入像素
#include <cstring>

namespace RoboGo::platform::detail {

/**
 * @brief 从内存 RGBA 像素创建 Vulkan 图像并上传（经暂存缓冲 + 命令缓冲拷贝，含布局屏障转换）。
 * @param data 源像素（RGBA8）；width/height —— 尺寸；texture —— 输出纹理（引用，成功时填充图像/视图/显存）。
 * @note 思路：建设备本地图像并分配显存，建图像视图；再用可映射的暂存缓冲写入像素，提交拷贝与屏障命令后等待完成。
 * @return true 创建并上传成功，false 任一步（图像/显存/视图/缓冲/映射）失败。
 */
bool VulkanTextureManagerImpl::CreateVulkanImage(const uint8_t *data, const int width, const int height, LinuxVideoTexture &texture) {
    // Vulkan 调用返回码
    VkResult err;

    // 图像创建信息（清零）
    VkImageCreateInfo image_info = {};
    // 填写结构体类型
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    // 2D 纹理
    image_info.imageType = VK_IMAGE_TYPE_2D;
    // 图像宽度
    image_info.extent.width = static_cast<uint32_t>(width);
    // 图像高度
    image_info.extent.height = static_cast<uint32_t>(height);
    // 深度为 1（2D 图像）
    image_info.extent.depth = 1;
    // 只有一级 Mip
    image_info.mipLevels = 1;
    // 只有一层数组
    image_info.arrayLayers = 1;
    // RGBA8 无符号归一化格式，与上传的像素数据一致
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    // 最优瓦片布局，采样效率最高
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    // 初始布局未定义，原有内容不需要保留
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // 用途：可被采样 + 可作为传输目标写入
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // 独占队列族，不需要跨队列共享
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // 不做多重采样
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;

    // 创建设备本地图像（最优瓦片布局，初态未定义，作为采样与传输目标）。
    err = vkCreateImage(device_, &image_info, allocator_, &texture.image);
    // 创建失败则返回
    if (err != VK_SUCCESS) {
        // 上报失败
        return false;
    }

    // 查询图像内存需求，为其在设备本地内存中分配并绑定显存。
    VkMemoryRequirements image_memory_requirements;
    // 查询图像的内存大小与允许的内存类型掩码
    vkGetImageMemoryRequirements(device_, texture.image, &image_memory_requirements);

    // 显存分配信息（清零）
    VkMemoryAllocateInfo image_alloc_info = {};
    // 填写结构体类型
    image_alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    // 分配大小取图像的内存需求
    image_alloc_info.allocationSize = image_memory_requirements.size;
    // 选择设备本地（显存）内存类型
    image_alloc_info.memoryTypeIndex = FindMemoryType(image_memory_requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    // 分配显存
    err = vkAllocateMemory(device_, &image_alloc_info, allocator_, &texture.memory);
    // 分配失败则回收已创建的图像
    if (err != VK_SUCCESS) {
        // 销毁刚创建的图像
        vkDestroyImage(device_, texture.image, allocator_);
        // 复位句柄
        texture.image = VK_NULL_HANDLE;
        // 上报失败
        return false;
    }

    // 把显存绑定到图像
    vkBindImageMemory(device_, texture.image, texture.memory, 0);

    // 为图像创建 2D 图像视图（仅颜色面、单层 Mip），供采样使用。
    VkImageViewCreateInfo view_info = {};
    // 填写结构体类型
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    // 指明为哪张图像创建视图
    view_info.image = texture.image;
    // 视图类型为 2D
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    // 视图格式与图像格式一致
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    // 只访问颜色面
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    // 覆盖 1 级 Mip
    view_info.subresourceRange.levelCount = 1;
    // 覆盖 1 层数组
    view_info.subresourceRange.layerCount = 1;
    // 创建图像视图
    err = vkCreateImageView(device_, &view_info, allocator_, &texture.view);
    // 创建失败则回收图像与显存
    if (err != VK_SUCCESS) {
        // 销毁图像
        vkDestroyImage(device_, texture.image, allocator_);
        // 释放显存
        vkFreeMemory(device_, texture.memory, allocator_);
        // 复位图像句柄
        texture.image = VK_NULL_HANDLE;
        // 复位显存句柄
        texture.memory = VK_NULL_HANDLE;
        // 上报失败
        return false;
    }

    // 创建可映射的暂存缓冲（主机可见），用于把像素从 CPU 侧送入 GPU。
    VkBufferCreateInfo staging_buffer_info = {};
    // 填写结构体类型
    staging_buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    // 缓冲大小 = 宽 × 高 × 4（RGBA 每像素 4 字节）
    staging_buffer_info.size = static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * 4u;
    // 作为拷贝源使用
    staging_buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    // 独占队列族
    staging_buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    // 暂存缓冲句柄
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    // 创建暂存缓冲
    err = vkCreateBuffer(device_, &staging_buffer_info, allocator_, &staging_buffer);
    // 创建失败则回收纹理相关资源
    if (err != VK_SUCCESS) {
        // 销毁已创建的图像、视图与显存
        DestroyVulkanTexture(texture);
        // 上报失败
        return false;
    }

    // 暂存缓冲的内存需求
    VkMemoryRequirements staging_memory_requirements;
    // 查询缓冲的内存大小与允许的内存类型
    vkGetBufferMemoryRequirements(device_, staging_buffer, &staging_memory_requirements);

    // 显存分配信息（清零）
    VkMemoryAllocateInfo staging_alloc_info = {};
    // 填写结构体类型
    staging_alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    // 分配大小取缓冲的内存需求
    staging_alloc_info.allocationSize = staging_memory_requirements.size;
    // 优先 coherent；否则映射写入后必须显式 flush，不能依赖 vkUnmapMemory 保证可见性。
    uint32_t staging_memory_type = FindMemoryType(
            // 在资源允许的内存类型中优先查找主机可见且主机一致的类型。
            staging_memory_requirements.memoryTypeBits,
            // HOST_VISIBLE 允许 CPU 映射，HOST_COHERENT 避免每次写入后显式 flush。
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    // 默认无需 flush；只有回退到非 coherent 内存时才置位。
    bool staging_needs_flush = false;
    // 没有同时满足 HOST_VISIBLE 与 HOST_COHERENT 的类型时进入回退。
    if (staging_memory_type == static_cast<uint32_t>(-1)) {
        // 第二次只要求 HOST_VISIBLE，扩大可选择的内存类型范围。
        staging_memory_type = FindMemoryType(staging_memory_requirements.memoryTypeBits,
                                             // 仍然受 staging 缓冲的 memoryTypeBits 限制，不能选择不兼容的内存。
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        // 标记该内存不保证自动可见，CPU 写入后必须调用 flush。
        staging_needs_flush = true;
    }
    // 连仅 HOST_VISIBLE 的类型都不存在时无法创建可映射 staging。
    if (staging_memory_type == static_cast<uint32_t>(-1)) {
        // 销毁尚未分配内存的临时缓冲，避免泄漏 VkBuffer。
        vkDestroyBuffer(device_, staging_buffer, allocator_);
        // 回收本次已创建的图像、视图和设备显存。
        DestroyVulkanTexture(texture);
        // 返回失败，调用方不得使用 texture 中可能残留的句柄。
        return false;
    }
    // 把最终选定的暂存内存类型索引写入分配信息。
    staging_alloc_info.memoryTypeIndex = staging_memory_type;

    // 暂存缓冲的显存句柄
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    // 分配主机可见显存
    err = vkAllocateMemory(device_, &staging_alloc_info, allocator_, &staging_memory);
    // 分配失败则回收已创建资源
    if (err != VK_SUCCESS) {
        // 销毁暂存缓冲
        vkDestroyBuffer(device_, staging_buffer, allocator_);
        // 销毁纹理相关资源
        DestroyVulkanTexture(texture);
        // 上报失败
        return false;
    }

    // 把显存绑定到暂存缓冲
    vkBindBufferMemory(device_, staging_buffer, staging_memory, 0);

    // 映射后 CPU 侧可写指针
    void *mapped_data = nullptr;
    // 映射显存到 CPU 地址空间
    err = vkMapMemory(device_, staging_memory, 0, staging_buffer_info.size, 0, &mapped_data);
    // 映射失败则回收全部临时资源
    if (err != VK_SUCCESS) {
        // 释放显存
        vkFreeMemory(device_, staging_memory, allocator_);
        // 销毁缓冲
        vkDestroyBuffer(device_, staging_buffer, allocator_);
        // 销毁纹理相关资源
        DestroyVulkanTexture(texture);
        // 上报失败
        return false;
    }
    // 把 RGBA 像素拷入暂存缓冲
    memcpy(mapped_data, data, static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    // 仅在非 coherent 内存路径执行显式缓存刷新。
    if (staging_needs_flush) {
        // 映射内存范围描述先零初始化。
        VkMappedMemoryRange range{};
        // 填写映射内存范围结构类型。
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        // 指定需要刷新的 staging 显存。
        range.memory = staging_memory;
        // 从映射区域起始偏移开始刷新。
        range.offset = 0;
        // 刷新整个内存分配，避免只刷新部分像素造成可见性不完整。
        range.size = VK_WHOLE_SIZE;
        // 提交 CPU 缓存刷新；返回值未检查，需作者确认驱动失败时的处理。
        vkFlushMappedMemoryRanges(device_, 1, &range);
    }
    // 取消映射（flush 后数据对设备可见）
    vkUnmapMemory(device_, staging_memory);

    // 命令缓冲分配信息（清零）
    VkCommandBufferAllocateInfo command_buffer_alloc_info = {};
    // 填写结构体类型
    command_buffer_alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    // 从上传专用的命令池分配
    command_buffer_alloc_info.commandPool = texture_upload_command_pool_;
    // 主命令缓冲（可直接提交给队列）
    command_buffer_alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    // 只分配 1 个
    command_buffer_alloc_info.commandBufferCount = 1;

    // 命令缓冲句柄
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    // 分配命令缓冲
    err = vkAllocateCommandBuffers(device_, &command_buffer_alloc_info, &command_buffer);
    // 分配失败则回收临时资源
    if (err != VK_SUCCESS) {
        // 释放暂存显存
        vkFreeMemory(device_, staging_memory, allocator_);
        // 销毁暂存缓冲
        vkDestroyBuffer(device_, staging_buffer, allocator_);
        // 销毁纹理相关资源
        DestroyVulkanTexture(texture);
        // 上报失败
        return false;
    }

    // 命令缓冲开始信息（清零）
    VkCommandBufferBeginInfo begin_info = {};
    // 填写结构体类型
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    // 一次性提交
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    // 开始录制命令
    vkBeginCommandBuffer(command_buffer, &begin_info);

    // 图像内存屏障（清零）
    VkImageMemoryBarrier barrier = {};
    // 填写结构体类型
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // 旧布局未定义，旧内容不需要保留
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // 新布局：作为拷贝目标
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    // 不涉及队列族之间的所有权转移
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // 不涉及队列族之间的所有权转移
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // 屏障作用的目标图像
    barrier.image = texture.image;
    // 只涉及颜色面
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    // 覆盖 1 级 Mip
    barrier.subresourceRange.levelCount = 1;
    // 覆盖 1 层数组
    barrier.subresourceRange.layerCount = 1;
    // 之后该图像将被传输写入
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    // 提交屏障，把图像转为传输目标布局
    vkCmdPipelineBarrier(command_buffer,
                         // 源阶段：管线最前端
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         // 目的阶段：传输阶段
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         // 不使用依赖标志
                         0,
                         // 无全局内存屏障
                         0, nullptr,
                         // 无缓冲内存屏障
                         0, nullptr,
                         // 1 个图像内存屏障
                         1, &barrier);

    // 拷贝区域描述（清零）
    VkBufferImageCopy region = {};
    // 目标为颜色面
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    // 拷贝 1 层
    region.imageSubresource.layerCount = 1;
    // 拷贝范围等于整张图像
    region.imageExtent = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1};
    // 把缓冲中的数据拷贝到图像
    vkCmdCopyBufferToImage(command_buffer,
                           // 拷贝源：暂存缓冲
                           staging_buffer,
                           // 拷贝目标：图像
                           texture.image,
                           // 目标图像当前必须处于传输目标布局
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           // 1 个拷贝区域
                           1,
                           // 指向区域描述
                           &region);

    // 旧布局：传输目标
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    // 新布局：着色器只读采样
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // 之前是传输写入操作
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    // 之后是着色器读取操作
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    // 提交屏障，把图像转为可采样布局
    vkCmdPipelineBarrier(command_buffer,
                         // 源阶段：传输
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         // 目的阶段：片元着色器
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         // 不使用依赖标志
                         0,
                         // 无全局内存屏障
                         0, nullptr,
                         // 无缓冲内存屏障
                         0, nullptr,
                         // 1 个图像内存屏障
                         1, &barrier);

    // 结束一次性上传命令缓冲的录制；返回值未检查，失败仍会继续提交，需作者确认。
    vkEndCommandBuffer(command_buffer);

    // 提交信息（清零）
    VkSubmitInfo submit_info = {};
    // 填写结构体类型
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    // 提交 1 个命令缓冲
    submit_info.commandBufferCount = 1;
    // 指向该命令缓冲
    submit_info.pCommandBuffers = &command_buffer;

    // 临时围栏句柄
    VkFence fence = VK_NULL_HANDLE;
    // 围栏创建信息（清零）
    VkFenceCreateInfo fence_info = {};
    // 填写结构体类型
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    // 创建围栏，用于等待上传完成
    vkCreateFence(device_, &fence_info, allocator_, &fence);

    // 提交命令并绑定围栏
    vkQueueSubmit(queue_, 1, &submit_info, fence);
    // 阻塞等待上传完成
    vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    // 销毁临时围栏
    vkDestroyFence(device_, fence, allocator_);

    // 把命令缓冲归还命令池
    vkFreeCommandBuffers(device_, texture_upload_command_pool_, 1, &command_buffer);
    // 释放暂存显存
    vkFreeMemory(device_, staging_memory, allocator_);
    // 销毁暂存缓冲
    vkDestroyBuffer(device_, staging_buffer, allocator_);

    // 记录纹理宽度
    texture.width = width;
    // 记录纹理高度
    texture.height = height;
    // 创建并上传成功
    return true;
}

}  // namespace RoboGo::platform::detail
