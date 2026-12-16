// vulkan_texture_static.cpp：启动时加载的静态纹理（小地图底图、地形分层叠加层）。
//
// 上下游：资源加载层提供解码后的 RGBA 图像，应用层通过小地图底图和地形叠层槽请求更新；
// 本文件复用通用图像创建/上传流程，并把新描述符交给 ImGui 主渲染采样。
// 关键约束：只接受两个静态纹理槽；重复上传先等待并销毁旧资源；新图像成功后必须重新登记
// ImGui 描述符，失败路径不得保留可被误采样的旧句柄。
#include "platform/vulkan_texture_internal.hpp"

#include "logging/logging.hpp"

namespace RoboGo::platform::detail {

/**
 * @brief 向静态纹理（小地图）上传一次像素数据（Vulkan 版）。
 * @param texture 目标纹理（引用，会被更新）；data —— 源像素；width/height —— 尺寸。
 * @note 思路：先销毁旧图像与视图，创建新 Vulkan 图像并上传，再登记 ImGui 描述符集。
 * @return true 上传成功，false 创建/上传失败。
 */
bool VulkanTextureManagerImpl::UploadStaticTexture(LinuxVideoTexture &texture,
                                       // 源像素数据
                                       const uint8_t *data,
                                       // 纹理宽度
                                       const int width,
                                       // 纹理高度
                                       const int height) {
    // 旧图像存在则先销毁
    if (texture.image != VK_NULL_HANDLE) {
        // 销毁旧图像
        DestroyVulkanTexture(texture);
    }
    // 创建并上传新的 Vulkan 图像
    if (!CreateVulkanImage(data, width, height, texture)) {
        // 创建/上传失败
        return false;
    }
    // 登记 ImGui 描述符集
    CreateVideoDescriptorSet(texture);
    // 静态纹理上传成功
    return true;
}

/**
 * @brief 从解码后的图像上传静态纹理（仅小地图底图与地形分层叠加层）。
 * @param slot 目标纹理槽（仅 MiniMap / MiniMapTerrain）；image —— 已解码图像像素数据。
 * @note 思路：两张静态图都只在启动时上传一次，其余槽位直接拒绝。
 * @return true 上传成功，false 槽位不支持或上传失败。
 */
bool VulkanTextureManagerImpl::UploadStaticImage(const app::TextureSlot slot, const resource::DecodedImage &image) {
    // 小地图底图
    if (slot == app::TextureSlot::MiniMap) {
        // 把小地图底图交给静态纹理上传流程，并直接返回创建结果。
        return UploadStaticTexture(mini_map_texture_, image.pixels.data(), image.width, image.height);
    }
    // 地形分层叠加层（按 M 键开关）
    if (slot == app::TextureSlot::MiniMapTerrain) {
        // 把地形叠加图交给同一上传流程；它与底图使用彼此独立的纹理对象。
        return UploadStaticTexture(mini_map_terrain_texture_, image.pixels.data(), image.width, image.height);
    }
    // 视频槽不接受已解码图像
    return false;
}

// 公共静态图上传入口：参数校验、槽位分发与资源更新均委托给实现体。
/** @brief 公共静态图上传入口，转发给实现体。 */
bool VulkanTextureManager::UploadStaticImage(const app::TextureSlot slot,
                                             // 参数续行：已解码图像资源。
                                             const resource::DecodedImage &image) {
    // 返回 impl_ 的上传结果，true 表示新图像和描述符均可用于采样。
    return impl_->UploadStaticImage(slot, image);
}

}  // namespace RoboGo::platform::detail
