// vulkan_texture_internal.hpp：纹理管理器实现体的私有声明。
// 只在 src/platform/vulkan_texture*.cpp 之间共享，不对外暴露。
//
// 所有权：所有 VkImage/VkBuffer/命令缓冲/围栏由 VulkanTextureManagerImpl 在 Initialize
// 之后创建，统一经 DestroyVulkanTexture / DestroyDynamicTextureSet / Shutdown 释放。
// device local image 与其 VkDeviceMemory 成对释放；host visible staging buffer 与其
// VkDeviceMemory 成对释放，常驻映射在 unmap 后不得继续访问。临时静态上传资源另由
// CreateVulkanImage 在返回前释放，不存入 LinuxVideoTexture 的 staging 字段。
//
// 线程约束：创建、上传提交与渲染提交都在渲染（主）线程；GPU 侧“上传→采样”的先后
// 由时间线信号量（timeline_supported_）协调，不可用时回退为 CPU 等待围栏。
// 上下游：app 层提交 VideoFrame/DecodedImage，渲染器通过 app::TextureView 采样纹理。
#pragma once

// 对应的公共外观声明、UploadResult、TextureSlot 与 TextureView。
#include "platform/vulkan_texture.hpp"
// std::array：编译期容量为 6 的纹理环存储。
#include <array>

// 平台实现细节命名空间。
namespace RoboGo::platform::detail {

// LinuxVideoTexture —— 单张 Vulkan 纹理及其可选的常驻动态上传资源。
// 生命周期：CreateVulkanImage（图像/视图/显存）→ CreateVideoDescriptorSet（ImGui 描述符）
// → 动态槽再调 CreatePersistentUploadResources（staging + 命令缓冲 + 围栏）；
// 释放统一走 DestroyVulkanTexture。
// 所有权：所有句柄由本结构独占，销毁前不得拷贝或共享给其它模块。
// 线程约束：只在渲染/主线程访问；跨提交的 GPU 依赖由 upload_value / last_render_value 表达。
struct LinuxVideoTexture {
    // device local 的 2D 图像；既是拷贝目标，也是片元着色器采样对象。
    VkImage image = VK_NULL_HANDLE;
    // 与 image 配套的 2D 颜色视图，用于 ImGui 描述符和采样。
    VkImageView view = VK_NULL_HANDLE;
    // image 绑定的设备本地显存；销毁 image 后才能释放。
    VkDeviceMemory memory = VK_NULL_HANDLE;
    // 由 ImGui_ImplVulkan_AddTexture 创建，销毁时需同步 RemoveTexture 归还描述符池。
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    // 动态槽常驻的 host visible 拷贝源缓冲；静态纹理创建完成后通常为空。
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    // staging_buffer 绑定的主机可见显存，与 image 的 memory 分开拥有。
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    // 创建时 map 一次并常驻的 CPU 写入地址；销毁时 unmap，禁止在空指针上 memcpy。
    void *staging_mapped = nullptr;
    // true 表示未找到 HOST_COHERENT 内存；每次 memcpy 后必须 flush 对应内存范围。
    bool staging_needs_flush = false;
    // 动态槽常驻主命令缓冲；每帧 reset、重录并复用，销毁时归还上传命令池。
    VkCommandBuffer upload_command = VK_NULL_HANDLE;
    // fence 回退路径使用的上传围栏；时间线模式下提交时传 VK_NULL_HANDLE。
    VkFence upload_fence = VK_NULL_HANDLE;
    // true 表示 fence 上传已提交但尚未等待；覆写 staging 或销毁前必须先等待。
    bool upload_pending = false;
    // 最近一次可用于采样的拷贝所在时间线值；0 表示从未上传。
    // 独立路径为上传 submit 发出的值；合并路径为所属主渲染 submit 的值。
    uint64_t upload_value = 0;
    // 最近一次采样/可能采样本槽的主渲染提交值；下一次独立上传据此在 GPU 侧等待旧读。
    uint64_t last_render_value = 0;
    // 图像与 staging 的像素宽度，单位像素；0 表示尚未成功创建。
    int width = 0;
    // 图像与 staging 的像素高度，单位像素；0 表示尚未成功创建。
    int height = 0;
    // true 表示本槽已有合法内容且处于可采样布局；未就绪槽位不应作为有效视频画面。
    bool ready = false;
};

// LinuxDynamicTextureSet —— UDP 视频纹理环。
// 轮换：上传写入 next_index，成功后把它提为 current_index 并前移 next_index。
// 3~6 槽的用途：渲染仍可能采样上一帧时，CPU/GPU 已能往下一个槽写新帧，减少等待。
// 生命周期：CreateDynamicTextureRing 按首帧分辨率一次性建满整组；分辨率变化时整组重建。
// 线程约束：索引只在渲染（主）线程推进，上传与渲染提交同线程，因此无需加锁。
struct LinuxDynamicTextureSet {
    // 编译期最大槽数，也是 std::array 的固定长度；实际 ring_size 可以更小。
    static constexpr std::size_t kMaxRingSize = 6;
    // 固定长度槽位数组；只有前 ring_size 项参与轮换，其余项保持空句柄。
    std::array<LinuxVideoTexture, kMaxRingSize> textures;
    // 实际使用槽数，由启动配置限制在 3~6；销毁时保留，供下次重建使用。
    std::size_t ring_size = 4;
    // current_index 供渲染采样；成功上传后指向刚写入的槽。
    std::size_t current_index = 0;
    // next_index 供下次上传写入；与 current 按环形策略错开，避免立即覆写当前显示槽。
    std::size_t next_index = 1;
    // 整组纹理当前宽度；与新帧不一致时触发分辨率重建，0 表示尚未建环。
    int width = 0;
    // 整组纹理当前高度；与新帧不一致时触发分辨率重建，0 表示尚未建环。
    int height = 0;
};

// VulkanTextureManagerImpl —— 纹理管理器的完整实现状态与算法声明。
// 方法按职责分在 vulkan_texture.cpp（公共/图像生命周期）、vulkan_texture_static.cpp、
// vulkan_texture_upload.cpp 与 vulkan_texture_video.cpp 中，避免单个编译单元继续膨胀。
// 生命周期：Initialize 创建（可选）时间线信号量；纹理槽位在首次上传时按需创建，
// Shutdown 统一释放动态纹理环、静态纹理与信号量。
struct VulkanTextureManagerImpl {
    // 物理设备由后端注入，只用于查询内存属性；本对象不拥有它。
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    // 逻辑设备由后端注入，所有 vkCreate 系列 / vkAllocate 系列调用均使用它；本对象不销毁它。
    VkDevice device_ = VK_NULL_HANDLE;
    // 图形/传输队列由后端注入；上传与主渲染使用同一队列，提交顺序和 semaphore 共同保证依赖。
    VkQueue queue_ = VK_NULL_HANDLE;
    // 上传命令池由后端注入并拥有；本对象只从中分配/释放纹理命令缓冲。
    VkCommandPool texture_upload_command_pool_ = VK_NULL_HANDLE;
    // 后端统一创建的采样器；当前 ImGui 描述符登记使用固定布局，该句柄保留用于纹理管理上下文。
    VkSampler video_texture_sampler_ = VK_NULL_HANDLE;
    // 可选 Vulkan 分配回调，由后端保证生命周期；空指针使用驱动默认分配。
    VkAllocationCallbacks *allocator_ = nullptr;
    // Initialize 写入并限制后的环容量；独立于当前环对象，Shutdown 后仍保留配置。
    std::size_t configured_ring_size_ = 4;
    // 合并路径中已 memcpy、等待主渲染命令录入的槽位；size_t(-1) 表示没有 pending。
    std::size_t pending_upload_index_ = static_cast<std::size_t>(-1);
    // pending 前的 current_index，CancelPendingUpload 据此恢复显示槽。
    std::size_t pending_previous_current_ = 0;
    // pending 前的 next_index，CancelPendingUpload 据此恢复下一写入槽。
    std::size_t pending_previous_next_ = 1;
    // pending 槽上传前的 ready，取消时恢复，避免把未执行拷贝当成有效内容。
    bool pending_previous_ready_ = false;
    // 是否启用合并上传；Initialize 中要求请求开启且时间线实际可用。
    bool merge_upload_enabled_ = false;
    // 实际 vkQueueSubmit 的动态上传次数；只在渲染线程递增，关闭时输出一次用于 A/B。
    std::uint64_t independent_upload_submits_ = 0;
    // 时间线信号量可用性：false 时上传同步全部退回 CPU 等待围栏（见 vulkan_texture_video.cpp）。
    bool timeline_supported_ = false;
    // 全局唯一的上传/渲染时间线信号量，被所有纹理槽共享；
    // video_timeline_value_ 单调自增分配，值 0 保留给“无提交”，永不作为有效等待目标。
    VkSemaphore video_timeline_ = VK_NULL_HANDLE;
    // 最近分配的时间线值；下一次 AllocateTimelineValue 先自增再返回。
    uint64_t video_timeline_value_ = 0;
    // UDP 视频纹理环；分辨率变化时整组销毁重建（不在每帧热路径上）。
    LinuxDynamicTextureSet udp_video_textures_;
    // 小地图底图静态纹理；启动或更新时上传，之后通常只读。
    LinuxVideoTexture mini_map_texture_;
    // 小地图地形叠加静态纹理，带 alpha；与底图分别拥有图像和描述符。
    LinuxVideoTexture mini_map_terrain_texture_;

    // 记录 Vulkan 错误：VK_SUCCESS 直接返回，其余错误写日志，负值错误中止进程。
    /** @brief 检查纹理模块的 Vulkan 返回值。 */
    static void CheckVkResult(VkResult err);
    // 在 type_filter 允许的内存类型中，查找完整包含 properties 的第一个索引；
    // 找不到返回 uint32_t(-1)，调用方必须处理，不能直接用于 memoryTypeIndex。
    /** @brief 查找同时满足资源掩码和属性要求的内存类型。 */
    [[nodiscard]] uint32_t FindMemoryType(uint32_t type_filter,
                                          // 参数续行：所需内存属性掩码。
                                          VkMemoryPropertyFlags properties) const;
    // 分配下一个单调时间线值；调用方必须保证每次提交与值一一对应。
    /** @brief 分配下一个视频时间线值。 */
    [[nodiscard]] uint64_t AllocateTimelineValue();
    // 在 CPU 侧等待 value，timeout_ns 可传有限值或 UINT64_MAX；
    // 未启用时间线、value=0 或句柄为空时直接返回 VK_SUCCESS。
    /** @brief 按指定超时等待视频时间线值。 */
    [[nodiscard]] VkResult WaitTimelineValue(uint64_t value, std::uint64_t timeout_ns) const;

    // 从 RGBA 数据创建图像、设备内存、视图及临时 staging，并同步完成首次上传；
    // 成功后 texture.width/height 被写入。失败路径回收本次已创建的全部资源。
    /** @brief 创建并同步上传一张 RGBA 纹理。 */
    [[nodiscard]] bool CreateVulkanImage(const uint8_t *data, int width, int height,
                                         // 参数续行：目标视频纹理。
                                         LinuxVideoTexture &texture);
    // 等待最近 GPU 工作后，释放描述符、命令、fence、staging、image/view/memory，
    // 并把结构复位为可重新创建的空状态。
    /** @brief 等待 GPU 工作后销毁并复位一张纹理的全部资源。 */
    void DestroyVulkanTexture(LinuxVideoTexture &texture);
    // 为 texture.view 登记 ImGui 描述符，固定使用 SHADER_READ_ONLY_OPTIMAL 布局。
    /** @brief 为纹理图像登记 ImGui 描述符。 */
    void CreateVideoDescriptorSet(LinuxVideoTexture &texture);
    // 把描述符句柄和宽高包装成 app::TextureView；空描述符产生不可用视图。
    /** @brief 把纹理句柄和尺寸包装为应用层视图。 */
    [[nodiscard]] static app::TextureView BuildTextureView(const LinuxVideoTexture &texture);

    // 替换并上传一张静态纹理；已有图像时先 DestroyVulkanTexture。
    /** @brief 替换并上传一张静态纹理。 */
    [[nodiscard]] bool UploadStaticTexture(LinuxVideoTexture &texture, const uint8_t *data,
                                           // 参数续行：纹理宽高。
                                           int width, int height);
    // 按 app 槽位分发静态图像；非小地图槽返回 false。
    /** @brief 按应用槽位分发静态图像上传。 */
    [[nodiscard]] bool UploadStaticImage(app::TextureSlot slot,
                                         // 参数续行：已解码图像资源。
                                         const resource::DecodedImage &image);

    // 为动态槽创建常驻 staging buffer/memory、映射指针、主命令缓冲和 fence；
    // 任一步失败由内部调用 DestroyVulkanTexture 清理，成功后可每帧复用。
    /** @brief 创建动态槽常驻 staging、命令缓冲和围栏。 */
    [[nodiscard]] bool CreatePersistentUploadResources(LinuxVideoTexture &texture, int width,
                                                       // 参数续行：纹理宽高。
                                                       int height);
    // 按 frame 尺寸创建 texture_set 前 ring_size 个槽，并用首帧初始化每张图像；
    // 任一槽失败销毁整组并返回 false。
    /** @brief 按首帧尺寸创建完整视频纹理环。 */
    [[nodiscard]] bool CreateDynamicTextureRing(LinuxDynamicTextureSet &texture_set,
                                                // 参数续行：视频帧。
                                                const app::VideoFrame &frame);
    // 校验帧、等待旧上传、写 staging、flush，并选择独立提交或 pending 合并路径；
    // result 明确区分 Uploaded/Skipped/Failed，返回 bool 仅表示是否 Uploaded。
    /** @brief 校验、复制并提交一帧动态视频或建立 pending 合并上传。 */
    [[nodiscard]] bool UploadDynamicTexture(LinuxDynamicTextureSet &texture_set,
                                            // 参数续行：视频帧。
                                            const app::VideoFrame &frame,
                                            // 参数续行：等待超时。
                                            std::uint64_t wait_timeout_ns,
                                            // 参数续行：上传结果输出。
                                            VulkanTextureManager::UploadResult &result,
                                            // 参数续行：时间戳查询池。
                                            VkQueryPool timestamp_pool,
                                            // 参数续行：起始查询索引。
                                            std::uint32_t timestamp_first_query);
    // 向已开始录制的 command_buffer 写入上传时间戳、旧布局→TRANSFER_DST 屏障、
    // buffer-to-image 拷贝和 TRANSFER_DST→SHADER_READ_ONLY 屏障；不结束命令缓冲、不提交。
    /** @brief 录制上传时间戳、布局屏障和图像拷贝命令。 */
    void RecordUploadCopyCommands(LinuxVideoTexture &texture, VkCommandBuffer command_buffer,
                                  // 参数续行：时间戳查询池。
                                  VkQueryPool timestamp_pool,
                                  // 参数续行：起始查询索引。
                                  std::uint32_t timestamp_first_query);
    // 若 pending 索引有效，把对应拷贝命令录入主渲染命令缓冲；成功返回 true。
    /** @brief 把 pending 视频拷贝录入主命令缓冲。 */
    [[nodiscard]] bool RecordPendingUpload(VkCommandBuffer command_buffer,
                                           // 参数续行：时间戳查询池。
                                           VkQueryPool timestamp_pool,
                                           // 参数续行：起始查询索引。
                                           std::uint32_t timestamp_first_query);
    // 返回 pending_upload_index_ 是否落在当前环实际槽数内。
    /** @brief 判断是否存在待主渲染提交的上传。 */
    [[nodiscard]] bool HasPendingUpload() const;
    // 返回 pending 槽的 last_render_value；无 pending 返回 0。
    /** @brief 取得 pending 槽的旧渲染时间线值。 */
    [[nodiscard]] std::uint64_t PendingUploadRenderValue() const;
    // 主渲染成功提交后，以同一 render_value 标记 pending 槽 upload_value 并清除 pending。
    /** @brief 主提交成功后确认 pending 上传。 */
    void CompletePendingUpload(std::uint64_t render_value);
    // 取消尚未提交的 pending，恢复旧环索引与 ready；无论是否存在 pending 都清空索引。
    /** @brief 取消未提交的 pending 并恢复环状态。 */
    void CancelPendingUpload();
    // 取消 pending 后遍历固定数组销毁全部槽，并复位尺寸与索引；保留 ring_size 配置。
    /** @brief 销毁视频环全部槽并复位尺寸和索引。 */
    void DestroyDynamicTextureSet(LinuxDynamicTextureSet &texture_set);
    // 动态视频入口：把上传结果原样交给公共 API，忽略“非 Uploaded”的 bool 返回值。
    /** @brief 实现视频帧上传并保留三态结果。 */
    [[nodiscard]] VulkanTextureManager::UploadResult UploadVideoFrame(
            // 参数续行：视频帧。
            const app::VideoFrame &frame, std::uint64_t wait_timeout_ns,
            // 参数续行：时间戳查询池与起始索引。
            VkQueryPool timestamp_pool, std::uint32_t timestamp_first_query);
    // 当前显示槽的上传时间线值；未建环返回 0，渲染提交据此等待独立拷贝完成。
    /** @brief 查询当前显示槽的上传时间线值。 */
    [[nodiscard]] uint64_t CurrentVideoUploadValue() const;
    // 主渲染提交成功后，把 value 写到当前显示槽；未建环直接忽略。
    /** @brief 记录当前显示槽的主渲染时间线值。 */
    void RecordVideoRenderValue(uint64_t value);

    // 按槽位取出可直接交给 ImGui 的纹理视图；槽位无有效纹理时返回空视图。
    /** @brief 按槽位构造当前纹理视图。 */
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;
    // 生命周期入口：配置环/合并策略并按请求创建时间线信号量。
    /** @brief 配置环和合并策略并初始化时间线。 */
    void Initialize(bool timeline_supported, std::size_t ring_size = 4,
                    // 参数续行：是否合并上传与渲染提交。
                    bool merge_upload_render = false);
    // 释放全部动态/静态纹理，再销毁时间线信号量；保留注入设备句柄。
    /** @brief 释放动态纹理、静态纹理和时间线资源。 */
    void Shutdown();
};

// 结束平台 detail 命名空间。
}  // namespace RoboGo::platform::detail
