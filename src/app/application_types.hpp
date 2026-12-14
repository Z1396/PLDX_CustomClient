// 头文件包含守卫：防止重复包含
#pragma once
// 说明：本头只放纯数据结构与轻量内联判断，不引入任何实现依赖，便于各层共享。

// 预编译头(PCH)：集中包含常用标准库与第三方库(std::string/vector、ImGui 类型等)
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
// 雷达线上格式（nested/flat）配置
#include "protocol/radar_wire.hpp"
#include "video/video_types.hpp"
// FFmpeg 为 C 接口，需按 C 链接方式包含
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}
// [/pch-split]

// 应用层公共数据结构：定义视频帧、UI 日志、纹理槽/视图及启动参数等类型。
// 进入应用层命名空间
namespace RoboGo::app {

// 视频帧：承载一帧已解码为 RGBA 的像素数据及其尺寸，用于纹理上传。
// 视频帧结构：后台线程写入，经无锁队列移动语义交给 UI 线程消费
struct VideoFrame {
    // 连续的 RGBA 像素数据(宽*高*4 字节)
    std::vector<uint8_t> buffer;
    // 帧宽度(像素)
    int width = 0;
    // 帧高度(像素)
    int height = 0;
    // 对应压缩 AU 重组完成时刻（帧龄统计）
    std::chrono::steady_clock::time_point reassembled_at{};
};

// UI 日志消息：由后台线程产生、供界面日志面板显示、带类型标记的文本内容。
// 单条待显示的日志：由后台线程产生，供日志面板显示
struct UiLogMessage {
    // 日志类型/级别(0 普通，1 警告，2 错误等，语义由调用方约定)
    int type = 0;
    // 日志文本内容
    std::string text;
};

// 纹理槽位：标识不同用途的 GPU 纹理，供平台后端按槽上传与取用。
// 用 enum class 限定作用域，避免与其它枚举的枚举项重名
enum class TextureSlot {
    // 来自 UDP 图传的视频纹理
    UdpVideo,
    // 内嵌小地图背景纹理
    MiniMap,
    // 小地图地形分层叠加层（带 alpha，按 M 键开关）
    MiniMapTerrain,
};

// 纹理视图：封装某纹理槽对应的纹理句柄与尺寸，供渲染时引用。
// 每帧从平台后端取出一次的快照，供绘制代码读取
struct TextureView {
    // 平台后端提供的纹理引用句柄
    ImTextureRef texture_ref;
    // 纹理的像素尺寸
    ImVec2 size = ImVec2(0.0f, 0.0f);

    // 判断纹理视图是否可用：句柄有效且宽高均大于 0。
    // const 成员函数：只读查询，不改变视图内容
    [[nodiscard]] bool IsReady() const {
        // 句柄必须不是"无效纹理"这个哨兵值
        return texture_ref.GetTexID() != ImTextureID_Invalid
               // 宽度必须为正，否则无法采样
               && size.x > 0.0f
               // 高度必须为正，三者同时成立才算就绪
               && size.y > 0.0f;
    }
};

// 启动选项：汇总命令行解析出的运行参数与解析后的网络端点。
// 原始字符串参数与解析结果并存，便于日志打印时对照排查
struct LaunchOptions {
    // 原始 MQTT 服务器地址(形如 tcp://host:port；也接受不带前缀的 host:port)
    std::string mqtt_server;
    // 原始 UDP 视频端口字符串
    std::string video_port;
    // 解析出的 MQTT 主机地址
    std::string mqtt_host;
    // 解析出的 MQTT 端口字符串
    std::string mqtt_port;
    // 解析出的 UDP 视频端口(整数)
    int parsed_video_port = 0;
    // 是否将 UDP 视频按 180° 方向显示（绘制时 UV 翻转）
    bool invert_udp_video = false;
    // 网络抓包档位(off/mqtt/all)，默认只抓 MQTT
    std::string capture_mode = "mqtt";
    // 是否启用合成视频源(--video-test)：没有图传时可用来验证渲染/上传链路
    bool video_test = false;
    // 下行订阅 QoS：true=QoS1(默认)，false=QoS0 回退(--mqtt-qos0)
    bool mqtt_subscribe_qos1 = true;
    // --video-codec hevc|h264|jpeg|auto
    video::CodecMode video_codec_mode = video::CodecMode::Hevc;
    // --video-threads N：软解线程数，0=自动（核数一半，2~4）
    int video_threads = 0;
    // 是否注入内嵌/外部 HEVC VPS/SPS/PPS；--no-hevc-param-sets 关闭
    bool hevc_param_sets = true;
    // --hevc-param-sets <Annex-B 文件>，空则使用内嵌 94B 兜底
    std::string hevc_param_sets_file;
    // --radar-wire-format nested|flat
    protocol::RadarWireFormat radar_wire_format = protocol::RadarWireFormat::Nested;
    // 命令行是否显式指定（用于启动后持久化）
    bool radar_wire_format_explicit = false;

    // 外接 RS232 手柄：2027 规则已取消「自定义控制器」类别，操作间也不再提供 RS232 口，
    // 它只能作为自定义终端自己的输入外设（手柄 RS232 → USB 转串口 → 本机 COM 口）。
    // 串口设备名(Linux 形如 /dev/ttyUSB0)；空表示不启用
    std::string serial_port;
    // 串口波特率(旧控制器固件默认 115200，8N1 无流控)
    int serial_baud = 115200;
    // 只把收到的帧按十六进制写日志(--serial-raw)：用于反推自家固件的载荷布局
    bool serial_raw = false;
    // 摇杆满杆时每秒注入的鼠标像素数(灵敏度=1 时)，--serial-scale 可调
    float serial_scale = 900.0f;
};

}  // namespace RoboGo::app
