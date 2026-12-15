// perf_panel.cpp：F12 视频全链路性能浮层——网络、重组、解码、显示四区。
//
// 数据来源：app::perf::Snapshot() 的一次性只读快照（原子计数 + 分位统计），绘制期间不推进速率窗口。
// 布局：宽 390*scale，贴主视口左侧 (12*s, 12% + 12*s)；高度受限，超出时窗口内滚动。
// 调用时机：主窗口每帧 UI 线程调用；F12 显隐由 app::perf::ToggleVisible 维护，本文件不处理按键。
#include "imgui.h"
#include "imgui_internal.h"

#include "perf_panel.hpp"
#include "app/perf_stats.hpp"

#include <cstdarg>

namespace RoboGo::panel {
namespace {

// 耗时着色：<2ms 绿、<5ms 琥珀、其余红；用于解码/转换/上传的即时值。
ImVec4 ColorForMilliseconds(const double milliseconds) {
    if (milliseconds < 2.0) return ImVec4(0.45f, 0.85f, 0.54f, 1.0f);
    if (milliseconds < 5.0) return ImVec4(0.95f, 0.78f, 0.35f, 1.0f);
    return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
}

// UDP/MQTT 队列压力配色：未超阈值保持中性灰，超过告警线为琥珀，达到严重线为红色。
// 仅用于 F12 显示，不参与丢帧、限流或回池逻辑。
ImVec4 ColorForPressure(const int value, const int warning_threshold, const int critical_threshold) {
    if (value >= critical_threshold) return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
    if (value > warning_threshold) return ImVec4(0.95f, 0.78f, 0.35f, 1.0f);
    return ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
}

// 分区标题：一条分隔线 + 蓝色标题，把浮层切成四段。
void Section(const char *title) {
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "%s", title);
}

/**
 * @brief 两列文本行：左侧灰色标签，右侧从 140*scale 起排格式化数值。
 * @param format printf 风格格式串，后接可变参数。
 * @note 用固定列位而非 SameLine(0)，保证所有行数值纵向对齐。
 */
void ValueRow(const char *label, const char *format, ...) {
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(140.0f * ImGui::GetScale());
    va_list args;
    va_start(args, format);
    ImGui::TextV(format, args);
    va_end(args);
}

// 带数值颜色的两列行：用于队列积压等需要就地告警的指标，标签仍保持灰色。
void ValueRowColored(const char *label, const ImVec4 &value_color, const char *format, ...) {
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(140.0f * ImGui::GetScale());
    va_list args;
    va_start(args, format);
    ImGui::TextColoredV(value_color, format, args);
    va_end(args);
}

// 异常计数行：数值 >0 用琥珀色提示（坏包/丢帧等），为 0 保持中性灰。
void ErrorRow(const char *label, const std::uint64_t value) {
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(140.0f * ImGui::GetScale());
    const ImVec4 color = value > 0 ? ImVec4(0.95f, 0.78f, 0.35f, 1.0f)
                                   : ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
    ImGui::TextColored(color, "%llu", static_cast<unsigned long long>(value));
}

}  // namespace

/**
 * @brief F12 性能浮层入口：读一次快照后按网络/重组/解码/显示四区顺序绘制。
 * @note 只读快照，无副作用；显隐开关由 app::perf::IsVisible 决定。
 * @note 窗口 NoDecoration/NoMove/AlwaysAutoResize，并用 SetNextWindowSizeConstraints 锁死宽度，
 *       避免内容长短变化导致面板横向跳动。
 */
void ShowPerformancePanel() {
    // 隐藏期间也更新显隐状态：下次打开时只重新开始“持续高占用”计时，
    // 不会沿用关闭前的时间戳；该状态与渲染帧间隔无关，低帧率下仍能累计告警时长。
    static bool panel_was_visible = false;
    if (!app::perf::IsVisible()) {
        panel_was_visible = false;
        return;
    }
    const bool just_opened = !panel_was_visible;
    panel_was_visible = true;

    // 整帧只取一次快照：面板绘制期间速率窗口不推进，各行数值互相自洽。
    const app::perf::Metrics m = app::perf::Snapshot();
    const float scale = ImGui::GetScale();
    const float panel_width = 390.0f * scale;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const ImVec2 panel_pos(12.0f * scale, viewport->Size.y * 0.12f + 12.0f * scale);
    const float available_height = viewport->Size.y - panel_pos.y - 12.0f * scale;

    ImGui::SetNextWindowPos(panel_pos, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(
            ImVec2(panel_width, 0.0f),
            ImVec2(panel_width, available_height > 1.0f ? available_height : 1.0f));
    // 背景必须完全不透明：HUD 各窗口本身是半透明的，若浮层背景透明，下方文字会与数值混在一起。
    const ImVec4 overlay_background = ImVec4(0.043f, 0.063f, 0.094f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, overlay_background);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.16f));
    // 性能行数量较多：仅压缩本浮层的行距与内边距，避免 800px 高度下底部指标超出屏幕。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 8.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 1.5f * scale));

    // 注意：这里绝不能带 ImGuiWindowFlags_NoBringToFrontOnFocus。
    // ImGui 对带该标志的窗口会 push_front 到窗口列表最底层，结果是浮层被 HUD/登录页压在下面，
    // 表现为背景"透明"、文字互相重叠。浮层最后创建 + 普通窗口顺序即可稳定盖住先画的界面。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##performance_overlay", nullptr, flags)) {
        // 标题行附带 codec 与可用性，一眼看出当前是硬解/软解以及是否降级。
        ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "视频链路  F12 关闭");
        ImGui::SameLine();
        ImGui::TextDisabled("codec=%s/%s%s", video::ToString(m.codec_mode),
                            video::ToString(m.codec),
                            m.decoder_available ? "" : " unavailable");

        Section("网络  UDP");
        ValueRow("收包 pps", "1s %.1f  5s %.1f", m.packet_rate_1s, m.packet_rate_5s);
        ValueRow("吞吐 Mbps", "1s %.2f  5s %.2f", m.rx_mbps_1s, m.rx_mbps_5s);
        ValueRow("累计包/字节", "%llu / %.2f MiB",
                 static_cast<unsigned long long>(m.packets),
                 static_cast<double>(m.bytes) / (1024.0 * 1024.0));
        ValueRow("收包处理", "%.3f ms", m.packet_handle_ms);
        // 当前积压超过 50 琥珀、达到 100 红色；峰值仍保留原始历史值便于赛后追查。
        ValueRowColored("MQTT 队列", ColorForPressure(m.mqtt_queue, 50, 100),
                        "当前 %d  峰值 %d", m.mqtt_queue, m.mqtt_queue_max);
        ValueRow("MQTT 合并/背压", "%llu / %llu  停止 %llu",
                 static_cast<unsigned long long>(m.mqtt_merged),
                 static_cast<unsigned long long>(m.mqtt_backpressure),
                 static_cast<unsigned long long>(m.mqtt_stopped));
        ErrorRow("坏包", m.bad_packets);
        ImGui::SameLine();
        ImGui::TextDisabled("队列丢弃 %llu",
                            static_cast<unsigned long long>(m.queue_dropped_packets));

        Section("重组  shards");
        ValueRow("完整帧 fps", "1s %.1f  5s %.1f", m.rx_fps_1s, m.rx_fps_5s);
        ValueRow("完整帧", "%llu", static_cast<unsigned long long>(m.complete_frames));
        ErrorRow("放弃帧", m.abandoned_frames);
        ImGui::SameLine();
        ImGui::TextDisabled("缺口 %llu", static_cast<unsigned long long>(m.frame_gaps));
        ErrorRow("重复分片", m.duplicate_shards);
        ValueRow("分片池", "命中 %llu / 新建 %llu",
                 static_cast<unsigned long long>(m.pool_hits),
                 static_cast<unsigned long long>(m.pool_misses));
        ValueRow("大包分配", "%llu",
                 static_cast<unsigned long long>(m.large_packet_allocations));

        Section("解码  codec");
        ValueRow("解码 fps", "1s %.1f  5s %.1f", m.decode_fps_1s, m.decode_fps_5s);
        // 手写的两列行：数值列同样从 104*scale 起排，与 ValueRow/ErrorRow 对齐。
        ImGui::TextDisabled("解码耗时");
        ImGui::SameLine(104.0f * scale);
        ImGui::TextColored(ColorForMilliseconds(m.decode_ms), "%.2f ms", m.decode_ms);
        ValueRow("解码 P95/P99", "%.2f / %.2f ms", m.decode_p95, m.decode_p99);
        ValueRow("解码帧/延迟", "%llu / %.1f ms",
                 static_cast<unsigned long long>(m.decoded_frames), m.decode_latency_ms);
        ErrorRow("解码错误", m.decode_errors);
        ImGui::SameLine();
        ImGui::TextDisabled("等关键帧 %llu",
                            static_cast<unsigned long long>(m.keyframe_waits));
        ValueRow("解码器重置", "%llu  %s", static_cast<unsigned long long>(m.decoder_resets),
                 m.waiting_keyframe ? "等待恢复点" : "运行中");

        Section("显示  RGBA");
        ValueRow("显示 fps", "1s %.1f  5s %.1f", m.display_fps_1s, m.display_fps_5s);
        ValueRow("端到端帧龄", "%.1f ms", m.frame_age_ms);
        ValueRow("提前丢/上传跳/提交", "%llu / %llu / %llu",
                 static_cast<unsigned long long>(m.preconvert_dropped),
                 static_cast<unsigned long long>(m.upload_skipped),
                 static_cast<unsigned long long>(m.upload_submits));
        ImGui::TextDisabled("零拷贝 %s", m.zero_copy_status.c_str());
        ValueRow("分辨率", "%d x %d", m.video_width, m.video_height);
        // UDP 队列上限为 4：大于 2 说明消费跟不上，达到 4 时旧帧开始被淘汰，用红色提示。
        ValueRowColored("UDP 队列", ColorForPressure(m.udp_queue, 2, 4),
                        "%d / 上限 4", m.udp_queue);
        // 帧池瞬时超过 4 可能是解码与上传并行造成的正常峰值；连续高占用超过 1 秒才变色，
        // 持续 3 秒升级为红色，避免单帧抖动造成误报。计时仅在面板可见时连续进行。
        double pool_high_seconds = 0.0;
        ImVec4 pool_color = ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
        {
            static double high_since = -1.0;
            const double now_seconds = ImGui::GetTime();
            // 面板重新打开后重新计时，避免把上一次可见时的高占用状态跨关闭延续。
            if (just_opened) high_since = -1.0;
            if (m.video_pool_in_use > 4) {
                if (high_since < 0.0) high_since = now_seconds;
                pool_high_seconds = now_seconds - high_since;
                if (pool_high_seconds >= 3.0) {
                    pool_color = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
                } else if (pool_high_seconds >= 1.0) {
                    pool_color = ImVec4(0.95f, 0.78f, 0.35f, 1.0f);
                }
            } else {
                high_since = -1.0;
            }
        }
        ValueRowColored("帧池占用", pool_color, "%d 已借出%s", m.video_pool_in_use,
                        pool_high_seconds >= 1.0 ? "  持续偏高" : "");
        // 转换/上传两项并排显示：共用一条标签，各自按耗时着色。
        ImGui::TextDisabled("转换/上传");
        ImGui::SameLine(104.0f * scale);
        ImGui::TextColored(ColorForMilliseconds(m.convert_ms), "%.2f", m.convert_ms);
        ImGui::SameLine();
        ImGui::TextColored(ColorForMilliseconds(m.upload_ms), "/ %.2f ms", m.upload_ms);
        ValueRow("转换 P95/P99", "%.2f / %.2f ms", m.convert_p95, m.convert_p99);
        ValueRow("上传 P95/P99", "%.2f / %.2f ms", m.upload_p95, m.upload_p99);
        ErrorRow("显示丢帧", m.recent_drops);
        ImGui::SameLine();
        ImGui::TextDisabled("累计 %llu", static_cast<unsigned long long>(m.dropped_frames));

        ImGui::Separator();
        // 旧口径由整帧 EMA 反推，保留用于和历史截图对比；实测值以 RenderFrame 调用计数为准。
        ValueRow("渲染 fps(EMA)", "%.1f", m.fps);
        ValueRow("实测渲染 fps", "1s %.1f  5s %.1f", m.render_fps_1s, m.render_fps_5s);
        // 标签写明 EMA：这里的"平均"是指数滑动平均（α=0.15），不是 256 帧算术平均。
        ValueRow("界面 平均(EMA)", "%.2f / P95 %.2f ms", m.ui_ms, m.ui_p95);
        // 整帧含 Present/垂直同步等待；主线程 CPU 截至 ImGui::Render，两者差值就是 GPU/显示等待。
        ValueRow("整帧 平均(EMA)", "%.2f / P95 %.2f ms", m.frame_ms, m.frame_p95);
        ValueRow("主线程 CPU", "%.2f / P95 %.2f ms", m.main_cpu_ms, m.main_cpu_p95);
        ValueRow("GPU 上/渲 ms",
                 m.gpu_upload_ms >= 0.0 && m.gpu_render_ms >= 0.0 ? "%.2f / %.2f" : "部分未就绪",
                 m.gpu_upload_ms, m.gpu_render_ms);
        ValueRow("呈现", "%s  图像 %u", m.present_mode.c_str(), m.swapchain_images);
        // 该值由两个 EMA 相减得到，可能混入调度、GPU 完成与窗口系统等待，不能当作精确 Present 耗时。
        ValueRow("Present 等待", "约 %.2f ms（近似）", m.present_wait_ms);
        // 统一解释两个统计口径，避免把"平均"误读成算术平均；字体不含 α 字形，这里写“系数”。
        ImGui::TextDisabled("平均=EMA(系数0.15)  P95=最近256帧");
        ImGui::TextDisabled("Present=整帧-主线程CPU（近似）");
        ImGui::TextDisabled("告警：UDP>2  MQTT>50  帧池>4（持续1s）");
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

}  // namespace RoboGo::panel
