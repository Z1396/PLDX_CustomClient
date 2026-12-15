// linux_platform_backend.cpp：平台后端的对外入口（构造/析构与 PlatformBackend 转发）。
//
// Vulkan 初始化、设备与交换链、每帧渲染分别位于 linux_platform_backend_init.cpp /
// _vulkan*.cpp / _frame.cpp；共享的 Impl 声明在 linux_platform_backend_internal.hpp。
#include "linux_platform_backend_internal.hpp"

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
     * @note 思路：UDP/自定义视频走双缓冲动态纹理，小地图走静态纹理。
     * @return true 上传成功，false 槽位不支持或上传失败。
     */
    [[nodiscard]] PlatformBackend::VideoUploadResult PlatformBackend::Impl::UploadTexture(
            const RoboGo::app::TextureSlot slot, const RoboGo::app::VideoFrame &frame,
            const double wait_timeout_ms) {
        if (slot != RoboGo::app::TextureSlot::UdpVideo || textures_ == nullptr) {
            return PlatformBackend::VideoUploadResult::Failed;
        }
        const auto timeout_ns = static_cast<std::uint64_t>(
                std::max(0.0, wait_timeout_ms) * 1'000'000.0);
        const auto result = textures_->UploadVideoFrame(
                frame, timeout_ns, gpu_timestamps_.enabled() ? gpu_timestamps_.pool_handle()
                                                             : VK_NULL_HANDLE,
                gpu_timestamps_.enabled() ? gpu_timestamps_.upload_first_query() : 0);
        using DetailResult = RoboGo::platform::detail::VulkanTextureManager::UploadResult;
        if (result == DetailResult::Uploaded) {
            // 只有成功上传（而非超时跳过）才允许读取本槽 upload query。
            if (gpu_timestamps_.enabled()) gpu_timestamps_.MarkUploadRecorded();
            return VideoUploadResult::Uploaded;
        }
        if (result == DetailResult::Skipped) return VideoUploadResult::Skipped;
        return VideoUploadResult::Failed;
    }

    /**
     * @brief 从解码后的图像上传纹理（仅小地图槽支持该重载）。
     * @param slot 目标纹理槽（仅 MiniMap / MiniMapTerrain）；image —— 已解码图像像素数据。
     * @note 思路：静态纹理上传已收敛到 VulkanTextureManager，本后端只做槽位合法性转发。
     * @return true 上传成功，false 槽位不支持或上传失败。
     */
    [[nodiscard]] bool PlatformBackend::Impl::UploadTexture(const RoboGo::app::TextureSlot slot, const RoboGo::resource::DecodedImage &image) {
        return textures_ && textures_->UploadStaticImage(slot, image);
    }  // 结束 UploadTexture（解码图像重载）

    /**
     * @brief 获取指定纹理槽当前应显示的纹理视图。
     * @param slot 目标纹理槽。
     * @note 思路：纹理状态由 VulkanTextureManager 维护，本后端只转发查询。
     * @return TextureView（描述符集句柄 + 尺寸）；若无有效纹理返回空视图。
     */
    [[nodiscard]] RoboGo::app::TextureView PlatformBackend::Impl::GetTextureView(const RoboGo::app::TextureSlot slot) const {
        return textures_ ? textures_->GetTextureView(slot) : RoboGo::app::TextureView{};
    }

PlatformBackend::PlatformBackend() : impl_(std::make_unique<Impl>()) {}

PlatformBackend::~PlatformBackend() = default;

const char *PlatformBackend::application_name() const {
    return impl_->application_name();
}

bool PlatformBackend::Initialize(const app::PerformanceSettings &performance) {
    return impl_->Initialize(performance);
}

void PlatformBackend::Shutdown() {
    impl_->Shutdown();
}

bool PlatformBackend::ProcessEvents() {
    return impl_->ProcessEvents();
}

bool PlatformBackend::BeginFrame() {
    return impl_->BeginFrame();
}

void PlatformBackend::RenderFrame(ImDrawData *draw_data) {
    impl_->RenderFrame(draw_data);
}

void PlatformBackend::SetGameInputCapture(const bool enabled) {
    impl_->SetGameInputCapture(enabled);
}

PlatformBackend::VideoUploadResult PlatformBackend::UploadTexture(
        const app::TextureSlot slot, const app::VideoFrame &frame,
        const double wait_timeout_ms) {
    return impl_->UploadTexture(slot, frame, wait_timeout_ms);
}

bool PlatformBackend::UploadTexture(const app::TextureSlot slot,
                                    const RoboGo::resource::DecodedImage &image) {
    return impl_->UploadTexture(slot, image);
}

app::TextureView PlatformBackend::GetTextureView(const app::TextureSlot slot) const {
    return impl_->GetTextureView(slot);
}

}  // namespace RoboGo::platform
