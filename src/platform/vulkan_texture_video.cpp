// vulkan_texture_video.cpp：UDP 视频动态纹理环（创建、上传、轮换、销毁）。
//
// 上下游：UDP 视频路径经 PlatformBackend 提交 RGBA VideoFrame，主渲染从 current_index
// 取得纹理描述符并等待上传时间线；上传次数与 GPU 区间同时送入性能统计。
// 关键约束：环容量为 3~6；只在渲染主线程推进索引；覆写 staging 前等待旧上传，GPU 侧
// 读写由时间线或 fence 协调；合并上传的 pending 必须在主提交后确认或失败时回滚。
#include "platform/vulkan_texture_internal.hpp"

#include "app/perf_stats.hpp"
#include "logging/logging.hpp"
#include "platform/ring_index_policy.hpp"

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
                                                   // 参数续行：纹理宽高。
                                                   const int width, const int height) {
    // 按宽、高和每像素 4 字节计算 RGBA staging 缓冲大小。
    const VkDeviceSize buffer_size = static_cast<VkDeviceSize>(width) *
                                     // 行跨度：高度 × 4 字节。
                                     static_cast<VkDeviceSize>(height) * 4u;
    // 常驻暂存缓冲创建信息先零初始化。
    VkBufferCreateInfo buffer_info = {};
    // 填写缓冲创建信息的结构类型。
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    // 缓冲大小与一帧 RGBA 像素一致。
    buffer_info.size = buffer_size;
    // 该缓冲只作为 buffer-to-image 拷贝的源。
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    // 由当前队列族独占，不启用跨队列共享。
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // 创建本槽可重复使用的 staging buffer。
    VkResult err = vkCreateBuffer(device_, &buffer_info, allocator_, &texture.staging_buffer);
    // 缓冲创建失败时不能继续分配内存或录制拷贝。
    if (err != VK_SUCCESS) {
        // 直接返回 false，由调用方决定是否清理已存在的图像资源。
        return false;
    }

    // 查询 staging 缓冲的内存大小和允许的内存类型。
    VkMemoryRequirements requirements;
    // 从驱动取得内存需求，后续分配大小与类型掩码都以它为准。
    vkGetBufferMemoryRequirements(device_, texture.staging_buffer, &requirements);
    // 优先选择主机可见且主机一致的内存，减少每帧 flush 开销。
    uint32_t memory_type = FindMemoryType(requirements.memoryTypeBits,
                                          // 内存属性续行：主机可见。
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          // 内存属性续行：主机一致。
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    // 先假设不需要显式 flush，只有非 coherent 回退才修改。
    texture.staging_needs_flush = false;
    // 没有 coherent 类型时退回普通 host visible
    if (memory_type == static_cast<uint32_t>(-1)) {
        // 回退为只要求主机可见，扩大可用内存类型范围。
        memory_type = FindMemoryType(requirements.memoryTypeBits,
                                     // 重新使用同一缓冲的 memoryTypeBits，保证类型兼容。
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        // 标记此后每次 memcpy 后都要刷新映射范围。
        texture.staging_needs_flush = true;
    }
    // 找不到任何可映射内存类型时无法继续上传。
    if (memory_type == static_cast<uint32_t>(-1)) {
        // 销毁本槽已创建的缓冲及其他资源，避免部分初始化残留。
        DestroyVulkanTexture(texture);
        // 返回失败，调用方会中止整个纹理环创建。
        return false;
    }

    // staging 内存分配信息先零初始化。
    VkMemoryAllocateInfo alloc_info = {};
    // 填写内存分配信息的结构类型。
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    // 分配大小采用驱动返回的 requirements.size，可能大于缓冲逻辑大小。
    alloc_info.allocationSize = requirements.size;
    // 写入前面选定的主机可见内存类型。
    alloc_info.memoryTypeIndex = memory_type;
    // 为本槽 staging buffer 分配设备内存。
    err = vkAllocateMemory(device_, &alloc_info, allocator_, &texture.staging_memory);
    // 内存分配失败时进入清理分支。
    if (err != VK_SUCCESS) {
        // 销毁缓冲、图像及可能已创建的其他槽资源。
        DestroyVulkanTexture(texture);
        // 向调用方报告创建失败。
        return false;
    }
    // 把 staging 缓冲与已分配内存绑定，偏移为 0。
    vkBindBufferMemory(device_, texture.staging_buffer, texture.staging_memory, 0);

    // 一次性映射整个 staging 范围，成功后指针由本槽常驻保存。
    err = vkMapMemory(device_, texture.staging_memory, 0, buffer_size, 0, &texture.staging_mapped);
    // 映射失败时不能进行 CPU 像素拷贝。
    if (err != VK_SUCCESS) {
        // 释放已分配内存并销毁本槽其他资源。
        DestroyVulkanTexture(texture);
        // 返回失败，避免后续解引用空映射指针。
        return false;
    }

    // 上传命令缓冲分配信息先零初始化。
    VkCommandBufferAllocateInfo command_info = {};
    // 填写命令缓冲分配信息的结构类型。
    command_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    // 使用后端注入的上传命令池。
    command_info.commandPool = texture_upload_command_pool_;
    // 分配主命令缓冲，可直接提交到队列。
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    // 每个动态槽复用一个命令缓冲。
    command_info.commandBufferCount = 1;
    // 分配本槽常驻上传命令缓冲。
    err = vkAllocateCommandBuffers(device_, &command_info, &texture.upload_command);
    // 命令缓冲分配失败时进入清理。
    if (err != VK_SUCCESS) {
        // 释放映射、缓冲、内存和图像等已创建资源。
        DestroyVulkanTexture(texture);
        // 返回失败。
        return false;
    }

    // fence 创建信息先零初始化。
    VkFenceCreateInfo fence_info = {};
    // 填写 fence 创建信息的结构类型；此处未置 SIGNALED 初始标志。
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    // 创建 fence 回退路径使用的上传围栏。
    err = vkCreateFence(device_, &fence_info, allocator_, &texture.upload_fence);
    // 围栏创建失败时不能安全使用 CPU 等待路径。
    if (err != VK_SUCCESS) {
        // 清理本槽已创建的全部资源。
        DestroyVulkanTexture(texture);
        // 返回失败。
        return false;
    }
    // 所有常驻上传资源均已创建，返回成功。
    return true;
}

/**
 * @brief 创建动态视频纹理环：按当前分辨率一次性创建全部常驻纹理与上传资源。
 * @note 每个槽位先用首帧填充，保证任意槽位被采样时都有合法内容。
 * @return true 创建成功；false 失败并清空整组纹理。
 */
bool VulkanTextureManagerImpl::CreateDynamicTextureRing(LinuxDynamicTextureSet &texture_set,
                                            // 参数续行：视频帧。
                                            const RoboGo::app::VideoFrame &frame) {
    // 再次把环容量限制在 3 到 6，防止调用方绕过 Initialize 的配置。
    texture_set.ring_size = std::clamp(texture_set.ring_size, std::size_t{3},
                                       // 环容量钳制到最大环大小。
                                       LinuxDynamicTextureSet::kMaxRingSize);
    // 按实际 ring_size 逐槽创建，固定数组中其余槽位不参与轮换。
    for (std::size_t index = 0; index < texture_set.ring_size; ++index) {
        // 取得当前槽的纹理引用，后续初始化直接写入该对象。
        LinuxVideoTexture &texture = texture_set.textures[index];
        // 先用首帧像素创建图像、设备内存、视图并完成一次同步上传。
        if (!CreateVulkanImage(frame.buffer.data(), frame.width, frame.height, texture)) {
            // 任一槽创建失败就销毁整组，避免留下尺寸或索引不一致的半初始化环。
            DestroyDynamicTextureSet(texture_set);
            // 返回 false，纹理环保持失败状态。
            return false;
        }
        // 为该槽图像登记 ImGui 描述符，使其可作为视频纹理采样。
        CreateVideoDescriptorSet(texture);
        // 继续创建该槽的常驻 staging、命令缓冲和 fence。
        if (!CreatePersistentUploadResources(texture, frame.width, frame.height)) {
            // 常驻资源创建失败同样销毁整组，避免后续上传访问空指针。
            DestroyDynamicTextureSet(texture_set);
            // 返回 false。
            return false;
        }
        // 首帧图像已上传且描述符可用，将该槽标记为 ready。
        texture.ready = true;
    }
    // 记录整组纹理宽度，后续帧据此判断是否需要重建。
    texture_set.width = frame.width;
    // 记录整组纹理高度。
    texture_set.height = frame.height;
    // 首帧已复制到槽 0，因此当前显示槽从 0 开始。
    texture_set.current_index = 0;
    // 下一帧写入槽 1，避免立即覆写当前显示的槽 0。
    texture_set.next_index = 1;
    // 记录实际建成的视频环尺寸和槽数。
    SPDLOG_INFO("UDP 视频纹理环已创建 width={} height={} slots={}",
                // 日志参数：帧宽高与环容量。
                frame.width, frame.height, texture_set.ring_size);
    // 整组创建成功。
    return true;
}

/**
 * @brief 在给定命令缓冲中记录"上传 → 拷贝 → 回到可读"三步管线。
 * @param texture 目标纹理（其 staging_buffer 与 image 必须已准备好）。
 * @param command_buffer 待录制的命令缓冲（通常由 CreatePersistentUploadResources 创建）。
 * @param timestamp_pool GPU 时间戳池；为空时跳过时间戳写入。
 * @param timestamp_first_query 本次拷贝使用的两个查询起始索引（end - start 即 GPU 上传耗时）。
 * @note 同步策略：把纹理从 SHADER_READ_ONLY 切到 TRANSFER_DST 前用 ALL_COMMANDS + MEMORY_READ
 *       等待采样方；拷贝完成后再切回 SHADER_READ_ONLY 并让 FRAGMENT_SHADER 阶段等待，
 *       保证下一次渲染采样时一定能看到新数据。
 */
void VulkanTextureManagerImpl::RecordUploadCopyCommands(
        // 参数续行：目标纹理。
        LinuxVideoTexture &texture, VkCommandBuffer command_buffer,
        // 参数续行：时间戳查询池与起始索引。
        VkQueryPool timestamp_pool, const std::uint32_t timestamp_first_query) {
    // 有时间戳池时先重置本次要用的两个查询位（上传开始 / 上传结束）。
    if (timestamp_pool != VK_NULL_HANDLE) {
        // 重置当前上传区间的 begin/end 两个查询，避免读到上一次命令的结果。
        vkCmdResetQueryPool(command_buffer, timestamp_pool, timestamp_first_query, 2);
        // 在管线顶部写入上传区间开始时间戳。
        vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            // 写入上传结束时间戳参数续行。
                            timestamp_pool, timestamp_first_query);
    }

    // 上一次采样该纹理的渲染可能仍在 GPU 上执行：用 ALL_COMMANDS + MEMORY_READ 与其读操作建立依赖。
    // 图像内存屏障先零初始化，用于协调旧采样与新拷贝。
    VkImageMemoryBarrier barrier = {};
    // 填写图像内存屏障结构类型。
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // 首帧创建上传及上一轮拷贝结束后，图像均处于着色器只读最优布局。
    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // 拷贝前把图像切换为传输目标最优布局。
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    // 不进行队列族所有权转移，忽略源队列族索引。
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // 不进行队列族所有权转移，忽略目标队列族索引。
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // 屏障作用于当前目标槽图像。
    barrier.image = texture.image;
    // 只处理颜色面。
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    // 只覆盖一级 Mip。
    barrier.subresourceRange.levelCount = 1;
    // 只覆盖一个数组层。
    barrier.subresourceRange.layerCount = 1;
    // 源访问掩码包含内存读，用于等待此前可能的采样读取。
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    // 目标访问为传输写，与即将执行的 buffer-to-image 拷贝对应。
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    // 源阶段使用 ALL_COMMANDS，确保此前所有相关读取完成；目标阶段为传输阶段。
    vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         // 屏障参数续行：目标传输阶段与队列族忽略值。
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         // 屏障参数续行：屏障数组地址。
                         &barrier);

    // buffer-to-image 拷贝区域描述先零初始化。
    VkBufferImageCopy region = {};
    // 拷贝目标是颜色面。
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    // 只复制一个数组层。
    region.imageSubresource.layerCount = 1;
    // 拷贝范围使用纹理记录的宽高，深度为 1。
    region.imageExtent = {static_cast<uint32_t>(texture.width),
                          // 拷贝区域续行：高度与平面数。
                          static_cast<uint32_t>(texture.height), 1};
    // 把 staging 缓冲中的整张 RGBA 图像复制到当前槽。
    vkCmdCopyBufferToImage(command_buffer, texture.staging_buffer, texture.image,
                           // 拷贝命令参数续行：目标布局与区域。
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // 第二次屏障从传输目标布局开始。
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    // 拷贝完成后切换回着色器只读最优布局。
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // 源访问为传输写，保证拷贝结果对后续读取可见。
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    // 目标访问为着色器读，供片元采样使用。
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    // 源阶段为传输，目标阶段为片元着色器，建立拷贝到采样的执行与内存依赖。
    vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         // 屏障参数续行：目标片元阶段与队列族忽略值。
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         // 屏障参数续行：屏障数组地址。
                         nullptr, 1, &barrier);

    // 仅在调用方提供有效查询池时写入结束时间戳。
    if (timestamp_pool != VK_NULL_HANDLE) {
        // 在管线底部写入上传区间终点，query 编号为起始项加 1。
        vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            // 写入上传起始时间戳参数续行。
                            timestamp_pool, timestamp_first_query + 1);
    }
}

/**
 * @brief 在渲染主命令缓冲中录制待提交的上传拷贝（merge 模式）。
 * @param command_buffer 主渲染命令缓冲（与渲染/呈现一起提交）。
 * @param timestamp_pool GPU 时间戳池；为空则跳过查询。
 * @param timestamp_first_query 本次上传用的查询起始索引。
 * @return true 有 pending 上传并已录制；false 没有待合并的上传。
 * @note 只有 merge_upload_enabled_ 为 true 时 pending_upload_index_ 才会被设置。
 */
bool VulkanTextureManagerImpl::RecordPendingUpload(VkCommandBuffer command_buffer,
                                                   // 参数续行：时间戳查询池。
                                                   VkQueryPool timestamp_pool,
                                                   // 参数续行：起始查询索引。
                                                   std::uint32_t timestamp_first_query) {
    // 没有待合并的上传时直接跳过。
    if (pending_upload_index_ >= udp_video_textures_.ring_size) return false;
    // 根据 pending 索引取出待提交的视频槽。
    auto &texture = udp_video_textures_.textures[pending_upload_index_];
    // 把该槽的布局迁移、拷贝和时间戳命令录入主渲染命令缓冲。
    RecordUploadCopyCommands(texture, command_buffer, timestamp_pool, timestamp_first_query);
    // 命令已录制，返回 true；是否最终执行仍取决于主提交是否成功。
    return true;
}

/**
 * @brief merge 模式下是否有尚未与主渲染一起提交的上传。
 * @return true 表示 texture_set.next_index 槽的数据已经 memcpy 到 staging，等待主渲染提交。
 */
bool VulkanTextureManagerImpl::HasPendingUpload() const {
    // -1 表示"没有"，有效的槽下标范围 [0, ring_size)。
    return pending_upload_index_ < udp_video_textures_.ring_size;
}

/**
 * @brief 取待合并上传槽位上一次渲染使用的时间线值。
 * @return last_render_value；没有 pending 时返回 0。
 * @note 主渲染提交会在采样前等待这个值，保证不读到拷贝中的旧图像布局。
 */
std::uint64_t VulkanTextureManagerImpl::PendingUploadRenderValue() const {
    // 没有 pending 上传时不存在可等待的旧渲染值，返回 0。
    if (!HasPendingUpload()) return 0;
    // 返回 pending 槽记录的最近渲染时间线值。
    return udp_video_textures_.textures[pending_upload_index_].last_render_value;
}

/**
 * @brief 主渲染提交成功后"确认"待合并上传：写入其时间线值并清 pending 标志。
 * @param render_value 主渲染提交使用的时间线信号量值（用作上传值）。
 */
void VulkanTextureManagerImpl::CompletePendingUpload(const std::uint64_t render_value) {
    // 没有 pending 时无需确认，保持当前环状态并返回。
    if (!HasPendingUpload()) return;
    // 取出 pending 槽，准备更新其上传完成时间线值。
    auto &texture = udp_video_textures_.textures[pending_upload_index_];
    // 让该槽的 upload_value 等于主渲染使用的时间线值，后续 UploadDynamicTexture 可据此等待。
    texture.upload_value = render_value;
    // 该拷贝已随主提交执行，清除 fence 在途标记。
    texture.upload_pending = false;
    // pending 已完结，用无效槽下标解除待合并状态。
    pending_upload_index_ = static_cast<std::size_t>(-1);
}

/**
 * @brief merge 模式下主渲染未成功提交时回滚 pending 上传状态。
 * @note 典型场景：交换链过期导致 Present 失败，此时 memcpy 已发生但 GPU 从未提交，
 *       需要把纹理环的 current/next 恢复到 UploadDynamicTexture 之前的状态，继续显示上一帧。
 */
void VulkanTextureManagerImpl::CancelPendingUpload() {
    // 只有存在 pending 时才需要恢复上传前的槽状态。
    if (HasPendingUpload()) {
        // 已 memcpy 的数据没有对应 GPU 提交；恢复索引与 ready，继续显示上一张已提交纹理。
        auto &texture = udp_video_textures_.textures[pending_upload_index_];
        // 恢复该槽上传前的 ready 值，未执行的拷贝不能被视为有效内容。
        texture.ready = pending_previous_ready_;
        // 未提交的 fence 上传不存在可等待的在途工作，清除标记。
        texture.upload_pending = false;
        // 恢复上传前的显示槽，继续显示上一张已提交纹理。
        udp_video_textures_.current_index = pending_previous_current_;
        // 恢复上传前的下一写入槽，使被撤销的槽可重新用于后续上传。
        udp_video_textures_.next_index = pending_previous_next_;
    }
    // 无论有没有 pending，都把索引复位，避免下次误判。
    // 需作者确认：取消未提交命令后，GpuTimestampPool 的 upload_recorded_ 不会在此同步撤销，
    // 后续轮询可能把旧查询或未执行命令对应的结果与新 render 样本一起发布。
    pending_upload_index_ = static_cast<std::size_t>(-1);
}

/**
 * @brief 向动态纹理环的下一槽位写入新视频帧，并轮换 current/next 索引（Vulkan 版）。
 * @param texture_set 目标纹理环（引用，会被修改）；frame —— 新视频帧数据。
 * @note 思路：分辨率不变时只做 memcpy + 重录常驻命令缓冲 + 提交，不再创建/销毁 Vulkan 对象；
 *       分辨率变化时才销毁并重建整组纹理。支持时间线信号量时由渲染提交等待上传完成，
 *       否则回退到提交后等待围栏。
 * @return true 上传与轮换成功，false 尺寸非法/创建上传资源失败。
 */
bool VulkanTextureManagerImpl::UploadDynamicTexture(
        // 参数续行：目标纹理集。
        LinuxDynamicTextureSet &texture_set, const RoboGo::app::VideoFrame &frame,
        // 参数续行：等待超时与上传结果输出。
        const std::uint64_t wait_timeout_ns, VulkanTextureManager::UploadResult &result,
        // 参数续行：时间戳查询池与起始索引。
        VkQueryPool timestamp_pool, const std::uint32_t timestamp_first_query) {
    // 先把结果默认设为失败，只有校验、等待和提交成功后才改为其他状态。
    result = VulkanTextureManager::UploadResult::Failed;
    // 宽高必须为正，零或负尺寸无法分配有效的二维图像。
    if (frame.width <= 0 || frame.height <= 0) {
        // 参数非法时直接失败，不读取像素缓冲。
        return false;
    }
    // 按宽、高和 RGBA 四字节计算本帧所需的最小像素字节数。
    const std::size_t expected_bytes = static_cast<std::size_t>(frame.width) *
                                       // 行跨度：高度 × 4 字节。
                                       static_cast<std::size_t>(frame.height) * 4u;
    // 检查 buffer 是否足以覆盖整帧，避免 memcpy 越界读取。
    if (frame.buffer.size() < expected_bytes) {
        // 像素数据不足时返回失败，不触碰现有纹理环。
        return false;
    }

    // 分辨率变化：整组重建（只在切换分辨率时发生，不在每帧热路径上）。
    if (texture_set.width != frame.width || texture_set.height != frame.height) {
        // 分辨率变化时先销毁旧环及 pending 关联，再按新尺寸重建。
        DestroyDynamicTextureSet(texture_set);
        // 使用新帧创建整组纹理；失败时保持 Failed 并返回 false。
        if (!CreateDynamicTextureRing(texture_set, frame)) return false;
        // 首帧已在创建环时同步上传，因此直接标记为 Uploaded。
        result = VulkanTextureManager::UploadResult::Uploaded;
        // 重建并首帧上传成功。
        return true;
    }

    // 本次写入始终选择 next_index 指向的槽，而不是当前显示槽。
    LinuxVideoTexture &texture = texture_set.textures[texture_set.next_index];
    // 时间线模式与 fence 模式使用不同的 staging 覆写保护。
    if (timeline_supported_) {
        // CPU 只等待该槽上一次上传拷贝完成，才能覆写 staging。
        // 超时是正常背压：不拷贝、不提交、不推进 current/next，继续显示旧纹理。
        const VkResult wait_result = WaitTimelineValue(texture.upload_value, wait_timeout_ns);
        // 超时或尚未就绪属于正常背压，不按真实 GPU 错误处理。
        if (wait_result == VK_TIMEOUT || wait_result == VK_NOT_READY) {
            // 把公共结果设为 Skipped，调用方保留当前显示纹理。
            result = VulkanTextureManager::UploadResult::Skipped;
            // 返回 false，且尚未复制像素或推进环索引。
            return false;
        }
        // 除超时/未就绪外的等待失败均视为真实错误。
        if (wait_result != VK_SUCCESS) {
            // 记录时间线等待错误码，便于定位设备或同步问题。
            SPDLOG_ERROR("等待视频上传时间线失败 result={}", static_cast<int>(wait_result));
            // 返回 false，避免在旧上传仍可能读取 staging 时继续覆写。
            return false;
        }
    // 回退路径：保持原有无限等待，因为紧接着要在本帧渲染这张纹理。
    } else if (texture.upload_pending) {
        // fence 回退路径无限等待该槽上一次上传完成，防止 CPU 覆写仍在使用的暂存内存。
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        // fence 已等待完成，清除在途标记。
        texture.upload_pending = false;
    }

    // 把新帧 RGBA 数据复制到该槽常驻且已映射的 staging 内存。
    std::memcpy(texture.staging_mapped, frame.buffer.data(), expected_bytes);
    // 仅非 coherent 内存需要显式刷新，coherent 路径跳过。
    if (texture.staging_needs_flush) {
        // 刷新范围结构先零初始化。
        VkMappedMemoryRange range = {};
        // 填写映射内存范围结构类型。
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        // 目标为当前槽的 staging 显存。
        range.memory = texture.staging_memory;
        // 从映射区起始位置刷新。
        range.offset = 0;
        // 刷新整个内存分配，保证完整帧对 GPU 可见。
        range.size = VK_WHOLE_SIZE;
        // 执行主机缓存刷新；返回值未检查，需作者确认失败处理。
        vkFlushMappedMemoryRanges(device_, 1, &range);
    }

    // 只有 fence 回退路径需要在重新提交前复位围栏。
    if (!timeline_supported_) {
        // 复用前清除上一次 fence 的已信号状态。
        vkResetFences(device_, 1, &texture.upload_fence);
    }
    // 非合并路径需要立即录制并提交独立上传命令。
    if (!merge_upload_enabled_) {
        // 复位该槽常驻上传命令缓冲，清除上一帧录制内容。
        vkResetCommandBuffer(texture.upload_command, 0);
        // 一次性命令缓冲开始信息先零初始化。
        VkCommandBufferBeginInfo begin_info = {};
        // 填写命令缓冲开始信息的结构类型。
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        // 标记该命令缓冲只提交使用一次。
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        // 开始录制独立上传命令。
        vkBeginCommandBuffer(texture.upload_command, &begin_info);
        // 写入时间戳、布局屏障和整张图像拷贝命令。
        RecordUploadCopyCommands(texture, texture.upload_command, timestamp_pool,
                                 // 拷贝命令参数续行：时间戳起始索引。
                                 timestamp_first_query);
        // 结束命令缓冲录制，随后可提交到队列。
        vkEndCommandBuffer(texture.upload_command);
    }

    // 合并路径只更新 staging 和环状态，实际 GPU 命令等待主渲染录制。
    if (merge_upload_enabled_) {
        // 数据已复制到 staging；保存旧环状态，若主渲染获取交换链失败可完整回滚。
        pending_upload_index_ = texture_set.next_index;
        // 保存上传前 current_index，供主提交失败时回滚显示槽。
        pending_previous_current_ = texture_set.current_index;
        // 保存上传前 next_index，供取消 pending 时恢复写入位置。
        pending_previous_next_ = texture_set.next_index;
        // 保存该槽原 ready 状态，避免取消后误显示从未完成的内容。
        pending_previous_ready_ = texture.ready;
        // 乐观标记新槽可用；若主提交失败，CancelPendingUpload 会恢复旧值。
        texture.ready = true;
        // 提前把当前显示槽切到新槽，主渲染将使用已复制到 staging 的更新。
        texture_set.current_index = texture_set.next_index;
        // 推进下一写入槽并按环容量回绕。
        texture_set.next_index = platform::NextVideoRingIndex(
                // 日志参数：下一纹理槽索引与环容量。
                texture_set.next_index, texture_set.ring_size);
        // 合并上传的 CPU 阶段已完成，公共结果报告 Uploaded。
        result = VulkanTextureManager::UploadResult::Uploaded;
        // 返回 true；此时 GPU 拷贝尚未提交，仍依赖后续主渲染提交。
        return true;
    }

    // 独立上传提交信息先零初始化。
    VkSubmitInfo submit_info = {};
    // 填写提交信息的结构类型。
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    // 本次只提交该槽的一个上传命令缓冲。
    submit_info.commandBufferCount = 1;
    // 指定常驻上传命令缓冲地址。
    submit_info.pCommandBuffers = &texture.upload_command;

    // 时间线模式分配本次上传完成值；fence 模式不使用时间线，值为 0。
    const uint64_t signal_value = timeline_supported_ ? AllocateTimelineValue() : 0;
    // 时间线提交扩展先零初始化，仅在时间线路径填写。
    VkTimelineSemaphoreSubmitInfo timeline_submit = {};
    // 上传等待的信号量固定为共享视频时间线。
    VkSemaphore upload_wait_semaphore = video_timeline_;
    // 等待目标初始化为该槽最近一次渲染完成值。
    uint64_t upload_wait_value = texture.last_render_value;
    // 旧渲染对图像的读取需在传输拷贝开始前完成，因此等待阶段为 TRANSFER。
    VkPipelineStageFlags upload_wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    // 只有时间线可用且旧渲染值大于 0 时才需要 GPU 侧等待。
    const bool upload_waits_render = timeline_supported_ && texture.last_render_value > 0;
    // 时间线路径需要填写信号值和可选的旧渲染等待。
    if (timeline_supported_) {
        // 填写时间线提交扩展的结构类型。
        timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        // 本次上传提交发出一个时间线信号值。
        timeline_submit.signalSemaphoreValueCount = 1;
        // 提供本次上传完成后达到的 signal_value。
        timeline_submit.pSignalSemaphoreValues = &signal_value;
        // 提交携带一个信号量。
        submit_info.signalSemaphoreCount = 1;
        // 信号量为共享视频时间线。
        submit_info.pSignalSemaphores = &video_timeline_;
        // 把时间线等待/信号值扩展链接到普通提交信息。
        submit_info.pNext = &timeline_submit;
        // 该槽曾被渲染采样时，加入上传对旧渲染的 GPU 等待。
        if (upload_waits_render) {
            // 上一次采样该槽位的渲染可能仍在 GPU 上执行：让拷贝在 TRANSFER 阶段等它结束，
            // 而不是在 CPU 上阻塞主线程。
            timeline_submit.waitSemaphoreValueCount = 1;
            // 提供需要等待的旧渲染时间线值。
            timeline_submit.pWaitSemaphoreValues = &upload_wait_value;
            // 等待一个信号量。
            submit_info.waitSemaphoreCount = 1;
            // 指定共享视频时间线数组。
            submit_info.pWaitSemaphores = &upload_wait_semaphore;
            // 指定旧渲染等待发生在传输阶段。
            submit_info.pWaitDstStageMask = &upload_wait_stage;
        }
    }
    // 提交独立上传；时间线路径不使用 fence，fence 路径在完成时发出 upload_fence。
    VkResult err = vkQueueSubmit(queue_, 1, &submit_info,
                                 // 提交参数续行：无时间线时使用上传围栏。
                                 timeline_supported_ ? VK_NULL_HANDLE : texture.upload_fence);
    // 只有提交返回 VK_SUCCESS 才继续更新上传状态和环索引。
    if (err != VK_SUCCESS) {
        // 提交失败返回 false；此时不能把该帧视为已上传。
        return false;
    }
    // 独立提交成功后累计实际上传提交次数，合并上传不计入。
    ++independent_upload_submits_;
    // 同步更新应用性能统计中的上传提交计数。
    RoboGo::app::perf::AddUploadSubmit();
    // 时间线模式通过信号值跟踪拷贝完成，不立即阻塞 CPU。
    if (timeline_supported_) {
        // 不阻塞主线程：渲染提交会在采样前等待这个时间线值。
        texture.upload_value = signal_value;
        // 命令已由队列提交，无需 fence 在途标记。
        texture.upload_pending = false;
    // fence 回退分支需要同步等待本次拷贝。
    } else {
        // 先标记 fence 上传在途，随后立即等待。
        texture.upload_pending = true;
        // 回退路径：本帧马上要渲染这张纹理，必须等拷贝完成。
        vkWaitForFences(device_, 1, &texture.upload_fence, VK_TRUE, UINT64_MAX);
        // 等待结束后清除在途标记。
        texture.upload_pending = false;
    }

    // 拷贝已提交或完成，标记该槽内容可用于采样。
    texture.ready = true;
    // 把当前显示槽推进到刚提交的上传槽。
    texture_set.current_index = texture_set.next_index;
    // 把下一写入槽推进到环中的下一个位置。
    texture_set.next_index = platform::NextVideoRingIndex(
            // 日志参数：下一纹理槽索引与环容量。
            texture_set.next_index, texture_set.ring_size);
    // 独立上传及索引轮换均已完成。
    result = VulkanTextureManager::UploadResult::Uploaded;
    // 返回 true。
    return true;
}

/**
 * @brief 销毁纹理环中的全部纹理，用于后端析构或分辨率变化时释放显存。
 * @param texture_set 目标纹理环（引用，其全部槽位与尺寸状态都会被复位）。
 * @note 思路：遍历 textures 数组逐个调用 DestroyVulkanTexture，并把环尺寸/索引复位。
 */
void VulkanTextureManagerImpl::DestroyDynamicTextureSet(LinuxDynamicTextureSet &texture_set) {
    // 分辨率切换可能发生在一次尚未提交的 pending 上传之后，先解除旧槽位关联。
    CancelPendingUpload();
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
    // 复位下一写入槽；ring_size 是配置值，不能在销毁后清零，否则重建无法使用。
    texture_set.next_index = texture_set.ring_size > 1 ? 1 : 0;
}

/**
 * @brief 包装 impl->UploadDynamicTexture 的公共上传入口（udp_video_textures_ 由外部传入）。
 * @param frame 新视频帧；宽高为 0 或 buffer 不足时返回 Failed。
 * @param wait_timeout_ns 时间线等待超时；UINT64_MAX 表示无限等待。
 * @param timestamp_pool GPU 时间戳池；为空时跳过上传耗时查询。
 * @param timestamp_first_query 本次上传使用的查询起始索引。
 * @return UploadResult（Uploaded / Skipped / Failed）；主调用方据此决定是否推进环索引。
 * @note 上传的是 udp_video_textures_（UDP 视频纹理环），不是小地图等静态纹理。
 */
VulkanTextureManager::UploadResult VulkanTextureManagerImpl::UploadVideoFrame(
        // 参数续行：视频帧。
        const app::VideoFrame &frame, const std::uint64_t wait_timeout_ns,
        // 参数续行：等待超时与时间戳查询。
        VkQueryPool timestamp_pool, const std::uint32_t timestamp_first_query) {
    // 结果先默认构造，由 UploadDynamicTexture 写入明确的三态值。
    VulkanTextureManager::UploadResult result;
    // UploadDynamicTexture 内部会把 result 设成 Failed/Skipped/Uploaded，返回值只是给调用方便利。
    (void)UploadDynamicTexture(udp_video_textures_, frame, wait_timeout_ns, result,
                               // 内部上传参数续行：查询池与起始索引。
                               timestamp_pool, timestamp_first_query);
    // 返回内部上传结果，保留 Skipped 与 Failed 的区别。
    return result;
}

/**
 * @brief 当前正在显示的 UDP 视频纹理槽的 upload_value（时间线值）。
 * @return 该槽上次上传使用的时间线值；纹理环未创建时返回 0。
 * @note 渲染提交会用这个值作为 waitSemaphoreValues，保证拷贝与采样之间正确串行。
 */
uint64_t VulkanTextureManagerImpl::CurrentVideoUploadValue() const {
    // 环宽度不大于 0 表示尚未成功建环，没有可报告的上传值。
    if (udp_video_textures_.width <= 0) return 0;
    // 返回当前显示槽最近一次上传对应的时间线完成值。
    return udp_video_textures_.textures[udp_video_textures_.current_index].upload_value;
}

/**
 * @brief 记录当前显示槽的渲染使用的时间线值。
 * @param value 本次渲染提交分配的时间线值（由 AllocateTimelineValue 递增而来）。
 * @note 下次 UploadDynamicTexture 上传同一槽时，会在时间线上等待这个值，
 *       防止覆写仍在被 fragment shader 采样的 staging buffer。
 */
void VulkanTextureManagerImpl::RecordVideoRenderValue(const uint64_t value) {
    // 尚未建环时没有可记录的纹理槽，直接忽略。
    if (udp_video_textures_.width <= 0) return;
    // 把本次主渲染值写到当前显示槽，供下一次同槽上传等待旧读取结束。
    udp_video_textures_.textures[udp_video_textures_.current_index].last_render_value = value;
}

/**
 * @brief 公共接口：上传一帧新视频到纹理环的下一槽。
 * @return UploadResult；impl 内部记录计数器并根据 merge 模式决定"立即提交"还是"等待主渲染合并提交"。
 */
VulkanTextureManager::UploadResult VulkanTextureManager::UploadVideoFrame(
        // 参数续行：视频帧。
        const app::VideoFrame &frame, const std::uint64_t wait_timeout_ns,
        // 参数续行：等待超时与时间戳查询。
        VkQueryPool timestamp_pool, const std::uint32_t timestamp_first_query) {
    // 公共视频上传接口直接转发给实现体。
    return impl_->UploadVideoFrame(frame, wait_timeout_ns, timestamp_pool,
                                   // 内部上传参数续行：起始查询索引。
                                   timestamp_first_query);
}

/**
 * @brief 取当前显示槽的 upload_value（时间线信号量值）。
 */
uint64_t VulkanTextureManager::CurrentVideoUploadValue() const {
    // 转发当前显示槽上传时间线值查询。
    return impl_->CurrentVideoUploadValue();
}

/**
 * @brief 记录主渲染提交给当前显示槽分配的时间线值。
 */
void VulkanTextureManager::RecordVideoRenderValue(const uint64_t value) {
    // 转发当前显示槽渲染时间线值记录。
    impl_->RecordVideoRenderValue(value);
}

/**
 * @brief merge 模式下是否有待合并的上传。
 */
bool VulkanTextureManager::HasPendingUpload() const { return impl_->HasPendingUpload(); }

/**
 * @brief 待合并上传槽的 last_render_value（用于主渲染在该值之后采样）。
 */
std::uint64_t VulkanTextureManager::PendingUploadRenderValue() const {
    // 转发 pending 槽旧渲染等待值查询。
    return impl_->PendingUploadRenderValue();
}

/**
 * @brief 在主渲染命令缓冲中录制待合并上传的拷贝命令。
 */
bool VulkanTextureManager::RecordPendingUpload(VkCommandBuffer command_buffer,
                                               // 参数续行：时间戳查询池。
                                               VkQueryPool timestamp_pool,
                                               // 参数续行：起始查询索引。
                                               std::uint32_t timestamp_first_query) {
    // 把主命令缓冲、查询池和起始编号转发给 pending 录制实现。
    return impl_->RecordPendingUpload(command_buffer, timestamp_pool, timestamp_first_query);
}

/**
 * @brief 主渲染提交成功后确认 pending 上传。
 */
void VulkanTextureManager::CompletePendingUpload(const std::uint64_t render_value) {
    // 转发主渲染成功后的 pending 确认及时间线更新。
    impl_->CompletePendingUpload(render_value);
}

/**
 * @brief 主渲染提交未成功（交换链过期等）时回滚 pending 上传。
 */
void VulkanTextureManager::CancelPendingUpload() { impl_->CancelPendingUpload(); }

}  // namespace RoboGo::platform::detail
