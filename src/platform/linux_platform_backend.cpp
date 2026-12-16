// linux_platform_backend.cpp：平台后端的对外入口（构造/析构与 PlatformBackend 转发）。
//
// Vulkan 初始化、设备与交换链、每帧渲染分别位于 linux_platform_backend_init.cpp /
// _vulkan*.cpp / _frame.cpp；共享的 Impl 声明在 linux_platform_backend_internal.hpp。
// 本文件只做参数转发、上传结果映射和空实现保护，不改变纹理模块的同步语义。
#include "linux_platform_backend_internal.hpp"

// 平台层命名空间：公共 PlatformBackend 与内部 Impl 都位于此。
namespace RoboGo::platform {

    /**
     * @brief 返回本后端的平台标识名称。
     * @note 思路：直接返回编译期字面量 "RoboGo-linux"，用于日志/调试区分当前运行平台。
     * @return C 字符串形式的应用名（静态存储，生命周期安全）。
     */
    [[nodiscard]] const char *PlatformBackend::Impl::application_name() const {
        // 返回 Linux 平台标识字符串，供日志与调试区分运行平台
        return "RoboGo-linux";
    }

    /**
     * @brief 处理 GLFW 事件并返回是否继续运行。
     * @note 思路：轮询 GLFW 事件，若窗口被请求关闭则返回 false。
     */
    [[nodiscard]] bool PlatformBackend::Impl::ProcessEvents() {
        // 处理所有待处理窗口事件
        glfwPollEvents();
        // 窗口未请求关闭则继续主循环
        return !glfwWindowShouldClose(window_);
    }

    /**
     * @brief 从视频帧上传纹理（按纹理槽分流到动态或静态纹理）。
     * @param slot 目标纹理槽；frame —— 视频帧像素数据（RGBA 缓冲 + 宽高）。
     * @param wait_timeout_ms 等待动态纹理环可用槽的超时，单位毫秒；负值按 0 处理。
     * @note 思路：UDP/自定义视频走动态纹理环；本重载拒绝非 UdpVideo 槽。
     * @return Uploaded=已录制上传，Skipped=槽忙/超时跳过，Failed=槽位非法或上传失败。
     */
    [[nodiscard]] PlatformBackend::VideoUploadResult PlatformBackend::Impl::UploadTexture(
            // 视频帧重载只接受应用层约定的 UDP 视频纹理槽。
            const RoboGo::app::TextureSlot slot, const RoboGo::app::VideoFrame &frame,
            // frame 提供紧密排列的 RGBA 像素及尺寸，wait_timeout_ms 限制等待槽位的时间。
            const double wait_timeout_ms) {
        // 视频帧重载只服务 UDP 视频槽；纹理管理器未创建时也无法上传。
        if (slot != RoboGo::app::TextureSlot::UdpVideo || textures_ == nullptr) {
            // 返回失败而不是 Skipped，调用方据此区分不支持/未初始化与临时槽忙。
            return PlatformBackend::VideoUploadResult::Failed;
        }
        // 毫秒转纳秒；std::max 先把负超时钳为 0，再转换为无符号等待时长。
        const auto timeout_ns = static_cast<std::uint64_t>(
                // 将钳制后的毫秒等待时间乘以 1,000,000，得到纹理接口使用的纳秒值。
                std::max(0.0, wait_timeout_ms) * 1'000'000.0);
        // 转发给纹理管理器；启用 GPU 计时时传入当前槽 query 池和上传起始编号。
        // 禁用时池传 VK_NULL_HANDLE、编号传 0，纹理层不得写 timestamp。
        const auto result = textures_->UploadVideoFrame(
                // 启用 GPU 计时时传递有效查询池，否则传空句柄，禁止纹理层写时间戳。
                frame, timeout_ns, gpu_timestamps_.enabled() ? gpu_timestamps_.pool_handle()
                                                             // 查询池与起始编号由同一个 enabled 条件选择，避免只传其中一项。
                                                             : VK_NULL_HANDLE,
                // 当前帧槽的上传 query 固定从槽内第 0 项开始，end 使用相邻的第 1 项。
                gpu_timestamps_.enabled() ? gpu_timestamps_.upload_first_query() : 0);
        // 给内部上传结果定义短别名，避免下方重复书写完整类型。
        using DetailResult = RoboGo::platform::detail::VulkanTextureManager::UploadResult;
        // 只有内部返回 Uploaded 才表示本次上传真正录制了命令。
        if (result == DetailResult::Uploaded) {
            // 只有成功上传（而非超时跳过）才允许读取本槽 upload query。
            // 合并上传若仅留下 pending，这里仍标记当前帧槽，实际录制时使用同一槽编号。
            if (gpu_timestamps_.enabled()) gpu_timestamps_.MarkUploadRecorded();
            // 映射为公共成功状态。
            return VideoUploadResult::Uploaded;
        }
        // 槽忙或等待超时是可恢复跳过，保留当前显示纹理。
        if (result == DetailResult::Skipped) return VideoUploadResult::Skipped;
        // 其余内部结果均视为失败，避免把未知失败误报为跳过。
        return VideoUploadResult::Failed;
    }

    /**
     * @brief 从解码后的图像上传纹理（仅小地图槽支持该重载）。
     * @param slot 目标纹理槽（仅 MiniMap / MiniMapTerrain）；image —— 已解码图像像素数据。
     * @note 思路：静态纹理上传已收敛到 VulkanTextureManager，本后端只做槽位合法性转发。
     * @return true 上传成功，false 纹理管理器不存在、槽位不支持或上传失败。
     */
    [[nodiscard]] bool PlatformBackend::Impl::UploadTexture(const RoboGo::app::TextureSlot slot, const RoboGo::resource::DecodedImage &image) {
        // 短路保护空管理器；具体槽位、尺寸和上传结果由纹理管理器返回。
        return textures_ && textures_->UploadStaticImage(slot, image);
    }  // 结束 UploadTexture（解码图像重载）

    /**
     * @brief 获取指定纹理槽当前应显示的纹理视图。
     * @param slot 目标纹理槽。
     * @note 思路：纹理状态由 VulkanTextureManager 维护，本后端只转发查询。
     * @return TextureView（描述符集句柄 + 尺寸）；若无有效纹理返回空视图。
     */
    [[nodiscard]] RoboGo::app::TextureView PlatformBackend::Impl::GetTextureView(const RoboGo::app::TextureSlot slot) const {
        // 管理器存在时查询实际视图，否则返回值初始化的空 TextureView。
        return textures_ ? textures_->GetTextureView(slot) : RoboGo::app::TextureView{};
    }

// 构造公共后端并创建内部实现；此时尚未调用 GLFW/Vulkan 初始化。
/** @brief 构造公共后端并创建内部 Impl。 */
PlatformBackend::PlatformBackend() : impl_(std::make_unique<Impl>()) {}

// 默认析构必须在 Impl 完整可见的本翻译单元生成；不自动替代显式 Shutdown。
/** @brief 在 Impl 完整可见的翻译单元中销毁后端实现。 */
PlatformBackend::~PlatformBackend() = default;

// 公共名称查询转发给 Impl。
/** @brief 转发平台名称查询。 */
const char *PlatformBackend::application_name() const {
    // 返回静态平台名称。
    return impl_->application_name();
}

// 公共初始化入口转发性能设置。
/** @brief 转发后端初始化。 */
bool PlatformBackend::Initialize(const app::PerformanceSettings &performance) {
    // 返回 GLFW 窗口等早期初始化是否成功。
    return impl_->Initialize(performance);
}

// 公共关闭入口转发；Impl 内部负责幂等检查和资源销毁顺序。
/** @brief 转发资源释放。 */
void PlatformBackend::Shutdown() {
    // 释放窗口、设备、纹理和 ImGui 资源。
    impl_->Shutdown();
}

// 公共事件处理入口转发。
/** @brief 转发窗口事件处理。 */
bool PlatformBackend::ProcessEvents() {
    // false 表示窗口已请求关闭。
    return impl_->ProcessEvents();
}

// 公共帧开始入口转发。
/** @brief 转发帧开始和交换链重建逻辑。 */
bool PlatformBackend::BeginFrame() {
    // false 表示最小化等情况下应跳过本帧。
    return impl_->BeginFrame();
}

// 公共渲染入口转发 ImGui 绘制数据。
/** @brief 转发渲染、提交和呈现。 */
void PlatformBackend::RenderFrame(ImDrawData *draw_data) {
    // 完成命令录制、队列提交、呈现和 GPU 计时轮询。
    impl_->RenderFrame(draw_data);
}

// 公共输入捕获开关转发。
/** @brief 转发鼠标捕获开关。 */
void PlatformBackend::SetGameInputCapture(const bool enabled) {
    // 请求启用或恢复普通鼠标模式。
    impl_->SetGameInputCapture(enabled);
}

// 公共视频上传入口转发，并保留调用方的超时设置。
/** @brief 转发视频帧上传及等待超时。 */
PlatformBackend::VideoUploadResult PlatformBackend::UploadTexture(
        // 视频帧公共接口保留调用方给出的槽位、像素帧与等待超时。
        const app::TextureSlot slot, const app::VideoFrame &frame,
        // 应用层通常以默认 1 毫秒等待，避免视频解码线程长时间阻塞在纹理环背压上。
        const double wait_timeout_ms) {
    // 返回成功、跳过或失败，由应用层决定是否更新统计/日志。
    return impl_->UploadTexture(slot, frame, wait_timeout_ms);
}

// 公共静态图上传入口转发。
/** @brief 转发静态图像上传。 */
bool PlatformBackend::UploadTexture(const app::TextureSlot slot,
                                    // 静态图公共接口只转发槽位和解码图像，不暴露 resource 层之外的 Vulkan 细节。
                                    const RoboGo::resource::DecodedImage &image) {
    // 返回静态纹理是否上传成功。
    return impl_->UploadTexture(slot, image);
}

// 公共纹理视图查询转发。
/** @brief 转发纹理视图查询。 */
app::TextureView PlatformBackend::GetTextureView(const app::TextureSlot slot) const {
    // 描述符集所有权仍属于纹理管理器，调用方只读取。
    return impl_->GetTextureView(slot);
}

// 结束平台层命名空间。
}  // namespace RoboGo::platform
