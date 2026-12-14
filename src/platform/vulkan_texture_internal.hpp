// vulkan_texture_internal.hpp：纹理管理器实现体的私有声明。
// 只在 src/platform/vulkan_texture*.cpp 之间共享，不对外暴露。
#pragma once

#include "platform/vulkan_texture.hpp"
#include <array>

namespace RoboGo::platform::detail {

// LinuxVideoTexture —— 单张 Vulkan 纹理及其常驻上传资源。
struct LinuxVideoTexture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    void *staging_mapped = nullptr;
    bool staging_needs_flush = false;
    VkCommandBuffer upload_command = VK_NULL_HANDLE;
    VkFence upload_fence = VK_NULL_HANDLE;
    bool upload_pending = false;
    uint64_t upload_value = 0;
    uint64_t last_render_value = 0;
    int width = 0;
    int height = 0;
    bool ready = false;
};

// LinuxDynamicTextureSet —— UDP 视频纹理环。
struct LinuxDynamicTextureSet {
    static constexpr std::size_t kRingSize = 3;
    std::array<LinuxVideoTexture, kRingSize> textures;
    std::size_t current_index = 0;
    std::size_t next_index = 1;
    int width = 0;
    int height = 0;
};

// VulkanTextureManagerImpl —— 纹理管理器的完整实现状态与算法声明。
// 方法按职责分在 vulkan_texture.cpp（公共/图像生命周期）、vulkan_texture_static.cpp
// 与 vulkan_texture_video.cpp 中，避免单个编译单元继续膨胀。
struct VulkanTextureManagerImpl {
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool texture_upload_command_pool_ = VK_NULL_HANDLE;
    VkSampler video_texture_sampler_ = VK_NULL_HANDLE;
    VkAllocationCallbacks *allocator_ = nullptr;
    bool timeline_supported_ = false;
    VkSemaphore video_timeline_ = VK_NULL_HANDLE;
    uint64_t video_timeline_value_ = 0;
    LinuxDynamicTextureSet udp_video_textures_;
    LinuxVideoTexture mini_map_texture_;
    LinuxVideoTexture mini_map_terrain_texture_;

    static void CheckVkResult(VkResult err);
    [[nodiscard]] uint32_t FindMemoryType(uint32_t type_filter,
                                          VkMemoryPropertyFlags properties) const;
    [[nodiscard]] uint64_t AllocateTimelineValue();
    [[nodiscard]] bool WaitTimelineValue(uint64_t value) const;

    [[nodiscard]] bool CreateVulkanImage(const uint8_t *data, int width, int height,
                                         LinuxVideoTexture &texture);
    void DestroyVulkanTexture(LinuxVideoTexture &texture);
    void CreateVideoDescriptorSet(LinuxVideoTexture &texture);
    [[nodiscard]] static app::TextureView BuildTextureView(const LinuxVideoTexture &texture);

    [[nodiscard]] bool UploadStaticTexture(LinuxVideoTexture &texture, const uint8_t *data,
                                           int width, int height);
    [[nodiscard]] bool UploadStaticImage(app::TextureSlot slot,
                                         const resource::DecodedImage &image);

    [[nodiscard]] bool CreatePersistentUploadResources(LinuxVideoTexture &texture, int width,
                                                       int height);
    [[nodiscard]] bool CreateDynamicTextureRing(LinuxDynamicTextureSet &texture_set,
                                                const app::VideoFrame &frame);
    [[nodiscard]] bool UploadDynamicTexture(LinuxDynamicTextureSet &texture_set,
                                            const app::VideoFrame &frame);
    void DestroyDynamicTextureSet(LinuxDynamicTextureSet &texture_set);
    [[nodiscard]] bool UploadVideoFrame(const app::VideoFrame &frame);
    [[nodiscard]] uint64_t CurrentVideoUploadValue() const;
    void RecordVideoRenderValue(uint64_t value);

    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;
    void Initialize(bool timeline_supported);
    void Shutdown();
};

}  // namespace RoboGo::platform::detail
