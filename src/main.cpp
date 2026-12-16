// 程序入口模块：收集命令行参数，创建 Linux 平台后端，初始化日志系统，
// 并启动 RoboGo 顶层应用主循环；主循环结束后关闭日志。
// 应用层接口：ParseLaunchOptions(解析启动参数) 与 RunApplication(运行主循环)
//
// 线程模型：本文件只运行在进程主线程；平台后端与 RunApplication 的整个生命周期也都在主线程。
#include "app/application.hpp"
// 日志模块接口：initialize / shutdown。
#include "logging/logging.hpp"
// Linux 平台后端：窗口、Vulkan 渲染与纹理上传。
#include "platform/platform_backend.hpp"

// std::string：保存每个命令行参数。
#include <string>
// std::vector：参数列表容器。
#include <vector>

// 匿名命名空间：内部链接，避免符号与其他翻译单元冲突。
namespace {

/**
 * @brief 收集标准 main 参数(argc/argv)为字符串列表。
 * @param argc 参数个数，包含 argv[0] 程序路径。
 * @param argv C 风格参数字符串数组。
 * @return 不含 argv[0] 的参数列表；没有额外参数时为空。
 * @note 跳过 argv[0]（程序路径），将剩余 C 字符串直接构造为 std::string。
 */
std::vector<std::string> CollectCommandLineArgs(const int argc, char *argv[]) {
    // 存放转换后的参数列表(不含程序自身路径)。
    std::vector<std::string> args;
    // 预分配容量，避免逐个 push 时的多次重新分配；argc<=1 时容量为 0。
    args.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
    // 跳过 argv[0]（程序路径），从第 1 个实际参数开始收集。
    for (int i = 1; i < argc; ++i) {
        // 原地构造字符串元素，省去临时对象拷贝；argv[i] 必须非空，由 C 运行时保证。
        args.emplace_back(argv[i]);
    }
    // 返回收集完成的参数列表。
    return args;
}

/**
 * @brief 统一的主流程入口，封装与平台无关的程序初始化与运行逻辑。
 * @param args 命令行参数列表，不含程序路径。
 * @return 应用主循环的退出码，并原样返回给操作系统。
 * @note 顺序：创建平台后端 -> 解析启动参数 -> 初始化日志 -> 运行应用主循环 -> 关闭日志。
 *       平台后端先于日志创建，是因为日志初始化需要后端提供应用名称。
 */
int RunMain(const std::vector<std::string> &args) {
    // 创建 Linux(Vulkan+GLFW) 平台后端；构造本身不创建窗口，Initialize 才会。
    RoboGo::platform::PlatformBackend platform_backend;

    // 解析命令行参数为结构化的启动选项；配置文件也在这一阶段读取。
    const RoboGo::app::LaunchOptions options = RoboGo::app::ParseLaunchOptions(args);

    // 初始化 spdlog 日志系统，并按 capture 档位决定是否记录网络报文。
    RoboGo::logging::initialize(platform_backend.application_name(),
                                // 参数续行：UDP 视频方向翻转标志。
                                options.invert_udp_video,
                                // 参数续行：抓包模式解析结果。
                                RoboGo::logging::ParseCaptureMode(options.capture_mode));

    // 进入应用主循环，返回进程退出码；窗口/图形资源由 RunApplication 内部初始化和关闭。
    const int result = RoboGo::app::RunApplication(platform_backend, options);

    // 应用退出后释放日志资源，确保异步队列中的最后几条日志落盘。
    RoboGo::logging::shutdown();

    // 把应用主循环的退出码回传给操作系统。
    return result;
}

}  // namespace

/**
 * @brief Linux 标准程序入口(main)。
 * @param argc 参数个数，包含程序路径。
 * @param argv C 风格参数数组。
 * @return 0=正常退出；1=平台初始化失败；2=启动参数校验失败。
 */
int main(const int argc, char *argv[]) {
    // 先收集标准参数，再进入统一主流程。
    return RunMain(CollectCommandLineArgs(argc, argv));
}
