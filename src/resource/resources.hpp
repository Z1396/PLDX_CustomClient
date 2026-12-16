// resources.hpp：内嵌资源加载接口——把 CMake 阶段 hex 化进二进制的地图 PNG 等资源解码为 RGBA 图像，供 UI 直接使用。
// 头文件保护，防止重复包含
#pragma once

// 引入预编译头，获得 vector/optional/span/string_view 等基础类型
#include <pch.hpp>
// std::expected / std::unexpected（C++23）
#include <expected>

// 资源相关声明的命名空间
namespace RoboGo::resource {

// 图片解码失败的具体原因：调用方据此区分「资源本身为空」与「stb 解码失败」。
enum class ImageDecodeError {
    // 空字节：传入的编码数据长度为 0。
    EmptyBytes,
    // stb 解码失败：数据非空但不是可解码的图片格式。
    StbDecodeFailed,
};

// 把解码错误枚举转为稳定的英文诊断文本。
[[nodiscard]] inline constexpr const char *ToString(const ImageDecodeError error) noexcept {
    // 按错误类别返回对应描述。
    switch (error) {
        // 空资源字节。
        case ImageDecodeError::EmptyBytes:      return "empty resource bytes";
        // stb 解码失败。
        case ImageDecodeError::StbDecodeFailed: return "stb decode failed";
    }
    // 未登记枚举值兜底文案。
    return "unknown";
}

// 解码后的图像数据：保存像素缓冲与尺寸，供后续上传 GPU 纹理或 CPU 端处理使用。
struct DecodedImage {
    // RGBA8 像素缓冲(长度 = width * height * 4)
    std::vector<uint8_t> pixels;
    // 图像宽度(像素)
    int width = 0;
    // 图像高度(像素)
    int height = 0;
};

/**
 * @brief 从内存编码字节(如 PNG)解码出图像。
 * @note 思路：见 resources.cpp 中的实现；resource_name 仅用于日志显示。
 */
std::expected<DecodedImage, ImageDecodeError> LoadEmbeddedImage(std::span<const uint8_t> encoded_bytes,
                                                                // 默认资源名为空
                                                                std::string_view resource_name = {});

/**
 * @brief 加载内嵌小地图 PNG 的便捷封装。
 * @note 思路：内部读取 CMake 生成的内嵌数组并调用 LoadEmbeddedImage。
 */
std::expected<DecodedImage, ImageDecodeError> LoadEmbeddedMapImage();

/**
 * @brief 加载内嵌的「地形分层叠加层」PNG（2027 场地高度掩膜上色版，地面透明）。
 * @note 说明：小地图底图上叠这一层就能区分高地/道路，按 M 键开关。
 */
std::expected<DecodedImage, ImageDecodeError> LoadEmbeddedMapTerrainImage();

}  // namespace RoboGo::resource
