// probe_zero_copy.cpp：只读探测 FFmpeg 硬解上下文、Vulkan 设备与外部内存扩展。
// 编译命令见 .trae/specs/2026-12-15-performance-p1-p2/tasks.md 的 Task 11。
#include <cstdio>
#include <cstring>
#include <string_view>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
#include <vulkan/vulkan.h>

#if defined(__has_include)
#if __has_include(<cuda.h>)
#define ROBOGO_PROBE_CUDA_HEADERS 1
#else
#define ROBOGO_PROBE_CUDA_HEADERS 0
#endif
#else
#define ROBOGO_PROBE_CUDA_HEADERS -1
#endif

namespace {

bool HasExtension(const VkPhysicalDevice device, const char *name) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr) != VK_SUCCESS) {
        return false;
    }
    VkExtensionProperties properties[512]{};
    if (count > 512) count = 512;
    if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count, properties) != VK_SUCCESS) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (std::strcmp(properties[i].extensionName, name) == 0) return true;
    }
    return false;
}

void ProbeHardwareContext(const AVHWDeviceType type, const char *name) {
    AVBufferRef *ctx = nullptr;
    const int err = av_hwdevice_ctx_create(&ctx, type, nullptr, nullptr, 0);
    std::printf("%s_hwcontext=%d (%s)\n", name, err, err == 0 ? "available" : "unavailable");
    if (ctx != nullptr) av_buffer_unref(&ctx);
}

}  // namespace

int main() {
    std::printf("cuda_pixfmt=%d\n", AV_PIX_FMT_CUDA);
    std::printf("cuda_headers=%d\n", ROBOGO_PROBE_CUDA_HEADERS);
    ProbeHardwareContext(AV_HWDEVICE_TYPE_CUDA, "cuda");
    ProbeHardwareContext(AV_HWDEVICE_TYPE_VAAPI, "vaapi");

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo create_info{};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS) {
        std::printf("vulkan_instance=unavailable\n");
        return 0;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::printf("vulkan_physical_devices=%u\n", count);
    VkPhysicalDevice devices[16]{};
    if (count > 16) count = 16;
    if (vkEnumeratePhysicalDevices(instance, &count, devices) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(devices[i], &properties);
            std::printf("device[%u]=%s type=%u api=%u.%u.%u\n", i, properties.deviceName,
                        static_cast<unsigned>(properties.deviceType),
                        VK_VERSION_MAJOR(properties.apiVersion),
                        VK_VERSION_MINOR(properties.apiVersion),
                        VK_VERSION_PATCH(properties.apiVersion));
            std::printf("  external_memory_fd=%d external_semaphore_fd=%d dma_buf=%d "
                        "drm_format_modifier=%d image_format_list=%d\n",
                        HasExtension(devices[i], VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME),
                        HasExtension(devices[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME),
                        HasExtension(devices[i], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME),
                        HasExtension(devices[i], VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME),
                        HasExtension(devices[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME));
        }
    }
    vkDestroyInstance(instance, nullptr);
    return 0;
}
