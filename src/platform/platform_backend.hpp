// platform_backend.hpp：Linux 平台后端（GLFW + Vulkan）的具体接口。
// 项目只支持 Linux 单一后端，因此不再保留抽象基类与工厂，直接使用本类。
//
// 线程与生命周期：窗口、Vulkan 对象、ImGui 上下文及纹理上传接口均由渲染主线程使用。
// 构造后先 Initialize，成功后才能调用帧循环和纹理接口；Shutdown 可重复调用。
// 对外类只通过 unique_ptr<Impl> 持有内部资源，避免把 GLFW/Vulkan 类型扩散到应用层。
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

// 平台层命名空间：窗口、输入、呈现和 GPU 纹理都属于这一层。
namespace RoboGo::platform {

// Linux 平台后端：GLFW 窗口 + Vulkan 渲染，内部通过 pimpl 隐藏 Vulkan/GLFW 细节。
// 该对象不可复制，因为复制会导致窗口、设备和纹理资源被重复释放。
class PlatformBackend {
// 公共接口：生命周期、渲染与输入注入。
public:
    // 构造空后端并创建 Impl；此时尚未初始化 GLFW 或 Vulkan。
    /** @brief 构造尚未初始化图形资源的平台后端。 */
    PlatformBackend();
    // 销毁后端实现；调用方应先 Shutdown，确保图形资源已按顺序释放。
    /** @brief 销毁后端实现；调用前应先 Shutdown。 */
    ~PlatformBackend();
    // 删除拷贝构造：后端拥有唯一的原生窗口与设备资源。
    /** @brief 删除拷贝构造，禁止共享原生窗口和设备资源。 */
    PlatformBackend(const PlatformBackend &) = delete;
    // 删除拷贝赋值：避免两个实例共享并重复释放同一组资源。
    /** @brief 删除拷贝赋值，禁止重复拥有同一组资源。 */
    PlatformBackend &operator=(const PlatformBackend &) = delete;

    // 后端名称标识，用于日志/调试。
    /** @brief 返回平台后端名称。 */
    [[nodiscard]] const char *application_name() const;

    // 初始化窗口、Vulkan 设备与 ImGui 上下文；性能设置在首次初始化前传入。
    // 返回 false 表示 GLFW 窗口创建或 Vulkan 支持检查等早期失败；致命 Vulkan 错误由内部检查中止。
    /** @brief 按性能设置初始化窗口、Vulkan 与 ImGui。 */
    [[nodiscard]] bool Initialize(const app::PerformanceSettings &performance = {});

    // 释放所有图形资源，可重复调用。
    // 内部会等待设备空闲，再销毁纹理、ImGui、交换链、设备和窗口。
    /** @brief 等待设备空闲并释放全部后端资源，可重复调用。 */
    void Shutdown();

    // 处理窗口事件；返回 false 表示应退出主循环。
    /** @brief 处理窗口事件并指示主循环是否继续。 */
    [[nodiscard]] bool ProcessEvents();

    // 开始新的一帧；返回 false 表示本帧跳过渲染（如窗口最小化）。
    /** @brief 处理交换链重建并开始 ImGui 新帧。 */
    [[nodiscard]] bool BeginFrame();

    // 提交 ImGui 绘制数据并呈现到屏幕。
    // 必须在 BeginFrame 返回 true 后调用，且 draw_data 对应当前 ImGui 帧。
    /** @brief 录制、提交并呈现当前帧。 */
    void RenderFrame(ImDrawData *draw_data);

    // 切换游戏输入捕获（锁定鼠标到窗口并隐藏光标）。
    /** @brief 启用或退出游戏鼠标捕获。 */
    void SetGameInputCapture(bool enabled);

    // 视频纹理上传结果：成功、槽忙跳过（保留当前纹理）、失败。
    enum class VideoUploadResult {
        // 本帧上传命令已成功录制/提交，可据此标记 timestamp 查询有效。
        Uploaded,
        // 纹理环暂无可用槽或等待超时；保留现有纹理，不应视为 GPU 上传完成。
        Skipped,
        // 槽位、纹理管理器或上传操作不支持/失败。
        Failed,
    };

    // 把解码后的视频帧上传到指定纹理槽。
    // wait_timeout_ms 是等待可用上传槽的超时；实际 GPU 执行由后续渲染提交同步。
    /** @brief 上传视频帧并返回成功、跳过或失败。 */
    [[nodiscard]] VideoUploadResult UploadTexture(app::TextureSlot slot,
                                                  // Present 参数续行：视频帧。
                                                  const app::VideoFrame &frame,
                                                  // Present 参数续行：等待超时（秒）。
                                                  double wait_timeout_ms = 1.0);

    // 把已解码的静态图上传到指定纹理槽（小地图/地形层）。
    /** @brief 上传静态解码图像到受支持的纹理槽。 */
    [[nodiscard]] bool UploadTexture(app::TextureSlot slot, const RoboGo::resource::DecodedImage &image);

    // 取指定纹理槽的 GPU 句柄与尺寸。
    // 返回的描述符集由纹理管理器持有，调用方不得自行销毁；无有效纹理时返回空视图。
    /** @brief 查询指定槽当前可采样的纹理视图。 */
    [[nodiscard]] app::TextureView GetTextureView(app::TextureSlot slot) const;

// 内部实现细节。
private:
    // 前向声明内部实现，集中隐藏 GLFW、Vulkan 与纹理管理器定义。
    struct Impl;
    // 唯一拥有的后端实现；析构在平台 .cpp 中定义，此时 Impl 是完整类型。
    std::unique_ptr<Impl> impl_;
};

// 结束平台层命名空间。
}  // namespace RoboGo::platform
