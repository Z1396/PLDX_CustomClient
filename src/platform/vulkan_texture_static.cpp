// vulkan_texture_static.cpp：启动时加载的静态纹理（小地图底图、地形分层叠加层）。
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
        return UploadStaticTexture(mini_map_texture_, image.pixels.data(), image.width, image.height);
    }
    // 地形分层叠加层（按 M 键开关）
    if (slot == app::TextureSlot::MiniMapTerrain) {
        return UploadStaticTexture(mini_map_terrain_texture_, image.pixels.data(), image.width, image.height);
    }
    // 视频槽不接受已解码图像
    return false;
}

bool VulkanTextureManager::UploadStaticImage(const app::TextureSlot slot,
                                             const resource::DecodedImage &image) {
    return impl_->UploadStaticImage(slot, image);
}

}  // namespace RoboGo::platform::detail
