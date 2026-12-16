// background_services.hpp：后台服务（IO 线程 / MQTT / UDP 视频 / 串口手柄）。
// 职责：持有并汇总 MQTT、UDP 视频、可选串口与合成视频源，向主线程提供消息和最新 RGBA 帧。
// 线程模型：主线程调用 ProcessMessages/TakeLatestVideoFrame/ReleaseUdpVideoFrame 及状态查询；
//   MQTT 与串口回调在 Asio IO 线程执行，只做入队或输入处理；UDP 收包使用独立 video_io_context_，
//   解码与转换在视频解码线程执行；--video-test 时另有一个自测生产线程。
// 关键不变量：后台回调不直接写主线程 State；跨线程数据分别经 MQTT 队列、视频帧队列和原子开关传递。
//   TakeLatestVideoFrame 返回的帧已脱离队列，主线程用完必须 ReleaseUdpVideoFrame 恰好一次。
//   Stop 负责停服并 join 线程，必须在对象析构前完成，且调用方须先停止可能访问 MQTT/图形资源的其他线程。
// 上下游：上游为 RunApplication/主循环，下游为 MqttClient、VideoStreamManager、SerialController 与帧队列。

#pragma once

// 预编译头：标准库、平台及常用项目声明。
#include <pch.hpp>

// LaunchOptions 与视频帧等应用层公共类型。
#include "app/application_types.hpp"

// std::optional：无新视频帧时以空值返回。
#include <optional>

// State 仅以引用出现在接口中，无需在此暴露完整定义。
struct State;

// IO 层命名空间：这里只前置声明 MqttClient，具体定义由实现文件引入。
namespace RoboGo::io {
// MQTT 客户端仅以引用返回，前置声明避免暴露其头文件依赖。
class MqttClient;
}

// 应用层命名空间：后台服务门面属于应用编排层，不向 UI 暴露 Asio/FFmpeg 细节。
namespace RoboGo::app {

/**
 * @brief 后台网络、视频与串口服务的生命周期及主线程访问门面。
 * @note 使用 pimpl 隐藏 Asio、FFmpeg 相关实现和线程成员；对象不可拷贝。
 *       构造后由主线程驱动消息与视频消费，析构或显式 Stop 时统一回收后台线程。
 */
class BackgroundServices {
// 公共接口区：主线程通过这些方法驱动消息、视频、状态查询与关闭流程。
public:
    /**
     * @brief 按启动选项创建 MQTT/UDP/串口服务并启动相应 IO/工作线程。
     * @param options 已解析的启动参数；空串口名等选项表示不启用对应输入。
     * @note 具体组件在 Impl 构造函数及初始化列表中装配；视频解码器不可用时由视频组件记录并降级，
     *       其他构造或启动错误是否继续传播取决于对应组件的实现。
     */
    explicit BackgroundServices(const LaunchOptions &options);

    /**
     * @brief 停止全部服务并回收线程。
     * @note 内部调用幂等 Stop；若已显式停止，不会重复执行停止流程。
     */
    ~BackgroundServices();

    /// @brief 禁止拷贝：对象独占线程、socket、客户端及其他不可复制资源。
    BackgroundServices(const BackgroundServices &) = delete;
    /// @brief 禁止拷贝赋值：理由同拷贝构造。
    BackgroundServices &operator=(const BackgroundServices &) = delete;

    /**
     * @brief 获取 MQTT 客户端，供主线程发布指令和查询连接状态。
     * @return 客户端引用，有效期截至本后台服务 Stop/析构。
     * @note 不应把该引用交给在 Stop 后仍可能运行的线程；调用方需保证使用期仍处于启动状态。
     */
    RoboGo::io::MqttClient &mqtt_client();

    /**
     * @brief 设置 UDP 视频是否按 180° 显示。
     * @param enabled true 表示翻转显示，false 表示正常方向。
     * @note 只修改绘制 UV 使用的原子开关，不旋转或复制像素；后续读取该开关的绘制生效。
     */
    void SetUdpVideoInverted(bool enabled);

    /**
     * @brief 查询 UDP 视频是否按 180° 显示。
     * @return true 表示显示方向翻转；false 表示正常方向。
     * @note 原子宽松读取，可由 UI/主线程调用。
     */
    [[nodiscard]] bool IsUdpVideoInverted() const;

    /**
     * @brief 按每帧预算消费已到达的 MQTT 消息并写入 State。
     * @param state 主线程全局状态，由消息分发函数更新。
     * @note 必须由主线程调用；实现先取队列统计，再 Drain 最多配置的条数，逐条解析分发，最后记录统计。
     *       超出本次消费预算的消息仍留在有界队列中，由后续帧继续处理。
     */
    void ProcessMessages(State &state);

    /**
     * @brief 取出最新一帧 UDP/合成视频，并丢弃队列中更旧的待显示帧。
     * @return 有帧时返回持有像素缓冲的 optional；队列为空时返回 nullopt。
     * @note 由主线程调用。旧帧在 TakeLatest 内回收；返回帧的所有权转交给调用方，
     *       无论上传成功、跳过或失败，之后都必须调用 ReleaseUdpVideoFrame。
     */
    std::optional<VideoFrame> TakeLatestVideoFrame();

    /**
     * @brief 将主线程用完的视频帧缓冲归还帧池。
     * @param frame 由 TakeLatestVideoFrame 取得的帧，以右值移动传入。
     * @note 必须且只能对每个已取出的帧调用一次；调用后不得继续访问 frame。
     *       未归还会增加池外借出数量并导致后续重新分配，重复归还会破坏借出计数。
     */
    void ReleaseUdpVideoFrame(VideoFrame &&frame);

    /**
     * @brief 查询 UDP 视频队列当前近似积压帧数。
     * @return 供性能面板显示的近似深度；不是严格同步的瞬时精确值。
     */
    [[nodiscard]] int UdpVideoQueueDepth() const;

    /**
     * @brief 查询视频帧池当前借出、尚未归还的缓冲数。
     * @return 原子计数快照，供性能面板观察帧是否泄漏。
     */
    [[nodiscard]] int VideoPoolInUse() const;

    /**
     * @brief 停止所有后台线程与服务，可重复调用。
     * @note 实际顺序为解绑指令门面、停止并 join 合成视频源、停串口、停止 MQTT 队列与客户端、
     *       停视频接收/解码、停止并 join 视频 IO，最后停止并 join MQTT/串口 IO。
     *       调用前应先停止其他仍会使用 MQTT 客户端或图形资源的工作线程。
     */
    void Stop();

// 私有实现区：pimpl 隔离第三方头文件，外部不能直接访问线程、队列和解码器。
private:
    /// @brief 内部实现类型，完整定义位于 background_services.cpp。
    struct Impl;
    /// @brief 独占后台实现，延长外部头文件的编译隔离边界。
    std::unique_ptr<Impl> impl_;
};

}  // namespace RoboGo::app
