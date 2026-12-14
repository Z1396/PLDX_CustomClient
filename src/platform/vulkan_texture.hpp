// vulkan_texture.hpp：Vulkan 纹理管理器的私有接口。
// 负责静态纹理（小地图/地形叠层）与 UDP 视频动态纹理环的创建、上传、轮换与销毁；
// LinuxPlatformBackend 只保留窗口、交换链、帧提交等职责。
#pragma once

#include <pch.hpp>
#include "app/application_types.hpp"
#include "resource/resources.hpp"
#include <memory>
#include <vulkan/vulkan.h>

namespace RoboGo::platform::detail {

// 纹理管理器实现体（定义在 vulkan_texture_internal.hpp，按静态/动态拆到多个 .cpp）。
struct VulkanTextureManagerImpl;

// VulkanTextureManager —— 纹理资源管理：图像/视图/显存/描述符/常驻上传资源。
// 使用 PIMPL，把大量 Vulkan 细节留在 .cpp，避免头文件扩散依赖。
class VulkanTextureManager {
public:
    VulkanTextureManager(VkPhysicalDevice physical_device,
                         VkDevice device,
                         VkQueue queue,
                         VkCommandPool upload_command_pool,
                         VkSampler sampler,
                         VkAllocationCallbacks *allocator);
    ~VulkanTextureManager();

    VulkanTextureManager(const VulkanTextureManager &) = delete;
    VulkanTextureManager &operator=(const VulkanTextureManager &) = delete;

    // 初始化时间线信号量（timeline_supported=false 时回退到围栏路径）。
    void Initialize(bool timeline_supported);

    // 销毁全部纹理与时间线信号量；必须在 Vulkan 设备销毁前调用。
    void Shutdown();

    // 上传 UDP 视频帧（仅 UdpVideo 槽有效）。
    [[nodiscard]] bool UploadVideoFrame(const app::VideoFrame &frame);

    // 上传启动时解码的静态图像（仅 MiniMap / MiniMapTerrain 槽有效）。
    [[nodiscard]] bool UploadStaticImage(app::TextureSlot slot,
                                        const resource::DecodedImage &image);

    // 获取指定槽位当前可用的纹理视图。
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;

    // 时间线信号量查询与推进（供渲染提交等待/记录）。
    [[nodiscard]] bool timeline_supported() const;
    [[nodiscard]] VkSemaphore timeline_semaphore() const;
    [[nodiscard]] uint64_t AllocateTimelineValue();
    [[nodiscard]] bool WaitTimelineValue(uint64_t value) const;
    [[nodiscard]] uint64_t CurrentVideoUploadValue() const;
    void RecordVideoRenderValue(uint64_t value);

private:
    std::unique_ptr<VulkanTextureManagerImpl> impl_;
};

}  // namespace RoboGo::platform::detail
