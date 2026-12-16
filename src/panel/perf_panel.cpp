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
namespace {  // 本文件的实现细节放在匿名命名空间，避免污染 RoboGo::panel 的外部符号。

// 耗时着色：<2ms 绿、<5ms 琥珀、其余红；用于解码/转换/上传的即时值。
ImVec4 ColorForMilliseconds(const double milliseconds) {
    if (milliseconds < 2.0) return ImVec4(0.45f, 0.85f, 0.54f, 1.0f);  // 小于 2ms 视为低耗时，使用绿色。
    if (milliseconds < 5.0) return ImVec4(0.95f, 0.78f, 0.35f, 1.0f);  // 2~5ms 视为需要关注，使用琥珀色。
    return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);  // 达到 5ms 或更高使用红色；该阈值只影响显示颜色。
}

// UDP/MQTT 队列压力配色：未超阈值保持中性灰，超过告警线为琥珀，达到严重线为红色。
// 仅用于 F12 显示，不参与丢帧、限流或回池逻辑。
ImVec4 ColorForPressure(const int value, const int warning_threshold, const int critical_threshold) {
    if (value >= critical_threshold) return ImVec4(0.95f, 0.42f, 0.42f, 1.0f);  // 达到严重阈值优先显示红色。
    if (value > warning_threshold) return ImVec4(0.95f, 0.78f, 0.35f, 1.0f);  // 超过告警阈值但未达严重值时显示琥珀色；注意此处是严格大于。
    return ImVec4(0.72f, 0.75f, 0.80f, 1.0f);  // 未超告警线时返回中性灰。
}

// 分区标题：一条分隔线 + 蓝色标题，把浮层切成四段。
void Section(const char *title) {
    ImGui::Separator();  // 分区前先画分隔线，与上一段指标区分。
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "%s", title);  // 使用浅蓝色绘制分区标题，%s 配合 title 按纯文本输出。
}

/**
 * @brief 两列文本行：左侧灰色标签，右侧从 140*scale 起排格式化数值。
 * @param format printf 风格格式串，后接可变参数。
 * @note 用固定列位而非 SameLine(0)，保证所有行数值纵向对齐。
 */
void ValueRow(const char *label, const char *format, ...) {
    ImGui::TextDisabled("%s", label);  // 左侧标签使用禁用文字色（灰色）。
    ImGui::SameLine(140.0f * ImGui::GetScale());  // 数值列从窗口内容起点加 140*scale 处开始，保证跨行对齐。
    va_list args;  // 声明可变参数列表，承接 format 之后的数值参数。
    va_start(args, format);  // 让 args 从 format 之后开始读取。
    ImGui::TextV(format, args);  // 用 ImGui 的 vprintf 版本绘制格式化数值，避免二次缓冲区拷贝。
    va_end(args);  // 清理可变参数列表，必须与 va_start 配对。
}

// 带数值颜色的两列行：用于队列积压等需要就地告警的指标，标签仍保持灰色。
void ValueRowColored(const char *label, const ImVec4 &value_color, const char *format, ...) {
    ImGui::TextDisabled("%s", label);  // 灰色标签与 ValueRow 保持一致。
    ImGui::SameLine(140.0f * ImGui::GetScale());  // 同样使用 140*scale 的固定数值列。
    va_list args;  // 初始化可变参数。
    va_start(args, format);  // 定位 format 后的第一个可变参数。
    ImGui::TextColoredV(value_color, format, args);  // 按指定颜色绘制格式化数值。
    va_end(args);  // 结束可变参数访问。
}

// 异常计数行：数值 >0 用琥珀色提示（坏包/丢帧等），为 0 保持中性灰。
void ErrorRow(const char *label, const std::uint64_t value) {
    ImGui::TextDisabled("%s", label);  // 异常行标签仍使用灰色。
    ImGui::SameLine(140.0f * ImGui::GetScale());  // 数值列位置与其他两列行一致。
    const ImVec4 color = value > 0 ? ImVec4(0.95f, 0.78f, 0.35f, 1.0f)  // 非零异常计数用琥珀色，零值用中性灰。
                                   : ImVec4(0.72f, 0.75f, 0.80f, 1.0f);  // 三元表达式的零值分支。
    ImGui::TextColored(color, "%llu", static_cast<unsigned long long>(value));  // uint64_t 先转 unsigned long long，再用 %llu 保证可变参数类型匹配。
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
    if (!app::perf::IsVisible()) {  // 每帧先查询 F12 可见性；隐藏时不读取快照、不创建窗口。
        panel_was_visible = false;  // 重置上一帧可见标记，下次打开可据此重新开始高占用计时。
        return;  // 隐藏时提前返回；按键切换由主循环/app::perf 负责。
    }
    const bool just_opened = !panel_was_visible;  // 上一帧不可见而本帧可见，说明是刚打开的一帧。
    panel_was_visible = true;  // 记录本帧可见，供下一帧判断是否为持续显示。

    // 整帧只取一次快照：面板绘制期间速率窗口不推进，各行数值互相自洽。
    const app::perf::Metrics m = app::perf::Snapshot();
    const float scale = ImGui::GetScale();  // DPI 缩放只影响窗口尺寸、位置、间距和固定列宽。
    const float panel_width = 390.0f * scale;  // 浮层基础宽度 390px。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();  // 取主视口，避免多显示器或窗口坐标造成定位偏差。
    const ImVec2 panel_pos(12.0f * scale, viewport->Size.y * 0.12f + 12.0f * scale);  // 左侧 12px，纵向为视口高度 12% 再加 12px。
    const float available_height = viewport->Size.y - panel_pos.y - 12.0f * scale;  // 底部同样保留 12px，得到窗口可用的最大高度。

    ImGui::SetNextWindowPos(panel_pos, ImGuiCond_Always);  // 每帧强制更新浮层位置。
    ImGui::SetNextWindowSizeConstraints(  // 约束宽度固定为 panel_width，高度从 0 到 available_height。
            ImVec2(panel_width, 0.0f),  // 最小高度 0，允许内容较少时收缩。
            ImVec2(panel_width, available_height > 1.0f ? available_height : 1.0f));  // 最大高度至少为 1px，避免极端小视口向 ImGui 传非法的 0 上界；超高时窗口滚动。
    // 背景必须完全不透明：HUD 各窗口本身是半透明的，若浮层背景透明，下方文字会与数值混在一起。
    const ImVec4 overlay_background = ImVec4(0.043f, 0.063f, 0.094f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, overlay_background);  // 压入完全不透明的深色窗口背景。
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.16f));  // 压入 16% 不透明白色边框。
    // 性能行数量较多：仅压缩本浮层的行距与内边距，避免 800px 高度下底部指标超出屏幕。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 8.0f * scale));  // 窗口内边距横向 10px、纵向 8px，均随 DPI 缩放。
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 1.5f * scale));  // 行间距横向 8px、纵向压缩到 1.5px，以容纳更多指标。

    // 注意：这里绝不能带 ImGuiWindowFlags_NoBringToFrontOnFocus。
    // ImGui 对带该标志的窗口会 push_front 到窗口列表最底层，结果是浮层被 HUD/登录页压在下面，
    // 表现为背景"透明"、文字互相重叠。浮层最后创建 + 普通窗口顺序即可稳定盖住先画的界面。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing  // 无标题栏/装饰、不随拖动移动、不保存 ini。
                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize;  // 出现时不抢焦点、不接收导航，避免影响比赛键鼠操作。
    if (ImGui::Begin("##performance_overlay", nullptr, flags)) {  // 始终自动调整内容尺寸，同时受上面的最大高度约束。
        // 标题行附带 codec 与可用性，一眼看出当前是硬解/软解以及是否降级。
        ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "视频链路  F12 关闭");
        ImGui::SameLine();  // 同一行接着显示编码信息。
        ImGui::TextDisabled("codec=%s/%s%s", video::ToString(m.codec_mode),  // 显示码流模式与实际解码器名称。
                            video::ToString(m.codec),  // decoder_available 为 false 时追加 unavailable，明确解码器不可用。
                            m.decoder_available ? "" : " unavailable");  // 结束 codec 参数列表；字符串由 video::ToString 提供。

        Section("网络  UDP");  // 网络区：UDP 收包、吞吐、MQTT 队列及解析入口异常。
        ValueRow("收包 pps", "1s %.1f  5s %.1f", m.packet_rate_1s, m.packet_rate_5s);  // pps 分别显示最近 1 秒和 5 秒窗口的 UDP 数据报速率。
        ValueRow("吞吐 Mbps", "1s %.2f  5s %.2f", m.rx_mbps_1s, m.rx_mbps_5s);  // Mbps 按 UDP 全部数据报字节（含分片头）统计，1s/5s 两个窗口。
        ValueRow("累计包/字节", "%llu / %.2f MiB",  // 累计包数与累计字节数；字节同时换算成 MiB。
                 static_cast<unsigned long long>(m.packets),  // 包计数转为 unsigned long long 以匹配 %llu。
                 static_cast<double>(m.bytes) / (1024.0 * 1024.0));  // 字节除以 1024² 转为 MiB，并转为 double 匹配 %.2f。
        ValueRow("收包处理", "%.3f ms", m.packet_handle_ms);  // 视频 IO 线程处理单个分片的平均耗时，单位毫秒。
        // 当前积压超过 50 琥珀、达到 100 红色；峰值仍保留原始历史值便于赛后追查。
        ValueRowColored("MQTT 队列", ColorForPressure(m.mqtt_queue, 50, 100),  // 当前 MQTT 下行队列深度和启动以来历史峰值。
                        "当前 %d  峰值 %d", m.mqtt_queue, m.mqtt_queue_max);  // 队列当前值超过 50 琥珀、达到 100 红色；峰值只展示不参与变色。
        ValueRow("MQTT 合并/背压", "%llu / %llu  停止 %llu",  // 依次显示可合并状态覆盖次数、队列满背压等待次数、停止拒绝次数。
                 static_cast<unsigned long long>(m.mqtt_merged),  // merged：同 topic 状态消息合并替换次数。
                 static_cast<unsigned long long>(m.mqtt_backpressure),  // backpressure：生产者因队列满发生等待的次数。
                 static_cast<unsigned long long>(m.mqtt_stopped));  // stopped：停止后入队被拒绝的次数。
        ErrorRow("坏包", m.bad_packets);  // 坏包累计数，非 0 时琥珀色提示。
        ImGui::SameLine();  // 与坏包计数同一行追加另一个指标。
        ImGui::TextDisabled("队列丢弃 %llu",  // 显示因队列满而丢弃的 UDP 包累计数。
                            static_cast<unsigned long long>(m.queue_dropped_packets));  // 转换计数器类型以匹配 printf 格式。

        Section("重组  shards");  // 重组区：完整帧、放弃帧、缺口、重复分片和缓冲池分配。
        ValueRow("完整帧 fps", "1s %.1f  5s %.1f", m.rx_fps_1s, m.rx_fps_5s);  // 完整重组帧的 1s/5s 速率，不是解码或显示 fps。
        ValueRow("完整帧", "%llu", static_cast<unsigned long long>(m.complete_frames));  // 启动以来成功重组的完整帧累计数。
        ErrorRow("放弃帧", m.abandoned_frames);  // 因超时、缺口或策略放弃的帧累计数。
        ImGui::SameLine();  // 同一行追加帧缺口计数。
        ImGui::TextDisabled("缺口 %llu", static_cast<unsigned long long>(m.frame_gaps));  // frame_gaps 表示重组时发现的序号缺口累计。
        ErrorRow("重复分片", m.duplicate_shards);  // 重复到达的分片累计数。
        ValueRow("分片池", "命中 %llu / 新建 %llu",  // 分片固定块缓冲池命中与未命中（新建）次数。
                 static_cast<unsigned long long>(m.pool_hits),  // pool_hits 表示复用已有空闲块。
                 static_cast<unsigned long long>(m.pool_misses));  // pool_misses 表示池为空而新建固定块。
        ValueRow("大包分配", "%llu",  // 超过固定块容量、改用独立大包分配的次数。
                 static_cast<unsigned long long>(m.large_packet_allocations));  // 转换为 printf 需要的无符号长长整型。

        Section("解码  codec");  // 解码区：解码速率、耗时分布、帧龄和关键帧等待。
        ValueRow("解码 fps", "1s %.1f  5s %.1f", m.decode_fps_1s, m.decode_fps_5s);  // 解码输出帧的 1s/5s 速率。
        // 手写的两列行：数值列同样从 104*scale 起排，与 ValueRow/ErrorRow 对齐。
        ImGui::TextDisabled("解码耗时");  // 解码标签列宽与其他行不同，这里单独显示灰色标签。
        ImGui::SameLine(104.0f * scale);  // 数值从 104*scale 起排；历史布局与 ValueRow 的 140 列不同。
        ImGui::TextColored(ColorForMilliseconds(m.decode_ms), "%.2f ms", m.decode_ms);  // decode_ms 是解码 send/receive 的 EMA 耗时，不包含 YUV 转换。
        ValueRow("解码 P95/P99", "%.2f / %.2f ms", m.decode_p95, m.decode_p99);  // 最近 256 个解码样本的第 95、99 百分位，单位毫秒。
        ValueRow("解码帧/延迟", "%llu / %.1f ms",  // decoded_frames 为累计解码输出帧数；decode_latency 是最近一帧重组完成到解码输出的耗时。
                 static_cast<unsigned long long>(m.decoded_frames), m.decode_latency_ms);  // 帧计数和延迟分别作为 %llu 与 %.1f 的参数。
        ErrorRow("解码错误", m.decode_errors);  // 解码错误累计数。
        ImGui::SameLine();  // 同一行显示关键帧等待计数。
        ImGui::TextDisabled("等关键帧 %llu",  // keyframe_waits 是等待随机访问点期间被丢弃的完整帧数，不是等待时长。
                            static_cast<unsigned long long>(m.keyframe_waits));  // 转换计数类型。
        ValueRow("解码器重置", "%llu  %s", static_cast<unsigned long long>(m.decoder_resets),  // 解码器重置次数，以及当前是否仍在等待关键帧/恢复点。
                 m.waiting_keyframe ? "等待恢复点" : "运行中");  // waiting_keyframe 为真显示等待恢复点，否则显示运行中。

        Section("显示  RGBA");  // 显示区：显示速率、端到端帧龄、上传、队列、资源池和 GPU 耗时。
        ValueRow("显示 fps", "1s %.1f  5s %.1f", m.display_fps_1s, m.display_fps_5s);  // 实际显示事件的 1s/5s 速率；记录点在新帧走完 RenderFrame 调用后。
        ValueRow("端到端帧龄", "%.1f ms", m.frame_age_ms);  // 最近显示帧从 AU 重组完成到主循环完成 RenderFrame 调用的帧龄，不是网络单程延迟。
        ValueRow("提前丢/上传跳/提交", "%llu / %llu / %llu",  // 依次显示转换前提前丢弃的解码帧、因上传槽忙跳过的新帧、实际上传提交次数。
                 static_cast<unsigned long long>(m.preconvert_dropped),  // preconvert_dropped：显示队列超高水位后，在转换前丢弃。
                 static_cast<unsigned long long>(m.upload_skipped),  // upload_skipped：上传槽忙而跳过，不是上传错误。
                 static_cast<unsigned long long>(m.upload_submits));  // upload_submits：实际独立 vkQueueSubmit 次数；合并上传路径可为 0。
        ImGui::TextDisabled("零拷贝 %s", m.zero_copy_status.c_str());  // 零拷贝路径状态字符串，由视频层发布。
        ValueRow("分辨率", "%d x %d", m.video_width, m.video_height);  // 当前视频宽高，未知时通常为 0。
        // UDP 队列上限为 4：大于 2 说明消费跟不上，达到 4 时旧帧开始被淘汰，用红色提示。
        ValueRowColored("UDP 队列", ColorForPressure(m.udp_queue, 2, 4),  // 待显示 RGBA 队列深度；警告线为 >2，达到 4 为严重，上限固定 4。
                        "%d / 上限 4", m.udp_queue);  // 显示当前深度和固定上限，颜色仅用于告警。
        // 帧池瞬时超过 4 可能是解码与上传并行造成的正常峰值；连续高占用超过 1 秒才变色，
        // 持续 3 秒升级为红色，避免单帧抖动造成误报。计时仅在面板可见时连续进行。
        double pool_high_seconds = 0.0;  // 本次绘制计算出的持续高占用秒数，初始为 0。
        ImVec4 pool_color = ImVec4(0.72f, 0.75f, 0.80f, 1.0f);  // 帧池未持续超阈值时使用中性灰。
        {  // 独立作用域限制 high_since/now_seconds 等局部变量。
            static double high_since = -1.0;  // high_since 是本次连续 >4 的起始时刻；-1 表示当前不在高占用区间。
            const double now_seconds = ImGui::GetTime();  // 使用 ImGui 单调时间，仅用于面板可见期间的持续告警计时。
            // 面板重新打开后重新计时，避免把上一次可见时的高占用状态跨关闭延续。
            if (just_opened) high_since = -1.0;  // 面板刚重新打开时清除旧起始时刻，避免把关闭前的高占用时长带入本次显示。
            if (m.video_pool_in_use > 4) {  // 只有已借出且未归还的视频缓冲超过 4 才开始计时。
                if (high_since < 0.0) high_since = now_seconds;  // 从非高占用进入高占用时记录起始时间。
                pool_high_seconds = now_seconds - high_since;  // 已在高占用区间时，计算从起点到现在的持续秒数。
                if (pool_high_seconds >= 3.0) {  // 持续至少 3 秒升级为红色。
                    pool_color = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);  // 设置严重红色。
                } else if (pool_high_seconds >= 1.0) {  // 持续至少 1 秒但不足 3 秒显示琥珀色。
                    pool_color = ImVec4(0.95f, 0.78f, 0.35f, 1.0f);  // 设置警告琥珀色。
                }
            } else {  // 占用回落到 4 或以下时结束本次连续区间。
                high_since = -1.0;  // 复位起始时刻，下次超过 4 重新计时。
            }
        }
        ValueRowColored("帧池占用", pool_color, "%d 已借出%s", m.video_pool_in_use,  // 显示已借出缓冲数；持续高占用达到 1 秒时追加提示。
                        pool_high_seconds >= 1.0 ? "  持续偏高" : "");  // 仅在 pool_high_seconds>=1 时显示「持续偏高」。
        // 转换/上传两项并排显示：共用一条标签，各自按耗时着色。
        ImGui::TextDisabled("转换/上传");  // 转换/上传共用一个灰色标签。
        ImGui::SameLine(104.0f * scale);  // 与解码即时耗时行一样从 104*scale 起排。
        ImGui::TextColored(ColorForMilliseconds(m.convert_ms), "%.2f", m.convert_ms);  // convert_ms 是 YUV→RGBA 转换 EMA，按耗时阈值着色。
        ImGui::SameLine();  // 同一行接着显示上传值。
        ImGui::TextColored(ColorForMilliseconds(m.upload_ms), "/ %.2f ms", m.upload_ms);  // upload_ms 是纹理上传 EMA，含等待拷贝完成的 GPU 时间；斜杠分隔两个指标。
        ValueRow("转换 P95/P99", "%.2f / %.2f ms", m.convert_p95, m.convert_p99);  // 最近 256 个转换样本的 P95/P99。
        ValueRow("上传 P95/P99", "%.2f / %.2f ms", m.upload_p95, m.upload_p99);  // 最近 256 个上传样本的 P95/P99。
        ErrorRow("显示丢帧", m.recent_drops);  // recent_drops 是最近 10 个采样桶的“丢帧数/秒”之和，沿用旧面板口径，近似最近 10 秒丢弃数，并非精确瞬时速率。
        ImGui::SameLine();  // 同一行追加累计显示丢帧数。
        ImGui::TextDisabled("累计 %llu", static_cast<unsigned long long>(m.dropped_frames));  // dropped_frames 为启动以来显示队列累计丢弃的旧帧数。

        ImGui::Separator();  // 分隔视频链路指标与整帧渲染/呈现指标。
        // 旧口径由整帧 EMA 反推，保留用于和历史截图对比；实测值以 RenderFrame 调用计数为准。
        ValueRow("渲染 fps(EMA)", "%.1f", m.fps);  // 旧口径 fps=1000/frame_ms，frame_ms 为整帧 EMA；仅用于兼容历史截图。
        ValueRow("实测渲染 fps", "1s %.1f  5s %.1f", m.render_fps_1s, m.render_fps_5s);  // 实测渲染 fps 来自 RenderFrame 调用计数的 1s/5s 速率；交换链内部跳过时仍是近似值。
        // 标签写明 EMA：这里的"平均"是指数滑动平均（α=0.15），不是 256 帧算术平均。
        ValueRow("界面 平均(EMA)", "%.2f / P95 %.2f ms", m.ui_ms, m.ui_p95);  // ui_ms 是界面构建耗时 EMA；P95 取最近 256 个 UI 样本，不是算术平均。
        // 整帧含 Present/垂直同步等待；主线程 CPU 截至 ImGui::Render，两者差值就是 GPU/显示等待。
        ValueRow("整帧 平均(EMA)", "%.2f / P95 %.2f ms", m.frame_ms, m.frame_p95);  // frame_ms 是整帧耗时 EMA，包含主线程 CPU 与 Present/垂直同步等待；P95 同样取最近 256 帧。
        ValueRow("主线程 CPU", "%.2f / P95 %.2f ms", m.main_cpu_ms, m.main_cpu_p95);  // main_cpu_ms 是事件泵到 ImGui::Render 的主线程 CPU 耗时 EMA，不含 Present 等待；P95 为最近 256 帧。
        ValueRow("GPU 上/渲 ms",  // GPU 上传与渲染时间分开显示；任一未就绪（负值）时改显示「部分未就绪」。
                 m.gpu_upload_ms >= 0.0 && m.gpu_render_ms >= 0.0 ? "%.2f / %.2f" : "部分未就绪",  // 两个值都 >=0 才使用 %.2f / %.2f 格式。
                 m.gpu_upload_ms, m.gpu_render_ms);  // 传入两个 GPU 时间；未就绪时 ImGui 不使用这些可变参数。
        ValueRow("呈现", "%s  图像 %u", m.present_mode.c_str(), m.swapchain_images);  // present_mode 为实际呈现模式，swapchain_images 为交换链图像数。
        // 该值由两个 EMA 相减得到，可能混入调度、GPU 完成与窗口系统等待，不能当作精确 Present 耗时。
        ValueRow("Present 等待", "约 %.2f ms（近似）", m.present_wait_ms);  // present_wait_ms=max(0, 整帧 EMA-主线程 CPU EMA)，可能混入调度、GPU 完成和窗口系统等待，并非精确 Present 函数耗时。
        // 统一解释两个统计口径，避免把"平均"误读成算术平均；字体不含 α 字形，这里写“系数”。
        ImGui::TextDisabled("平均=EMA(系数0.15)  P95=最近256帧");  // 明确 EMA 系数为 0.15，P95/P99 基于最近 256 个样本。
        ImGui::TextDisabled("Present=整帧-主线程CPU（近似）");  // 再次说明 Present 行是两个 EMA 的差值近似，不是驱动埋点。
        ImGui::TextDisabled("告警：UDP>2  MQTT>50  帧池>4（持续1s）");  // 列出本面板的主要告警阈值，便于现场核对颜色。
    }
    ImGui::End();  // 结束性能浮层；Begin 返回 false 时 ImGui 也要求 End 配对。
    ImGui::PopStyleVar(2);  // 弹出本函数压入的 2 个样式变量：WindowPadding、ItemSpacing。
    ImGui::PopStyleColor(2);  // 弹出本函数压入的 2 个颜色：WindowBg、Border。
}

}  // namespace RoboGo::panel
