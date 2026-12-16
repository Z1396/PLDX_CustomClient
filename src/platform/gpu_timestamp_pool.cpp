// gpu_timestamp_pool.cpp：可选 GPU 时间戳查询；默认不创建，读取使用 QUERY 位避免等待。
//
// 查询池按四个帧槽循环使用，每槽固定四个查询。所有录制都位于主线程的命令缓冲构建中；
// 读取发生在 Present 之后，通过 vkGetQueryPoolResults 不带 WAIT 位非阻塞获取结果。
// Destroy 由后端在 vkDeviceWaitIdle 之后调用，因此销毁时不会再有 GPU 命令引用查询池。
#include "gpu_timestamp_pool.hpp"

// app::perf::RecordGpuTiming：把本次有效区间写入性能统计。
#include "app/perf_stats.hpp"

// std::array：装载一对 64 位 query 结果。
#include <array>

// 平台内部实现命名空间：仅供后端与纹理模块使用。
namespace RoboGo::platform::detail {

/**
 * @brief 读取设备时间戳能力并创建四帧查询池。
 * @param device 关联的逻辑设备。
 * @param physical_device 用于获取 timestampPeriod 的物理设备。
 * @param allocator 可选分配回调。
 * @param enabled false 时遵循性能配置直接禁用。
 * @return true=查询池创建成功；false=禁用、周期无效或 Vulkan 创建失败。
 * @note 失败时 pool_ 保持空句柄，调用方继续使用 CPU 性能指标，不影响渲染。
 */
bool GpuTimestampPool::Initialize(VkDevice device, VkPhysicalDevice physical_device,
                                  // 构造函数参数续行：分配回调与启用标记。
                                  const VkAllocationCallbacks *allocator, const bool enabled) {
    // 性能配置未开启：不查询设备属性，也不创建池。
    if (!enabled) return false;
    // 物理设备属性先零初始化，再由驱动填充。
    VkPhysicalDeviceProperties properties{};
    // 读取时间戳周期及其他设备限制；该调用不依赖队列或交换链。
    vkGetPhysicalDeviceProperties(physical_device, &properties);
    // 非正周期无法把 tick 换算为时间，按不可用处理。
    if (properties.limits.timestampPeriod <= 0.0f) return false;

    // 查询池创建信息使用聚合零初始化，未显式设置的字段均为零。
    VkQueryPoolCreateInfo info{};
    // Vulkan 结构类型标记，驱动据此识别创建信息。
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    // 查询类型为时间戳，而不是遮挡或管线统计。
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    // 四帧 × 每帧四个查询，编号按 frame_slot * 4 + 区间偏移排列。
    info.queryCount = kFrames * kQueriesPerFrame;
    // 创建失败时不向外抛异常，由调用方记录警告并降级。
    if (vkCreateQueryPool(device, &info, allocator, &pool_) != VK_SUCCESS) {
        // 驱动可能改写句柄；显式恢复为空，保证 enabled() 为 false 且 Destroy 安全。
        pool_ = VK_NULL_HANDLE;
        // 返回初始化失败，但不视为渲染致命错误。
        return false;
    }
    // 仅在池创建成功后保存 ns/tick 周期，供 Poll 换算毫秒。
    period_ = properties.limits.timestampPeriod;
    // 初始化成功，后续可以录制和读取查询。
    return true;
}

/**
 * @brief 销毁查询池并清空句柄。
 * @param device 创建池时的逻辑设备。
 * @param allocator 创建池时的分配回调。
 * @note 后端保证调用前设备空闲；空池时跳过 Vulkan 调用。
 */
void GpuTimestampPool::Destroy(VkDevice device, const VkAllocationCallbacks *allocator) {
    // 只有有效池句柄需要销毁，避免向驱动传入空查询池。
    if (pool_ != VK_NULL_HANDLE) vkDestroyQueryPool(device, pool_, allocator);
    // 无论之前是否有效都置空，使重复销毁和 enabled() 检查保持安全。
    pool_ = VK_NULL_HANDLE;
}

/**
 * @brief 在当前帧渲染命令开始时重置并写入 render begin 时间戳。
 * @param command_buffer 当前帧主命令缓冲。
 * @note 只处理 render 的 query 2/3；upload query 0/1 由实际上传命令自行重置和写入。
 */
void GpuTimestampPool::BeginRender(VkCommandBuffer command_buffer) {
    // 未启用或初始化失败：不录制任何查询命令。
    if (pool_ == VK_NULL_HANDLE) return;
    // 计算当前帧槽的首个 query 编号。
    const uint32_t base = frame_slot_ * kQueriesPerFrame;
    // 只重置 render 两个 query；upload 两个由上传命令自己重置，避免把已写入的上传时间抹掉。
    vkCmdResetQueryPool(command_buffer, pool_, base + 2, 2);
    // 在管线顶部记录 render 区间起点；等待中的工作尚未进入各管线阶段。
    vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool_, base + 2);
    // 标记该槽已有 render begin，允许后续 Poll 尝试读取；不代表结果已经就绪。
    initialized_frame_[frame_slot_] = true;
}

/**
 * @brief 在渲染通道和 ImGui 绘制结束后写入 render end 时间戳。
 * @param command_buffer 当前帧主命令缓冲。
 */
void GpuTimestampPool::EndRender(VkCommandBuffer command_buffer) {
    // 空池直接返回，保证禁用路径没有额外 Vulkan 命令。
    if (pool_ == VK_NULL_HANDLE) return;
    // 与 BeginRender 使用同一帧槽和 query 基准。
    const uint32_t base = frame_slot_ * kQueriesPerFrame;
    // 在管线底部记录 render 区间终点，覆盖此前提交到该命令缓冲的渲染工作。
    vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool_, base + 3);
}

/**
 * @brief 标记当前槽确实录制了视频上传时间戳。
 * @note 只有 UploadVideoFrame 返回 Uploaded 且合并上传实际录制时才由调用方通知；
 *       不能仅因查询池可读或槽位曾被初始化就认为本帧存在上传区间。
 */
void GpuTimestampPool::MarkUploadRecorded() {
    // 池有效时置位当前槽标记；禁用状态不修改数组。
    if (pool_ != VK_NULL_HANDLE) upload_recorded_[frame_slot_] = true;
}

/**
 * @brief 非阻塞读取旧帧槽，并在 render 结果就绪时发布性能数据。
 * @param device 用于读取查询结果的逻辑设备。
 * @note 当前实现固定查看当前槽之前两帧的位置。查询未完成时 vkGetQueryPoolResults
 *       返回 VK_NOT_READY，本次不等待、不发布对应区间，也不中止渲染。
 */
void GpuTimestampPool::Poll(VkDevice device) {
    // 禁用或创建失败时没有结果可读。
    if (pool_ == VK_NULL_HANDLE) return;
    // 读取两帧前的 slot，给 GPU 足够完成时间；NOT_READY 时跳过，绝不阻塞主线程。
    // 加 kFrames 后再减 2，保证无符号索引在回绕时不会下溢。
    const uint32_t poll_slot = (frame_slot_ + kFrames - 2) % kFrames;
    // 该槽从未录制 render begin：避免读取尚未使用的 query。
    if (!initialized_frame_[poll_slot]) return;
    // 被轮询槽的四个 query 起始编号。
    const uint32_t base = poll_slot * kQueriesPerFrame;

    // 读取同一区间相邻两个 query 的辅助函数；first 是相对 base 的偏移。
    // device/pool/base 按值捕获，调用期间不依赖当前帧槽的变化。
    auto read_pair = [device, pool = pool_, base](const uint32_t first,
                                                  // 参数续行：输出两个时间戳值。
                                                  std::array<std::uint64_t, 2> &values) {
        // 一次读取 begin/end 两项，64 位结果紧密排列；不使用 VK_QUERY_RESULT_WAIT_BIT。
        // 只有 VK_SUCCESS 视为两个结果均已写入，VK_NOT_READY 等返回值都不算成功。
        return vkGetQueryPoolResults(device, pool, base + first, 2, sizeof(values),
                                     // 参数续行：查询结果数量与宽度。
                                     values.data(), sizeof(std::uint64_t),
                                     // 参数续行：结果窗口数量与 64 位结果标志。
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    };

    // 把一对 tick 转为毫秒；结束小于开始时返回 -1.0，避免发布下溢形成的巨大正值。
    const auto to_ms = [this](const std::uint64_t begin, const std::uint64_t end) {
        // period_ 已在初始化时验证为正，这里只检查时间戳顺序并执行 ns -> ms 换算。
        return end >= begin ? static_cast<double>(end - begin) *
                                      // 换算 query 周期为毫秒的比例。
                                      static_cast<double>(period_) / 1'000'000.0
                            // 未启用时返回 -1 哨兵。
                            : -1.0;
    };
    // 上传 begin/end 结果，未读取时保持零初始化。
    std::array<std::uint64_t, 2> upload_values{};
    // 渲染 begin/end 结果，未读取时保持零初始化。
    std::array<std::uint64_t, 2> render_values{};

    // 只有该槽确实录制过上传，且两个上传 query 都读取成功，才处理上传耗时。
    if (upload_recorded_[poll_slot] && read_pair(0, upload_values)) {
        // 换算并缓存上传毫秒值；即使结束值异常也保留 -1.0 作为无效标记。
        upload_ms_[poll_slot] = to_ms(upload_values[0], upload_values[1]);
        // 标记该槽已有可与 render 结果一起发布的上传值。
        upload_result_ready_[poll_slot] = true;
        // 清除“本次上传尚待读取”标记，避免后续把同一次上传当作新上传重复读取。
        upload_recorded_[poll_slot] = false;
    }
    // render 区间是否完整就绪，决定本次是否调用性能统计。
    const bool render_ready = read_pair(2, render_values);

    // 没有上传的帧，upload 保持 -1；已提前读好的 upload 值与本帧 render 一起发布。
    // 仅在 render 两查询成功时发布，避免提交只有部分区间的样本。
    if (render_ready) {
        // 上传有效则使用缓存值，否则传 -1.0 表示本帧无可用上传耗时；render 同时换算。
        RoboGo::app::perf::RecordGpuTiming(
                // 参数续行：上传耗时（未就绪为 -1）。
                upload_result_ready_[poll_slot] ? upload_ms_[poll_slot] : -1.0,
                // 参数续行：渲染耗时换算（起止 tick）。
                to_ms(render_values[0], render_values[1]));
        // 发布后清除上传就绪标记，防止同一缓存值被重复统计。
        upload_result_ready_[poll_slot] = false;
    }
}

// 结束平台内部实现命名空间。
}  // namespace RoboGo::platform::detail
