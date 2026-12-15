// gpu_timestamp_pool.hpp：Vulkan timestamp query 池的创建、录制与延迟读取。
#pragma once

#include <cstdint>
#include <vulkan/vulkan.h>

namespace RoboGo::platform::detail {

// 所有方法只在渲染主线程调用；device 由 Impl 持有。
class GpuTimestampPool {
public:
    GpuTimestampPool() = default;
    ~GpuTimestampPool() = default;

    bool Initialize(VkDevice device, VkPhysicalDevice physical_device,
                    const VkAllocationCallbacks *allocator, bool enabled);
    void Destroy(VkDevice device, const VkAllocationCallbacks *allocator);

    [[nodiscard]] bool enabled() const { return pool_ != VK_NULL_HANDLE; }
    [[nodiscard]] VkQueryPool pool_handle() const { return pool_; }
    [[nodiscard]] std::uint32_t frame_slot() const { return frame_slot_; }
    // 上传管理器只需要当前 slot 的首 query；render 固定使用 +2/+3。
    [[nodiscard]] std::uint32_t upload_first_query() const {
        return frame_slot_ * kQueriesPerFrame;
    }
    [[nodiscard]] float timestamp_period() const { return period_; }
    void AdvanceFrame() {
        frame_slot_ = (frame_slot_ + 1) % kFrames;
        // 下一次视频上传发生在下一帧 BeginRender 之前，因此必须在推进时清理旧槽状态。
        upload_recorded_[frame_slot_] = false;
        upload_result_ready_[frame_slot_] = false;
    }

    // 每帧命令开始时 reset 四个 query，并写入 render begin；render end 在结束渲染通道后写入。
    void BeginRender(VkCommandBuffer command_buffer);
    void EndRender(VkCommandBuffer command_buffer);

    // 纹理层实际录制了本帧上传 query 后调用；query 0/1 的写入仍由录制函数完成。
    void MarkUploadRecorded();

    // 非阻塞读取上一轮 slot 的结果并推进 slot；无有效数据时不更新 perf。
    void Poll(VkDevice device);

private:
    static constexpr std::uint32_t kFrames = 4;
    static constexpr std::uint32_t kQueriesPerFrame = 4;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    float period_ = 0.0f;
    std::uint32_t frame_slot_ = 0;
    bool initialized_frame_[kFrames]{};
    // 上传命令可能隔帧才有；不能仅凭 query 内存可读取就发布 upload ms。
    bool upload_recorded_[kFrames]{};
    // upload 可能先于 render 两 query 就绪，读到后缓存到同槽下一轮发布。
    bool upload_result_ready_[kFrames]{};
    double upload_ms_[kFrames]{};
};

}  // namespace RoboGo::platform::detail
