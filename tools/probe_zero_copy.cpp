// probe_zero_copy.cpp：只读探测 FFmpeg 硬解上下文、Vulkan 设备与外部内存扩展。
// 编译命令见 .trae/specs/2026-12-15-performance-p1-p2/tasks.md 的 Task 11。
// 标准输出/字符串比较：打印探测结果并核对扩展名。
#include <cstdio>
#include <cstring>
// 未直接使用，保留原编译依赖与包含集合。
#include <string_view>
// FFmpeg 的 C 头必须禁用 C++ 名称改编。
extern "C" {
// AVHWDeviceType、av_hwdevice_ctx_create/unref：探测硬解设备上下文。
#include <libavutil/hwcontext.h>
// AV_PIX_FMT_CUDA：输出 CUDA 硬件像素格式的枚举值。
#include <libavutil/pixdesc.h>
}
// Vulkan 实例、物理设备与扩展枚举接口。
#include <vulkan/vulkan.h>

// 仅在编译器支持 __has_include 时检测 CUDA 头是否存在。
#if defined(__has_include)
#if __has_include(<cuda.h>)
// 1：构建环境能找到 cuda.h（不代表运行时 CUDA 设备可用）。
#define ROBOGO_PROBE_CUDA_HEADERS 1
#else
// 0：编译器支持 __has_include，但未找到 cuda.h。
#define ROBOGO_PROBE_CUDA_HEADERS 0
#endif
#else
// -1：编译器不支持 __has_include，无法在预处理期判断。
#define ROBOGO_PROBE_CUDA_HEADERS -1
#endif

namespace {

/**
 * @brief 查询指定 Vulkan 物理设备是否支持某个实例/设备扩展。
 * @param device 已由 Vulkan 实例枚举的物理设备句柄。
 * @param name 以 NUL 结尾的扩展名字符串。
 * @return true=扩展在设备可用列表中；false=查询失败、超出本地容量或未找到。
 * @note 先取扩展数量再取属性；本地数组最多检查 512 项，超过时只检查前 512 项。
 */
bool HasExtension(const VkPhysicalDevice device, const char *name) {
    // 第一次调用传 nullptr，只获取扩展总数。
    uint32_t count = 0;
    // 第一次枚举失败则视为不支持该扩展。
    if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr) != VK_SUCCESS) {
        // 查询失败：按不支持处理。
        return false;
    }
    // 固定大小数组避免探测工具再做动态内存分配。
    VkExtensionProperties properties[512]{};
    // 超过数组容量时截断 count；Vulkan 会按写入数量返回实际条目数。
    if (count > 512) count = 512;
    // 第二次调用取回扩展属性。
    if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count, properties) != VK_SUCCESS) {
        // 第二次枚举失败：按不支持处理。
        return false;
    }
    // 逐项比较扩展名，找到即返回。
    for (uint32_t i = 0; i < count; ++i) {
        // 扩展名完全匹配时立即返回 true。
        if (std::strcmp(properties[i].extensionName, name) == 0) return true;
    }
    // 列表中没有目标扩展。
    return false;
}

/**
 * @brief 尝试创建并立即释放一种 FFmpeg 硬件设备上下文。
 * @param type 待探测的 FFmpeg 硬件设备类型（如 CUDA、VAAPI）。
 * @param name 输出结果时使用的小写名称，不参与设备选择。
 * @note err==0 只表示上下文创建成功；失败时也会打印 FFmpeg 错误码。
 *       创建成功后必须 unref，避免探测过程持有硬件资源。
 */
void ProbeHardwareContext(const AVHWDeviceType type, const char *name) {
    // av_hwdevice_ctx_create 成功时分配上下文引用，失败时保持 nullptr。
    AVBufferRef *ctx = nullptr;
    // 设备名、设备选项均为空：使用平台默认设备，flags=0。
    const int err = av_hwdevice_ctx_create(&ctx, type, nullptr, nullptr, 0);
    // 输出机器可读的错误码和 available/unavailable 结论。
    std::printf("%s_hwcontext=%d (%s)\n", name, err, err == 0 ? "available" : "unavailable");
    // 仅在拿到引用时释放；av_buffer_unref 会把 ctx 对应引用清空。
    if (ctx != nullptr) av_buffer_unref(&ctx);
}

}  // namespace

/**
 * @brief 探测 FFmpeg 硬解上下文与 Vulkan 外部内存/同步扩展。
 * @return 始终返回 0；Vulkan 不可用也只打印 unavailable，便于批量采集环境信息。
 * @note 这是只读诊断程序：不创建交换链、不分配图像、不打开解码器，
 *       也不修改项目或系统配置；正常退出前销毁 Vulkan 实例。
 */
int main() {
    // 输出编译所用 FFmpeg 头中的 CUDA 像素格式编号。
    std::printf("cuda_pixfmt=%d\n", AV_PIX_FMT_CUDA);
    // 输出预处理期 CUDA 头检测结果：1/0/-1。
    std::printf("cuda_headers=%d\n", ROBOGO_PROBE_CUDA_HEADERS);
    // 分别验证 CUDA 与 VAAPI 运行时上下文能否创建。
    ProbeHardwareContext(AV_HWDEVICE_TYPE_CUDA, "cuda");
    // 探测 VAAPI 运行时上下文。
    ProbeHardwareContext(AV_HWDEVICE_TYPE_VAAPI, "vaapi");

    // 填写 Vulkan 应用信息；探测只请求 Vulkan 1.2，不启用任何实例扩展。
    VkApplicationInfo app{};
    // 指定应用信息结构体类型。
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    // 声明使用 Vulkan 1.2 API。
    app.apiVersion = VK_API_VERSION_1_2;
    // 实例创建信息只挂应用描述，不启用图层或扩展。
    VkInstanceCreateInfo create_info{};
    // 指定实例创建信息结构体类型。
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    // 关联应用信息结构体。
    create_info.pApplicationInfo = &app;
    // 输出实例句柄，初始为空。
    VkInstance instance = VK_NULL_HANDLE;
    // 创建实例失败通常意味着 loader/驱动不可用；输出后正常结束。
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS) {
        // 实例创建失败：打印不可用结论。
        std::printf("vulkan_instance=unavailable\n");
        // 实例不可用也属于正常探测结果。
        return 0;
    }

    // 先查询物理设备数量，再打印总数。
    uint32_t count = 0;
    // 先查询物理设备数量。
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    // 打印物理设备总数。
    std::printf("vulkan_physical_devices=%u\n", count);
    // 最多采集 16 块物理设备，避免固定数组越界。
    VkPhysicalDevice devices[16]{};
    // 超过固定数组容量时截断，避免越界。
    if (count > 16) count = 16;
    // 第二次枚举只取回截断后的设备句柄列表。
    if (vkEnumeratePhysicalDevices(instance, &count, devices) == VK_SUCCESS) {
        // 逐个设备读取属性并打印扩展支持情况。
        for (uint32_t i = 0; i < count; ++i) {
            // 读取设备名称、类型和支持的 Vulkan API 版本。
            VkPhysicalDeviceProperties properties{};
            // 获取当前物理设备属性。
            vkGetPhysicalDeviceProperties(devices[i], &properties);
            // 打印设备名称、类型与 API 版本。
            std::printf("device[%u]=%s type=%u api=%u.%u.%u\n", i, properties.deviceName,
                        // 日志参数续行：设备类型编号。
                        static_cast<unsigned>(properties.deviceType),
                        // 日志参数续行：API 主版本。
                        VK_VERSION_MAJOR(properties.apiVersion),
                        // 日志参数续行：API 次版本。
                        VK_VERSION_MINOR(properties.apiVersion),
                        // 日志参数续行：API 补丁版本。
                        VK_VERSION_PATCH(properties.apiVersion));
            // 逐项检查零拷贝可能需要的外部内存、fd 同步、DMA-BUF、
            // DRM 格式修饰符和图像格式列表扩展；1=支持，0=不支持/查询失败。
            std::printf("  external_memory_fd=%d external_semaphore_fd=%d dma_buf=%d "
                        // 日志参数续行：格式修饰符与格式列表支持。
                        "drm_format_modifier=%d image_format_list=%d\n",
                        // 日志参数续行：外部内存 fd 扩展支持。
                        HasExtension(devices[i], VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME),
                        // 日志参数续行：外部信号量 fd 扩展支持。
                        HasExtension(devices[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME),
                        // 日志参数续行：DMA-BUF 外部内存扩展支持。
                        HasExtension(devices[i], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME),
                        // 日志参数续行：DRM 格式修饰符扩展支持。
                        HasExtension(devices[i], VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME),
                        // 日志参数续行：图像格式列表扩展支持。
                        HasExtension(devices[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME));
        }
    }
    // 销毁实例会释放其内部资源；物理设备句柄无需单独销毁。
    vkDestroyInstance(instance, nullptr);
    // 探测完成，正常退出。
    return 0;
}
