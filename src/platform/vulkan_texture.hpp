// vulkan_texture.hpp：Vulkan 纹理管理器的对外私有接口。
//
// 职责：管理静态纹理（小地图底图、地形叠层）与 UDP 视频动态纹理环的创建、上传、
// 轮换、查询和销毁；PlatformBackend 仍负责窗口、交换链、帧命令与主渲染提交。
//
// 线程模型：除 GetTextureView 等 const 查询外，上传、索引推进、时间线值分配和
// pending 状态转换均由渲染（主）线程串行调用；实现内部不加锁。
// GPU 同步不变量：独立上传用时间线值或 fence 保护 staging 覆写；渲染等待当前槽的
// upload_value，上传等待该槽 last_render_value。合并上传不单独提交，pending 必须在
// 主渲染成功提交后 Complete，或在命令未提交时 Cancel 回滚。
//
// 调用边界：注入的 physical/device/queue/command pool/sampler/allocator 与 ImGui
// 生命周期由 PlatformBackend 保证；本管理器只创建和销毁纹理从属资源，不拥有这些基础设施。
#pragma once

// 预编译头：公共标准库、ImGui 基础类型等；必须保持在项目显式 include 之前。
#include <pch.hpp>
// app 层纹理槽、TextureView 与视频帧类型。
#include "app/application_types.hpp"
// resource::DecodedImage：启动时解码后的静态 RGBA 图像。
#include "resource/resources.hpp"
// std::unique_ptr：PIMPL 实现体的独占所有权。
#include <memory>
// Vulkan 句柄、类型与常量。
#include <vulkan/vulkan.h>

// 平台实现细节命名空间：不向 app 层暴露具体后端实现。
namespace RoboGo::platform::detail {

// 纹理管理器实现体；完整字段与内部方法声明在 vulkan_texture_internal.hpp。
struct VulkanTextureManagerImpl;

// VulkanTextureManager —— 纹理资源管理的外观类。
// 使用 PIMPL 隐藏 Vulkan 资源结构，并把静态/动态实现拆分到多个 .cpp 编译单元。
// 每个实例独占一个 impl_；拷贝被删除，避免重复释放同一组 Vulkan 句柄。
class VulkanTextureManager {
// 公共接口：构造、初始化、销毁与纹理槽查询。
public:
    // 构造管理器并保存后端注入的设备与队列上下文。
    // physical_device 用于查询内存类型；device/queue 用于创建资源和提交上传；
    // upload_command_pool 必须支持传输/图形队列命令分配；sampler 由后端统一创建。
    // allocator 可为 nullptr；其生命周期必须覆盖本管理器的全部 Vulkan 资源。
    /** @brief 构造纹理管理器并保存后端注入的设备上下文。 */
    VulkanTextureManager(VkPhysicalDevice physical_device,
                         // 构造参数续行：逻辑设备。
                         VkDevice device,
                         // 构造参数续行：上传队列。
                         VkQueue queue,
                         // 构造参数续行：上传命令缓冲池。
                         VkCommandPool upload_command_pool,
                         // 构造参数续行：纹理采样器。
                         VkSampler sampler,
                         // 构造参数续行：分配回调。
                         VkAllocationCallbacks *allocator);
    // 析构并销毁 impl_；调用方应先显式 Shutdown，确保设备空闲且 ImGui 描述符仍可注销。
    /** @brief 销毁纹理管理器实现；调用前应先 Shutdown。 */
    ~VulkanTextureManager();

    // 禁止拷贝：管理器拥有图像、显存、命令缓冲和描述符等独占资源。
    /** @brief 删除拷贝构造，避免重复销毁纹理资源。 */
    VulkanTextureManager(const VulkanTextureManager &) = delete;
    // 禁止拷贝赋值：理由同拷贝构造，防止两个实例重复销毁相同句柄。
    /** @brief 删除拷贝赋值，避免两个对象共享同一组独占资源。 */
    VulkanTextureManager &operator=(const VulkanTextureManager &) = delete;

    // 单次视频上传的三态结果；调用方必须区分正常背压与真实错误。
    enum class UploadResult {
        // 像素已复制且拷贝已独立提交，或已并入 pending 主渲染命令；环索引已推进。
        Uploaded,
        // 等待该槽旧上传完成超时；未 memcpy、未提交、未推进环，继续显示旧帧。
        Skipped,
        // 参数非法、资源创建/提交失败等真实错误；不得把该帧计为已上屏。
        Failed,
    };

    // 初始化时间线同步与环配置；ring_size 会在实现内限制到 3~6。
    // timeline_supported 是设备能力与后端开关的结果；创建时间线失败会自动回退 fence。
    // merge_upload_render 仅在时间线可用时生效，启用后视频拷贝并入主渲染提交。
    /** @brief 配置环容量、合并策略并创建可选时间线信号量。 */
    void Initialize(bool timeline_supported, std::size_t ring_size = 4,
                    // 参数续行：是否合并上传与渲染提交。
                    bool merge_upload_render = false);

    // 销毁动态环、两张静态纹理和时间线信号量；必须在 VkDevice 销毁前调用。
    // 对尚未提交的 pending 上传先取消，再等待并释放各槽资源；可重复调用。
    /** @brief 销毁全部纹理与时间线资源，可重复调用。 */
    void Shutdown();

    // 上传一帧 UDP 视频，只接受 UdpVideo 槽对应的内部调用路径。
    // frame 为紧密排列 RGBA8，尺寸由 frame.width/height 给出。
    // wait_timeout_ns 仅限制时间线模式下覆写旧 staging 前的 CPU 等待；
    // fence 回退路径为保证本帧可采样仍无限等待。timestamp_pool 非空时写入上传起止时间戳，
    // timestamp_first_query 指定两个连续 query 的首项。返回值见 UploadResult。
    /** @brief 上传一帧视频到 UDP 动态纹理环。 */
    [[nodiscard]] UploadResult UploadVideoFrame(const app::VideoFrame &frame,
                                                // 参数续行：等待超时（纳秒）。
                                                std::uint64_t wait_timeout_ns = 1'000'000,
                                                // 参数续行：GPU 时间戳查询池。
                                                VkQueryPool timestamp_pool = VK_NULL_HANDLE,
                                                // 参数续行：起始查询索引。
                                                std::uint32_t timestamp_first_query = 0);

    // 上传启动时解码的静态图像；仅 MiniMap / MiniMapTerrain 有效。
    // 同槽重复上传会先销毁旧纹理，再创建新图像和 ImGui 描述符；成功返回 true。
    /** @brief 上传一张已解码的静态图像。 */
    [[nodiscard]] bool UploadStaticImage(app::TextureSlot slot,
                                        // 参数续行：已解码图像。
                                        const resource::DecodedImage &image);

    // 取得槽位当前应采样的纹理快照；动态槽取 current_index，未创建时描述符为空。
    // 返回值包含 ImGui 纹理引用与像素宽高，不改变环索引或 GPU 同步状态。
    /** @brief 取得指定槽当前显示的纹理视图。 */
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;

    // 返回实际是否启用了时间线信号量；请求成功创建后才为 true。
    /** @brief 查询时间线同步是否实际可用。 */
    [[nodiscard]] bool timeline_supported() const;
    // 返回共享时间线句柄；未启用或创建失败时为 VK_NULL_HANDLE。
    /** @brief 返回共享时间线信号量句柄。 */
    [[nodiscard]] VkSemaphore timeline_semaphore() const;
    // 分配一个新的单调递增时间线值；从 1 开始，0 保留为“无需等待/无提交”。
    /** @brief 分配下一个单调递增的时间线提交值。 */
    [[nodiscard]] uint64_t AllocateTimelineValue();
    // CPU 无限等待指定时间线值；未启用时间线或 value=0 时直接成功。
    /** @brief CPU 无限等待指定时间线值。 */
    [[nodiscard]] bool WaitTimelineValue(uint64_t value) const;
    // 当前显示槽最近一次拷贝完成值；主渲染在片元采样前等待它，合并路径除外。
    /** @brief 返回当前视频槽上传完成对应的时间线值。 */
    [[nodiscard]] uint64_t CurrentVideoUploadValue() const;
    // 主渲染成功提交后记录其渲染时间线值到当前显示槽，供下一次同槽上传等待旧读取。
    /** @brief 记录当前视频槽最近一次主渲染时间线值。 */
    void RecordVideoRenderValue(uint64_t value);

    // 是否存在“staging 已更新、环已推进，但拷贝尚未录入/提交”的合并上传。
    /** @brief 查询是否存在等待主渲染提交的合并上传。 */
    [[nodiscard]] bool HasPendingUpload() const;
    // 取 pending 槽的 last_render_value；主提交在 TRANSFER 阶段等待该值，避免覆盖旧读。
    // 无 pending 时返回 0，调用方不应添加对应等待。
    /** @brief 返回 pending 槽上一次渲染的时间线值。 */
    [[nodiscard]] std::uint64_t PendingUploadRenderValue() const;
    // 把 pending 槽的布局迁移、拷贝和时间戳命令录入主渲染 command_buffer。
    // 成功返回 true；没有 pending 或索引无效时返回 false 且不录命令。
    /** @brief 把 pending 上传命令录入主渲染命令缓冲。 */
    [[nodiscard]] bool RecordPendingUpload(VkCommandBuffer command_buffer,
                                           // 参数续行：GPU 时间戳查询池。
                                           VkQueryPool timestamp_pool,
                                           // 参数续行：起始查询索引。
                                           std::uint32_t timestamp_first_query);
    // 主渲染提交成功后收尾：render_value 同时代表同批拷贝完成值与渲染完成值，
    // 写入 pending 槽 upload_value，并清除 pending 状态。
    /** @brief 主渲染提交成功后确认并清理 pending 上传。 */
    void CompletePendingUpload(std::uint64_t render_value);
    // 主渲染命令未录制/未提交（例如获取交换链图像失败）时撤销 pending：
    // 恢复上传前 current/next/ready，丢弃未执行拷贝，继续显示上一张已提交纹理。
    /** @brief 主渲染未提交时撤销 pending 并恢复环状态。 */
    void CancelPendingUpload();

    // 实际独立 vkQueueSubmit 的视频上传次数；合并上传不增加。
    // 仅用于实验路径 A/B 性能统计，渲染线程维护，关闭时可读取一次。
    /** @brief 返回独立视频上传提交次数。 */
    [[nodiscard]] std::uint64_t independent_upload_submits() const;

// 内部实现细节。
private:
    // PIMPL 独占指针；构造时创建，随管理器析构销毁。
    std::unique_ptr<VulkanTextureManagerImpl> impl_;
};

// 结束平台 detail 命名空间。
}  // namespace RoboGo::platform::detail
