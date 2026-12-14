// 程序入口模块：收集命令行参数，创建 Linux 平台后端，初始化日志系统，
// 并启动 RoboGo 顶层应用主循环；主循环结束后关闭日志。
// 应用层接口：ParseLaunchOptions(解析启动参数) 与 RunApplication(运行主循环)
#include "app/application.hpp"
// 日志模块接口：initialize / shutdown
#include "logging/logging.hpp"
// Linux 平台后端：窗口、Vulkan 渲染与纹理上传
#include "platform/platform_backend.hpp"

#include <string>
#include <vector>

// 匿名命名空间：内部链接，避免符号与其他翻译单元冲突
namespace {

/**
 * @brief 收集标准 main 参数(argc/argv)为字符串列表。
 * @note 思路：跳过 argv[0]（程序路径），将剩余 C 字符串直接构造为 std::string。
 */
std::vector<std::string> CollectCommandLineArgs(const int argc, char *argv[]) {
    // 存放转换后的参数列表(不含程序自身路径)
    std::vector<std::string> args;
    // 预分配容量，避免逐个 push 时的多次重新分配
    args.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
    // 跳过 argv[0]（程序路径），从第 1 个实际参数开始收集。
    for (int i = 1; i < argc; ++i) {
        // 原地构造字符串元素，省去临时对象拷贝
        args.emplace_back(argv[i]);
    }
    // 返回收集完成的参数列表
    return args;
}

/**
 * @brief 统一的主流程入口，封装与平台无关的程序初始化与运行逻辑。
 * @note 思路：创建平台后端 -> 解析启动参数 -> 初始化日志 -> 运行应用主循环 -> 关闭日志。
 */
// args 为命令行参数列表(不含程序路径)
int RunMain(const std::vector<std::string> &args) {
    // 创建 Linux(Vulkan+GLFW) 平台后端
    RoboGo::platform::PlatformBackend platform_backend;

    // 解析命令行参数为结构化的启动选项
    const RoboGo::app::LaunchOptions options = RoboGo::app::ParseLaunchOptions(args);

    RoboGo::logging::initialize(platform_backend.application_name(),
                                options.invert_udp_video,
                                // 初始化 spdlog 日志系统，并按档位决定是否抓包
                                RoboGo::logging::ParseCaptureMode(options.capture_mode));

    // 进入应用主循环，返回进程退出码
    const int result = RoboGo::app::RunApplication(platform_backend, options);

    // 应用退出后释放日志资源
    RoboGo::logging::shutdown();

    // 把应用主循环的退出码回传给操作系统
    return result;
}

}  // namespace

/**
 * @brief Linux 标准程序入口(main)。
 * @note 思路：直接接收 argc/argv，转发给 RunMain 启动主流程。
 *
 */
int main(const int argc, char *argv[]) {
    // 收集标准参数后进入主流程
    return RunMain(CollectCommandLineArgs(argc, argv));
}
