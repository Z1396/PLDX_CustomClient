// rgba_image_transform.cpp：RGBA 图像 180° 旋转实现——以首尾对称交换的方式原地翻转像素顺序。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
extern "C" {  // FFmpeg 为 C 接口，需按 C 链接方式包含
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}
// [/pch-split]
#include "rgba_image_transform.hpp" // 引入本文件对应的接口声明
// 命名空间 RoboGo::video：业务功能层-视频模块的对外实现，集中放置视频解码与管线相关类型与函数。
namespace RoboGo::video { // 进入视频模块命名空间

namespace {

// 以 32 位整数为单位读取/写回一个 RGBA 像素：
// 四个通道在内存中连续存放，整体搬移与逐通道交换等价，但每次只需一次 load/store。
// 使用 memcpy 而不是 reinterpret_cast<uint32_t*>，避免破坏严格别名规则。
std::uint32_t LoadRgbaPixel(const std::uint8_t *pixel) {
    std::uint32_t value = 0;
    std::memcpy(&value, pixel, sizeof(value));
    return value;
}

void StoreRgbaPixel(std::uint8_t *pixel, const std::uint32_t value) {
    std::memcpy(pixel, &value, sizeof(value));
}

}  // namespace

/**
 * @brief 对 RGBA 缓冲执行 180° 旋转，并对输入尺寸做防溢出校验。
 * @note 思路：先做边界与尺寸校验；随后以首尾像素为中心对称交换。
 *       优化点：以 32 位像素为单位、每次从两端各取 4 个像素批量交换，
 *       把原来的每像素 4 次逐通道 swap 降为一次 32 位 load/store。
 */
bool ApplyRgba180Rotation(std::vector<uint8_t> &rgba, // 待原地翻转的 RGBA 像素缓冲（长度须为 width*height*4）
                          const int width,            // 图像宽度（像素）
                          const int height,           // 图像高度（像素）
                          const bool enabled) {       // 是否真正执行旋转，false 时校验通过即返回
    // 尺寸不可为负
    if (width < 0 || height < 0) { // 尺寸不可为负
        return false; // 参数非法，拒绝
    }

    const auto width_size = static_cast<std::size_t>(width); // 转无符号便于乘法与比较
    const auto height_size = static_cast<std::size_t>(height); // 转无符号便于乘法与比较
    constexpr std::size_t channels = 4; // RGBA 四通道
    // 防止 width*height 乘法溢出 size_t
    if (height_size != 0 && width_size > std::numeric_limits<std::size_t>::max() / height_size) { // 检测乘法溢出风险
        return false; // 溢出风险，拒绝
    }
    const std::size_t pixel_count = width_size * height_size; // 计算单帧总像素数
    // 防止像素数*通道数溢出，且缓冲长度必须与预期完全一致
    if (pixel_count > std::numeric_limits<std::size_t>::max() / channels // 像素总数乘 4 是否仍能放进 size_t
        || rgba.size() != pixel_count * channels) { // 防止像素*通道溢出且缓冲长度须精确匹配
        return false; // 像素数溢出或缓冲长度不符，拒绝
    }
    // 未启用或像素不足两个则无需处理，直接成功返回
    if (!enabled || pixel_count < 2) { // 未启用或像素不足两个则无需旋转
        return true; // 原样返回成功
    }

    std::uint8_t *pixels = rgba.data(); // 像素缓冲起始地址
    std::size_t left = 0; // 左侧待交换像素下标
    std::size_t right = pixel_count - 1; // 右侧待交换像素下标

    // 批量路径：一次从两端各取 4 个像素，交换后按相反顺序写回。
    // right >= left + 7 保证左右两块不重叠，同时避免 right - 3 在 size_t 下溢。
    while (right >= left + 7) { // 左右各 4 个像素仍有余量
        const std::uint32_t l0 = LoadRgbaPixel(pixels + (left + 0) * channels);
        const std::uint32_t l1 = LoadRgbaPixel(pixels + (left + 1) * channels);
        const std::uint32_t l2 = LoadRgbaPixel(pixels + (left + 2) * channels);
        const std::uint32_t l3 = LoadRgbaPixel(pixels + (left + 3) * channels);
        const std::uint32_t r0 = LoadRgbaPixel(pixels + (right - 3) * channels);
        const std::uint32_t r1 = LoadRgbaPixel(pixels + (right - 2) * channels);
        const std::uint32_t r2 = LoadRgbaPixel(pixels + (right - 1) * channels);
        const std::uint32_t r3 = LoadRgbaPixel(pixels + (right - 0) * channels);

        StoreRgbaPixel(pixels + (left + 0) * channels, r3);
        StoreRgbaPixel(pixels + (left + 1) * channels, r2);
        StoreRgbaPixel(pixels + (left + 2) * channels, r1);
        StoreRgbaPixel(pixels + (left + 3) * channels, r0);
        StoreRgbaPixel(pixels + (right - 3) * channels, l3);
        StoreRgbaPixel(pixels + (right - 2) * channels, l2);
        StoreRgbaPixel(pixels + (right - 1) * channels, l1);
        StoreRgbaPixel(pixels + (right - 0) * channels, l0);

        left += 4;
        right -= 4;
    }

    // 收尾路径：中间剩余不足 8 个像素时逐像素交换。
    for (; left < right; ++left, --right) {
        const std::uint32_t left_pixel = LoadRgbaPixel(pixels + left * channels);
        const std::uint32_t right_pixel = LoadRgbaPixel(pixels + right * channels);
        StoreRgbaPixel(pixels + left * channels, right_pixel);
        StoreRgbaPixel(pixels + right * channels, left_pixel);
    }
    return true; // 180° 旋转完成
}

}  // namespace RoboGo::video
