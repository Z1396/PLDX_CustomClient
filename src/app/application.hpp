// 头文件包含守卫：防止同一头文件被重复包含。
#pragma once

// 预编译头(PCH)：集中包含常用标准库与第三方库。
#include <pch.hpp>
// 应用层公共数据结构（VideoFrame/LaunchOptions 等）。
#include "app/application_types.hpp"
// 平台后端抽象（窗口/图形/ImGui 接口）。
#include "platform/platform_backend.hpp"

// 应用层命名空间：启动参数解析与顶层主循环。
namespace RoboGo::app {

/**
 * @brief 解析命令行参数为结构化的 LaunchOptions。
 * @param args 不含程序路径的命令行参数列表。
 * @return 填充默认值、配置文件值并解析出网络端点后的启动选项。
 * @note 优先级为命令行 > config.toml > 默认值；性能参数在配置加载时完成范围校验。
 */
LaunchOptions ParseLaunchOptions(const std::vector<std::string> &args);

/**
 * @brief 运行应用主循环，统筹后台服务、渲染、视频纹理上传与键鼠上报。
 * @param platform_backend 平台后端引用，由调用方创建并保证存活到函数返回。
 * @param options 已解析的启动选项。
 * @return 进程退出码：0 正常，1 平台初始化失败，2 启动参数校验失败。
 * @note 所有 GLFW/Vulkan/ImGui 调用均在调用本函数的主线程内完成。
 */
int RunApplication(platform::PlatformBackend &platform_backend, const LaunchOptions &options);

}  // namespace RoboGo::app
