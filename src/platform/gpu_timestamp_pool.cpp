// gpu_timestamp_pool.cpp：可选 GPU 时间戳查询；默认不创建，读取使用 QUERY 位避免等待。
#include "gpu_timestamp_pool.hpp"

#include "app/perf_stats.hpp"

#include <array>

namespace RoboGo::platform::detail {

bool GpuTimestampPool::Initialize(VkDevice device, VkPhysicalDevice physical_device,
                                  const VkAllocationCallbacks *allocator, const bool enabled) {
    if (!enabled) return false;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical_device, &properties);
    if (properties.limits.timestampPeriod <= 0.0f) return false;

    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = kFrames * kQueriesPerFrame;
    if (vkCreateQueryPool(device, &info, allocator, &pool_) != VK_SUCCESS) {
        pool_ = VK_NULL_HANDLE;
        return false;
    }
    period_ = properties.limits.timestampPeriod;
    return true;
}

void GpuTimestampPool::Destroy(VkDevice device, const VkAllocationCallbacks *allocator) {
    if (pool_ != VK_NULL_HANDLE) vkDestroyQueryPool(device, pool_, allocator);
    pool_ = VK_NULL_HANDLE;
}

void GpuTimestampPool::BeginRender(VkCommandBuffer command_buffer) {
    if (pool_ == VK_NULL_HANDLE) return;
    const uint32_t base = frame_slot_ * kQueriesPerFrame;
    // 只重置 render 两个 query；upload 两个由上传命令自己重置，避免把已写入的上传时间抹掉。
    vkCmdResetQueryPool(command_buffer, pool_, base + 2, 2);
    vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool_, base + 2);
    initialized_frame_[frame_slot_] = true;
}

void GpuTimestampPool::EndRender(VkCommandBuffer command_buffer) {
    if (pool_ == VK_NULL_HANDLE) return;
    const uint32_t base = frame_slot_ * kQueriesPerFrame;
    vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool_, base + 3);
}

void GpuTimestampPool::MarkUploadRecorded() {
    if (pool_ != VK_NULL_HANDLE) upload_recorded_[frame_slot_] = true;
}

void GpuTimestampPool::Poll(VkDevice device) {
    if (pool_ == VK_NULL_HANDLE) return;
    // 读取两帧前的 slot，给 GPU 足够完成时间；NOT_READY 时跳过，绝不阻塞主线程。
    const uint32_t poll_slot = (frame_slot_ + kFrames - 2) % kFrames;
    if (!initialized_frame_[poll_slot]) return;
    const uint32_t base = poll_slot * kQueriesPerFrame;
    auto read_pair = [device, pool = pool_, base](const uint32_t first,
                                                  std::array<std::uint64_t, 2> &values) {
        return vkGetQueryPoolResults(device, pool, base + first, 2, sizeof(values),
                                     values.data(), sizeof(std::uint64_t),
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    };

    const auto to_ms = [this](const std::uint64_t begin, const std::uint64_t end) {
        return end >= begin ? static_cast<double>(end - begin) *
                                      static_cast<double>(period_) / 1'000'000.0
                            : -1.0;
    };
    std::array<std::uint64_t, 2> upload_values{};
    std::array<std::uint64_t, 2> render_values{};
    if (upload_recorded_[poll_slot] && read_pair(0, upload_values)) {
        upload_ms_[poll_slot] = to_ms(upload_values[0], upload_values[1]);
        upload_result_ready_[poll_slot] = true;
        upload_recorded_[poll_slot] = false;
    }
    const bool render_ready = read_pair(2, render_values);

    // 没有上传的帧，upload 保持 -1；已提前读好的 upload 值与本帧 render 一起发布。
    if (render_ready) {
        RoboGo::app::perf::RecordGpuTiming(
                upload_result_ready_[poll_slot] ? upload_ms_[poll_slot] : -1.0,
                to_ms(render_values[0], render_values[1]));
        upload_result_ready_[poll_slot] = false;
    }
}

}  // namespace RoboGo::platform::detail
