// vulkan_texture_internal.hpp：纹理管理器实现体的私有声明。
// 只在 src/platform/vulkan_texture*.cpp 之间共享，不对外暴露。
//
// 所有权：所有 VkImage/VkBuffer/命令缓冲/围栏由 VulkanTextureManagerImpl 在 Initialize
// 之后创建，统一经 DestroyVulkanTexture / DestroyDynamicTextureSet / Shutdown 释放。
// 线程约束：创建、上传提交与渲染提交都在渲染（主）线程；GPU 侧"上传→采样"的先后
// 由时间线信号量（timeline_supported_）协调，不可用时回退为 CPU 等待围栏。
// 上下游：app 层提交 VideoFrame/DecodedImage，渲染器通过 app::TextureView 采样纹理。
#pragma once

#include "platform/vulkan_texture.hpp"
#include <array>

namespace RoboGo::platform::detail {

// LinuxVideoTexture —— 单张 Vulkan 纹理及其常驻上传资源。
// 生命周期：CreateVulkanImage（图像/视图/显存）→ CreateVideoDescriptorSet（ImGui 描述符）
// → CreatePersistentUploadResources（staging + 命令缓冲 + 围栏）；释放统一走 DestroyVulkanTexture。
// 所有权：所有句柄由本结构独占，销毁前不得拷贝或共享给其它模块。
// 线程约束：只在渲染/主线程访问；跨提交的 GPU 依赖由 upload_value / last_render_value 表达。
struct LinuxVideoTexture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    // 由 ImGui_ImplVulkan_AddTexture 创建，销毁时需同步移除（见 DestroyVulkanTexture）。
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    // 常驻映射指针：创建时 map 一次，每帧直接 memcpy，销毁时统一 unmap。
    void *staging_mapped = nullptr;
    // true 表示该内存非 HOST_COHERENT，拷贝后必须 vkFlushMappedMemoryRanges，否则 GPU 读到旧数据。
    bool staging_needs_flush = false;
    // 常驻上传命令缓冲与围栏：每帧 reset + 重录 + 复用，避免重建对象。
    VkCommandBuffer upload_command = VK_NULL_HANDLE;
    VkFence upload_fence = VK_NULL_HANDLE;
    // 仅围栏回退路径使用：true 表示有一次提交尚未等待，覆写 staging 前必须先等它完成。
    bool upload_pending = false;
    // 最近一次上传提交在 video_timeline_ 上领取的时间线值；0 表示从未上传。
    uint64_t upload_value = 0;
    // 最近一次采样本纹理的渲染提交值；上传时据此在 GPU 侧等待旧读完成，避免写读冲突。
    uint64_t last_render_value = 0;
    int width = 0;
    int height = 0;
    // true 表示图像内容已填充且布局可采样；未就绪的槽位不应被提交渲染。
    bool ready = false;
};

// LinuxDynamicTextureSet —— UDP 视频纹理环。
// 轮换：上传写入 next_index，成功后把它提为 current_index 并前移 next_index。
// 3~6 槽的用途：渲染仍可能采样上一帧时，CPU/GPU 已能往下一个槽写新帧，减少等待。
// 生命周期：CreateDynamicTextureRing 按首帧分辨率一次性建满整组；分辨率变化时整组重建。
// 线程约束：索引只在渲染（主）线程推进，上传与渲染提交同线程，因此无需加锁。
struct LinuxDynamicTextureSet {
    static constexpr std::size_t kMaxRingSize = 6;
    std::array<LinuxVideoTexture, kMaxRingSize> textures;
    // 实际使用槽数，由启动配置固定；热路径只读。
    std::size_t ring_size = 4;
    // current_index 供渲染采样、next_index 供下次上传写入；两者始终不同，保证采样中的纹理不被覆写。
    std::size_t current_index = 0;
    std::size_t next_index = 1;
    int width = 0;
    int height = 0;
};

// VulkanTextureManagerImpl —— 纹理管理器的完整实现状态与算法声明。
// 方法按职责分在 vulkan_texture.cpp（公共/图像生命周期）、vulkan_texture_static.cpp
// 与 vulkan_texture_video.cpp 中，避免单个编译单元继续膨胀。
// 生命周期：Initialize 创建（可选）时间线信号量；纹理槽位在首次上传时按需创建，
// Shutdown 统一释放动态纹理环、静态纹理与信号量。
struct VulkanTextureManagerImpl {
    // 设备句柄与上传命令池由渲染后端注入，生命周期由调用方保证长于本对象；
    // 本类只负责在其上创建/销毁纹理相关的从属资源。
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool texture_upload_command_pool_ = VK_NULL_HANDLE;
    VkSampler video_texture_sampler_ = VK_NULL_HANDLE;
    VkAllocationCallbacks *allocator_ = nullptr;
    // 实际环容量，由应用层在 Initialize 时写入；销毁后仍保留配置值。
    std::size_t configured_ring_size_ = 4;
    // 合并路径：已 memcpy、等待主渲染命令录入的槽位，以及取消时需要恢复的环状态。
    std::size_t pending_upload_index_ = static_cast<std::size_t>(-1);
    std::size_t pending_previous_current_ = 0;
    std::size_t pending_previous_next_ = 1;
    bool pending_previous_ready_ = false;
    bool merge_upload_enabled_ = false;
    // 实际 vkQueueSubmit 的动态上传次数；只在渲染线程递增，关闭时输出一次用于 A/B。
    std::uint64_t independent_upload_submits_ = 0;
    // 时间线信号量可用性：false 时上传同步全部退回 CPU 等待围栏（见 vulkan_texture_video.cpp）。
    bool timeline_supported_ = false;
    // 全局唯一的上传时间线信号量，被所有纹理槽共享；video_timeline_value_ 单调自增分配，
    // 值 0 保留给"无提交"，因此 0 永远不作为等待目标。
    VkSemaphore video_timeline_ = VK_NULL_HANDLE;
    uint64_t video_timeline_value_ = 0;
    // UDP 视频纹理环；分辨率变化时整组销毁重建（不在每帧热路径上）。
    LinuxDynamicTextureSet udp_video_textures_;
    // 小地图底图与其地形叠加层，均为启动时上传一次、之后只读的静态纹理。
    LinuxVideoTexture mini_map_texture_;
    LinuxVideoTexture mini_map_terrain_texture_;

    // 基础设施：Vulkan 错误处理与内存类型匹配（实现见 vulkan_texture.cpp）。
    static void CheckVkResult(VkResult err);
    [[nodiscard]] uint32_t FindMemoryType(uint32_t type_filter,
                                          VkMemoryPropertyFlags properties) const;
    // 时间线值分配与等待：只在渲染线程提交路径使用，保证值与提交一一对应。
    [[nodiscard]] uint64_t AllocateTimelineValue();
    [[nodiscard]] VkResult WaitTimelineValue(uint64_t value, std::uint64_t timeout_ns) const;

    // 图像生命周期：创建（含首帧上传）与销毁必须成对使用；销毁后结构回到"未创建"可复用状态。
    [[nodiscard]] bool CreateVulkanImage(const uint8_t *data, int width, int height,
                                         LinuxVideoTexture &texture);
    void DestroyVulkanTexture(LinuxVideoTexture &texture);
    void CreateVideoDescriptorSet(LinuxVideoTexture &texture);
    [[nodiscard]] static app::TextureView BuildTextureView(const LinuxVideoTexture &texture);

    // 静态纹理上传（小地图/地形）：只在启动或数据更新时调用，不属于每帧热路径。
    [[nodiscard]] bool UploadStaticTexture(LinuxVideoTexture &texture, const uint8_t *data,
                                           int width, int height);
    [[nodiscard]] bool UploadStaticImage(app::TextureSlot slot,
                                         const resource::DecodedImage &image);

    // 动态视频纹理环：常驻上传资源、整组创建/销毁与逐帧上传（实现见 vulkan_texture_video.cpp）。
    // 注意：这些方法都要求在同一渲染线程内串行调用，跨线程调用会破坏索引与时间线值的配对。
    [[nodiscard]] bool CreatePersistentUploadResources(LinuxVideoTexture &texture, int width,
                                                       int height);
    [[nodiscard]] bool CreateDynamicTextureRing(LinuxDynamicTextureSet &texture_set,
                                                const app::VideoFrame &frame);
    [[nodiscard]] bool UploadDynamicTexture(LinuxDynamicTextureSet &texture_set,
                                            const app::VideoFrame &frame,
                                            std::uint64_t wait_timeout_ns,
                                            VulkanTextureManager::UploadResult &result,
                                            VkQueryPool timestamp_pool,
                                            std::uint32_t timestamp_first_query);
    // 把已 memcpy 到 staging 的待上传帧录入主渲染命令；不独立提交。
    void RecordUploadCopyCommands(LinuxVideoTexture &texture, VkCommandBuffer command_buffer,
                                  VkQueryPool timestamp_pool,
                                  std::uint32_t timestamp_first_query);
    [[nodiscard]] bool RecordPendingUpload(VkCommandBuffer command_buffer,
                                           VkQueryPool timestamp_pool,
                                           std::uint32_t timestamp_first_query);
    [[nodiscard]] bool HasPendingUpload() const;
    [[nodiscard]] std::uint64_t PendingUploadRenderValue() const;
    void CompletePendingUpload(std::uint64_t render_value);
    void CancelPendingUpload();
    void DestroyDynamicTextureSet(LinuxDynamicTextureSet &texture_set);
    [[nodiscard]] VulkanTextureManager::UploadResult UploadVideoFrame(
            const app::VideoFrame &frame, std::uint64_t wait_timeout_ns,
            VkQueryPool timestamp_pool, std::uint32_t timestamp_first_query);
    // 当前显示槽位的上传时间线值：渲染提交据此等待本帧拷贝完成后再采样。
    [[nodiscard]] uint64_t CurrentVideoUploadValue() const;
    // 记录最近一次渲染提交值，供下一次上传在 GPU 侧等待旧读结束。
    void RecordVideoRenderValue(uint64_t value);

    // 按槽位取出可直接交给 ImGui 的纹理视图；槽位无有效纹理时返回空视图。
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;
    // 生命周期入口：Initialize 创建时间线信号量，Shutdown 释放全部纹理与信号量。
    void Initialize(bool timeline_supported, std::size_t ring_size = 4,
                    bool merge_upload_render = false);
    void Shutdown();
};

}  // namespace RoboGo::platform::detail
