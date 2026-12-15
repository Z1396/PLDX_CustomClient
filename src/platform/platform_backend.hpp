// platform_backend.hpp：Linux 平台后端（GLFW + Vulkan）的具体接口。
// 项目只支持 Linux 单一后端，因此不再保留抽象基类与工厂，直接使用本类。
#pragma once

// 预编译头（集中包含常用标准库）
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// [/pch-split]

// 应用层类型（TextureSlot / VideoFrame / TextureView 等）
#include "app/application_types.hpp"
// 资源层类型（DecodedImage 等）
#include "resource/resources.hpp"

namespace RoboGo::platform {

// Linux 平台后端：GLFW 窗口 + Vulkan 渲染，内部通过 pimpl 隐藏 Vulkan/GLFW 细节。
class PlatformBackend {
public:
    PlatformBackend();
    ~PlatformBackend();
    PlatformBackend(const PlatformBackend &) = delete;
    PlatformBackend &operator=(const PlatformBackend &) = delete;

    // 后端名称标识，用于日志/调试。
    [[nodiscard]] const char *application_name() const;

    // 初始化窗口、Vulkan 设备与 ImGui 上下文；性能设置在首次初始化前传入。
    [[nodiscard]] bool Initialize(const app::PerformanceSettings &performance = {});

    // 释放所有图形资源，可重复调用。
    void Shutdown();

    // 处理窗口事件；返回 false 表示应退出主循环。
    [[nodiscard]] bool ProcessEvents();

    // 开始新的一帧；返回 false 表示本帧跳过渲染（如窗口最小化）。
    [[nodiscard]] bool BeginFrame();

    // 提交 ImGui 绘制数据并呈现到屏幕。
    void RenderFrame(ImDrawData *draw_data);

    // 切换游戏输入捕获（锁定鼠标到窗口并隐藏光标）。
    void SetGameInputCapture(bool enabled);

    // 视频纹理上传结果：成功、槽忙跳过（保留当前纹理）、失败。
    enum class VideoUploadResult {
        Uploaded,
        Skipped,
        Failed,
    };

    // 把解码后的视频帧上传到指定纹理槽。
    [[nodiscard]] VideoUploadResult UploadTexture(app::TextureSlot slot,
                                                  const app::VideoFrame &frame,
                                                  double wait_timeout_ms = 1.0);

    // 把已解码的静态图上传到指定纹理槽（小地图/地形层）。
    [[nodiscard]] bool UploadTexture(app::TextureSlot slot, const RoboGo::resource::DecodedImage &image);

    // 取指定纹理槽的 GPU 句柄与尺寸。
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace RoboGo::platform
