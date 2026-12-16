// video_frame.hpp：已转换 RGBA 视频帧的轻量数据定义，不依赖 UI/协议/FFmpeg。
//
// 职责：只承载像素缓冲、尺寸与重组完成时刻，便于在解码线程、帧队列和主线程之间转移。
// 线程与所有权：VideoFrame 本身不是线程安全对象；同一时刻只能由一个线程持有。
//   解码线程通过 AcquireFrame 获得它，经 Push 把所有权交给队列；
//   主线程通过 TakeLatest 获得最新帧，上传后必须调用 ReleaseUdpVideoFrame。
// 关键不变量：经 AcquireFrame 正常得到的 buffer 大小为 width * height * 4 字节，像素按 RGBA 紧密排列；
//   buffer 可以来自帧池。成功转换的帧沿队列/调用方移动，最终应由指定回收入口处理且不能重复回收。
#pragma once

// std::chrono::steady_clock::time_point：记录压缩 AU 重组完成时刻。
#include <chrono>
// std::uint8_t：单字节像素分量类型。
#include <cstdint>
// std::vector：持有连续的 RGBA 像素内存。
#include <vector>

// 应用层命名空间：后台服务、视频帧与显示策略均位于此。
namespace RoboGo::app {

/**
 * @brief 一帧可上传的 RGBA 图像及其时间信息。
 * @note 该结构可移动；移动后源对象不应再作为有效帧使用。
 *       析构只会释放 vector 内存，不会自动把缓冲归还 VideoFrameConverter 帧池。
 */
struct VideoFrame {
    /**
     * @brief 连续的 RGBA 像素数据，按行紧密排列，无额外行填充。
     * @note 缓冲通常由帧池复用；持有期间调用方可以读写，移交或回收后不得继续访问。
     */
    std::vector<uint8_t> buffer;
    /**
     * @brief 图像宽度，单位为像素；默认 0。
     * @note AcquireFrame/Convert 会依据源帧写入实际宽度。
     */
    int width = 0;
    /**
     * @brief 图像高度，单位为像素；默认 0。
     * @note AcquireFrame/Convert 会依据源帧写入实际高度。
     */
    int height = 0;
    /**
     * @brief 对应压缩 AU 重组完成时刻，用于端到端帧龄统计。
     * @note 由真实 UDP 帧回调在转换成功后写入；默认构造为 epoch 时间点（不是 optional 空值），
     *       合成帧不额外设置。
     */
    std::chrono::steady_clock::time_point reassembled_at{};
};

}  // namespace RoboGo::app
