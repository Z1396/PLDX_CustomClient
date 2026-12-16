#pragma once
// 全局预编译头：只保留高频、稳定的 STL 与 spdlog。
// 第三方重头(boost/asio、async_mqtt、protobuf、FFmpeg、stb、readerwriterqueue、
// GLFW/Vulkan、ImGui 及后端)已按模块显式 include 到各源文件，
// 见源码中的 [pch-split] 标记。这样单 TU 的 preamble 明显变小，IDE 解析/跳转更快。
// this remove unused-includes warning in clangd
// see: https://github.com/include-what-you-use/include-what-you-use/blob/master/docs/IWYUPragmas.md#iwyu-pragma-begin_exportsend_exports
// IWYU pragma: begin_exports
// STL：集中包含项目常用的标准库头文件(容器、算法、并发、字符串、时间、文件系统、类型工具等)，
//      通过预编译头一次编译后供所有 .cpp 复用，显著加速整体编译。
// STL
// std::max/min/sort/fill 等通用算法。
#include <algorithm>
// std::array：固定长度、栈上分配的数组。
#include <array>
// std::atomic：跨线程原子状态与计数。
#include <atomic>
// std::bitset：固定位数的状态集合。
#include <bitset>
// std::chrono：帧时间、超时、速率窗口与日志时间。
#include <chrono>
// std::isfinite、std::round、浮点运算等数学函数。
#include <cmath>
// std::size_t、std::ptrdiff_t 等基础尺寸类型。
#include <cstddef>
// std::condition_variable：MQTT 队列背压与线程唤醒。
#include <condition_variable>
// uint8_t/uint16_t/uint32_t/uint64_t：协议字段与像素格式。
#include <cstdint>
// std::getenv、std::strtol 等 C 运行时转换/环境接口。
#include <cstdlib>
// std::memcpy、std::memset：像素缓冲与协议字节操作。
#include <cstring>
// std::time_t、std::tm：日志与本地时间格式化。
#include <ctime>
// std::deque：双端队列与历史样本容器。
#include <deque>
// std::filesystem：配置路径、资源路径和指标文件轮转。
#include <filesystem>
// std::ifstream/ofstream：配置、参数集与指标文件读写。
#include <fstream>
// std::function：输入捕获回调和事件处理器。
#include <functional>
// std::setw/std::setfill 等格式化工具。
#include <iomanip>
// std::initializer_list：聚合初始化与参数列表。
#include <initializer_list>
// std::numeric_limits：整数范围与极值。
#include <limits>
// std::map：有序映射与按 key 索引的状态。
#include <map>
// std::unique_ptr/shared_ptr：服务、解码器与平台对象所有权。
#include <memory>
// std::mutex/lock_guard/unique_lock：队列、状态与统计数据保护。
#include <mutex>
// std::optional：可能无值的返回结果（无新帧、查询未就绪等）。
#include <optional>
// std::ostringstream：日志与文本拼接。
#include <sstream>
// std::span：连续字节/像素内存的非拥有视图。
#include <span>
// std::invalid_argument/runtime_error：配置与初始化异常。
#include <stdexcept>
// std::string：topic、payload、路径与界面文本。
#include <string>
// std::string_view：不复制的字符串参数与解析切片。
#include <string_view>
// std::thread：后台服务、解码、上报和指标写入线程。
#include <thread>
// 类型萃取：模板解析、枚举映射与静态断言。
#include <type_traits>
// std::unordered_map：topic 索引、消息元数据等哈希表。
#include <unordered_map>
// std::move/std::forward/std::swap：所有权转移与 UV/数值交换。
#include <utility>
// std::variant：多类型状态或事件表示。
#include <variant>
// std::vector：消息批量结果、像素缓冲和协议字节数组。
#include <vector>
// spdlog：高性能日志库，提供异步日志、文件与控制台 sink。
// spdlog
// 异步日志队列与线程池初始化。
#include <spdlog/async.h>
// 异步 logger 类型。
#include <spdlog/async_logger.h>
// 基础文件 sink：按启动时间或固定路径写日志。
#include <spdlog/sinks/basic_file_sink.h>
// 带颜色的标准输出 sink。
#include <spdlog/sinks/stdout_color_sinks.h>
// SPDLOG_INFO/WARN/ERROR 等宏与全局 logger。
#include <spdlog/spdlog.h>
// 下列宏是纯 #define（零预处理体积），保留在 PCH 中可保证在所有 TU 里最先生效，
// 避免各模块 include 顺序不同导致 API/实现差异。
// 禁止 Boost.Asio 使用已废弃接口，强制现代 completion token 写法。
#ifndef BOOST_ASIO_NO_DEPRECATED
#define BOOST_ASIO_NO_DEPRECATED
#endif
// stb_image 只编译 PNG 解码，避免引入未使用的 JPEG 等格式实现。
#ifndef STBI_ONLY_PNG
#define STBI_ONLY_PNG
#endif
// 让 GLFW 头文件自动包含 Vulkan 声明，所有平台代码共享同一配置。
#ifndef GLFW_INCLUDE_VULKAN
#define GLFW_INCLUDE_VULKAN
#endif

// IWYU pragma: end_exports
