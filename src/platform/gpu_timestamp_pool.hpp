// gpu_timestamp_pool.hpp：Vulkan timestamp query 池的创建、录制与延迟读取。
//
// 每个帧槽包含 upload/render 两个区间，共四个 query。查询命令写入后不会立即读取，
// 而是在后续帧非阻塞轮询旧槽，避免 vkGetQueryPoolResults 等待 GPU 造成主线程停顿。
#pragma once

// 固定宽度整数：槽号、query 编号和时间戳值。
#include <cstdint>
// Vulkan 类型：设备、命令缓冲、查询池与分配回调。
#include <vulkan/vulkan.h>

// platform::detail：纹理上传和后端共用的内部实现细节。
namespace RoboGo::platform::detail {

// 所有方法只在渲染主线程调用；device 由 Impl 持有。
// 对象本身不保存 VkDevice，Initialize/Poll/Destroy 由调用方传入同一设备。
class GpuTimestampPool {
// 公共接口。
public:
    // 默认构造为空池；必须 Initialize 成功后才会录制和读取查询。
    /** @brief 构造空的时间戳查询池。 */
    GpuTimestampPool() = default;
    // 默认析构不销毁 Vulkan 资源：调用方必须先调用 Destroy，且保证设备仍有效。
    /** @brief 默认析构；调用方必须先显式 Destroy。 */
    ~GpuTimestampPool() = default;

    /**
     * @brief 按物理设备能力创建四帧循环查询池。
     * @param device 用于创建查询池的逻辑设备。
     * @param physical_device 用于读取 timestampPeriod。
     * @param allocator 可选的 Vulkan 分配回调。
     * @param enabled 用户是否启用 GPU 计时；false 时不创建任何资源。
     * @return true=池已创建且周期有效；false=禁用、周期无效或创建失败。
     */
    bool Initialize(VkDevice device, VkPhysicalDevice physical_device,
                    // 参数续行：分配回调与启用标记。
                    const VkAllocationCallbacks *allocator, bool enabled);

    /**
     * @brief 销毁查询池并清空句柄。
     * @param device 创建池时使用的逻辑设备；调用前应确保 GPU 已完成查询使用。
     * @param allocator 创建池时使用的同一分配回调。
     * @note 可在空池上重复调用；不重置所有帧状态，对象销毁前不应重新 Initialize 复用。
     */
    void Destroy(VkDevice device, const VkAllocationCallbacks *allocator);

    // 池句柄非空即表示计时可用；初始化失败或被禁用时返回 false。
    /** @brief 查询查询池是否创建成功且可录制。 */
    [[nodiscard]] bool enabled() const { return pool_ != VK_NULL_HANDLE; }
    // 供纹理上传模块写入 query；禁用时为 VK_NULL_HANDLE。
    /** @brief 返回上传录制使用的 Vulkan 查询池句柄。 */
    [[nodiscard]] VkQueryPool pool_handle() const { return pool_; }
    // 当前录制帧槽；后端在 Present 与 Poll 之后推进。
    /** @brief 返回当前录制帧槽编号。 */
    [[nodiscard]] std::uint32_t frame_slot() const { return frame_slot_; }
    // 上传管理器只需要当前 slot 的首 query；render 固定使用 +2/+3。
    // 返回当前槽 upload begin 的编号，end 固定为其 +1。
    /** @brief 返回当前槽上传区间的起始 query 编号。 */
    [[nodiscard]] std::uint32_t upload_first_query() const {
        // 返回当前帧槽 upload 区间的起始 query；end 由调用方使用相邻的下一个编号。
        return frame_slot_ * kQueriesPerFrame;
    }
    // 返回 ns/tick 周期，供需要自行换算的纹理模块使用。
    /** @brief 返回设备时间戳周期，单位 ns/tick。 */
    [[nodiscard]] float timestamp_period() const { return period_; }

    /**
     * @brief 推进到下一个四帧循环槽，并清除新槽的上传结果状态。
     * @note 必须在 Poll 之后调用；下一帧上传可能先于 BeginRender 发生，所以在这里清理旧上传标记。
     */
    void AdvanceFrame() {
        // 四帧环形推进，索引始终位于 [0, kFrames)。
        frame_slot_ = (frame_slot_ + 1) % kFrames;
        // 下一次视频上传发生在下一帧 BeginRender 之前，因此必须在推进时清理旧槽状态。
        // 清除“本槽确实录制了上传查询”的标记，防止把旧上传当成新上传发布。
        upload_recorded_[frame_slot_] = false;
        // 清除“上传值已提前读出、等待与 render 一起发布”的缓存标记。
        upload_result_ready_[frame_slot_] = false;
    }

    // 每帧命令开始时 reset 四个 query，并写入 render begin；render end 在结束渲染通道后写入。
    // 实际上这里只 reset/write render 的 +2/+3，upload 的两个 query 由上传录制路径自行 reset。
    /** @brief 录制当前槽 render 区间的起点时间戳。 */
    void BeginRender(VkCommandBuffer command_buffer);
    // 在渲染通道结束后写入当前槽 render end；池为空时直接返回。
    /** @brief 录制当前槽 render 区间的终点时间戳。 */
    void EndRender(VkCommandBuffer command_buffer);

    // 纹理层实际录制了本帧上传 query 后调用；query 0/1 的写入仍由录制函数完成。
    // 仅设置当前槽的“上传已录制”标记，不表示 GPU 已执行完成或结果可读。
    /** @brief 标记当前槽确实录制了上传区间，供后续读取判断。 */
    void MarkUploadRecorded();

    // 非阻塞读取两帧前 slot 的结果并推进 slot；无有效数据时不更新 perf。
    // 上传值可能先就绪并缓存，等同一槽 render 值也成功读取后一起报告。
    /** @brief 非阻塞轮询旧帧槽的上传与渲染查询结果。 */
    void Poll(VkDevice device);

// 以下字段仅供类内部状态管理，公共接口不暴露查询池或帧槽存储。
private:
    // 环形槽数量：读取两帧前的槽，给 GPU 留出执行时间。
    static constexpr std::uint32_t kFrames = 4;
    // 每槽固定四个 query：upload begin/end 与 render begin/end。
    static constexpr std::uint32_t kQueriesPerFrame = 4;
    // Vulkan 查询池；空句柄表示禁用或创建失败。
    VkQueryPool pool_ = VK_NULL_HANDLE;
    // 物理设备时间戳周期，单位 ns/tick；仅在池创建成功后有效。
    float period_ = 0.0f;
    // 当前录制槽，范围由 AdvanceFrame 维持。
    std::uint32_t frame_slot_ = 0;
    // 各槽是否至少录制过 render begin；未初始化的槽不能读取或发布。
    bool initialized_frame_[kFrames]{};
    // 上传命令可能隔帧才有；不能仅凭 query 内存可读取就发布 upload ms。
    bool upload_recorded_[kFrames]{};
    // upload 可能先于 render 两 query 就绪，读到后缓存到同槽下一轮发布。
    bool upload_result_ready_[kFrames]{};
    // 与 upload_result_ready_ 配套缓存的上传耗时（毫秒）。
    double upload_ms_[kFrames]{};
};

// 结束内部实现命名空间。
}  // namespace RoboGo::platform::detail
