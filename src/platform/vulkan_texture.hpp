// vulkan_texture.hpp：Vulkan 纹理管理器的私有接口。
// 负责静态纹理（小地图/地形叠层）与 UDP 视频动态纹理环的创建、上传、轮换与销毁；
// PlatformBackend 只保留窗口、交换链、帧提交等职责。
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

    // 上传结果：成功、忙时跳过（保留旧纹理）、真实失败。
    enum class UploadResult {
        Uploaded,
        Skipped,
        Failed,
    };

    // 初始化时间线信号量与动态环容量；容量已由应用层校验为 3~6。
    void Initialize(bool timeline_supported, std::size_t ring_size = 4,
                    bool merge_upload_render = false);

    // 销毁全部纹理与时间线信号量；必须在 Vulkan 设备销毁前调用。
    void Shutdown();

    // 上传 UDP 视频帧（仅 UdpVideo 槽有效）；wait_timeout_ns 只用于时间线覆写前等待。
    [[nodiscard]] UploadResult UploadVideoFrame(const app::VideoFrame &frame,
                                                std::uint64_t wait_timeout_ns = 1'000'000,
                                                VkQueryPool timestamp_pool = VK_NULL_HANDLE,
                                                std::uint32_t timestamp_first_query = 0);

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

    // 实验性合并：主渲染命令录制前后查询/录入待上传拷贝。
    [[nodiscard]] bool HasPendingUpload() const;
    [[nodiscard]] std::uint64_t PendingUploadRenderValue() const;
    [[nodiscard]] bool RecordPendingUpload(VkCommandBuffer command_buffer,
                                           VkQueryPool timestamp_pool,
                                           std::uint32_t timestamp_first_query);
    void CompletePendingUpload(std::uint64_t render_value);
    // 主渲染提交前若交换链获取失败，丢弃尚未录制/提交的 pending 拷贝。
    void CancelPendingUpload();

    // 生命周期结束时输出的动态视频独立提交计数，仅用于实验路径 A/B 验证。
    [[nodiscard]] std::uint64_t independent_upload_submits() const;

private:
    std::unique_ptr<VulkanTextureManagerImpl> impl_;
};

}  // namespace RoboGo::platform::detail
