// video_frame.hpp：已转换 RGBA 视频帧的轻量数据定义，不依赖 UI/协议/FFmpeg。
#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

namespace RoboGo::app {

struct VideoFrame {
    // 连续的 RGBA 像素数据（宽×高×4 字节），由帧池复用。
    std::vector<uint8_t> buffer;
    int width = 0;
    int height = 0;
    // 对应压缩 AU 重组完成时刻，用于端到端帧龄统计。
    std::chrono::steady_clock::time_point reassembled_at{};
};

}  // namespace RoboGo::app
