// perf_panel.cpp：F12 视频全链路性能浮层——网络、重组、解码、显示四区。
#include "imgui.h"
#include "imgui_internal.h"

#include "perf_panel.hpp"
#include "app/perf_stats.hpp"
namespace RoboGo::panel {
namespace {

ImVec4 ColorForMilliseconds(const double milliseconds) {
    if (milliseconds < 2.0) return ImVec4(0.45f, 0.85f, 0.54f, 1.0f);
    if (milliseconds < 5.0) return ImVec4(0.95f, 0.78f, 0.35f, 1.0f);
    return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
}

void Section(const char *title) {
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "%s", title);
}

void ValueRow(const char *label, const char *format, ...) {
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(104.0f * ImGui::GetScale());
    va_list args;
    va_start(args, format);
    ImGui::TextV(format, args);
    va_end(args);
}

void ErrorRow(const char *label, const std::uint64_t value) {
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(104.0f * ImGui::GetScale());
    const ImVec4 color = value > 0 ? ImVec4(0.95f, 0.78f, 0.35f, 1.0f)
                                   : ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
    ImGui::TextColored(color, "%llu", static_cast<unsigned long long>(value));
}

}  // namespace

void ShowPerformancePanel() {
    if (!app::perf::IsVisible()) return;

    const app::perf::Metrics m = app::perf::Snapshot();
    const float scale = ImGui::GetScale();
    const float panel_width = 350.0f * scale;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(ImVec2(12.0f * scale, viewport->Size.y * 0.12f + 12.0f * scale),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(panel_width, 0.0f), ImVec2(panel_width, 10000.0f));
    ImGui::SetNextWindowBgAlpha(0.97f);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus
                                   | ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##performance_overlay", nullptr, flags)) {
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
        ValueRow("MQTT 队列", "当前 %d  峰值 %d", m.mqtt_queue, m.mqtt_queue_max);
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
        ValueRow("分辨率", "%d x %d  队列 %d", m.video_width, m.video_height, m.udp_queue);
        ValueRow("帧池占用", "%d 已借出", m.video_pool_in_use);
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
        ValueRow("渲染 fps", "%.1f", m.fps);
        ValueRow("界面 平均/P95", "%.2f / %.2f ms", m.ui_ms, m.ui_p95);
        // 整帧含 Present/垂直同步等待；主线程 CPU 截至 ImGui::Render，两者差值就是 GPU/显示等待。
        ValueRow("整帧 平均/P95", "%.2f / %.2f ms", m.frame_ms, m.frame_p95);
        ValueRow("主线程 CPU", "%.2f / P95 %.2f ms", m.main_cpu_ms, m.main_cpu_p95);
    }
    ImGui::End();
}

}  // namespace RoboGo::panel
