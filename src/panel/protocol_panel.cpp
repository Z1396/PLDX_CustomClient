// protocol_panel.cpp：F3 协议调试页实现（主视口偏左上方的浮窗，每帧 UI 线程调用）。
//
// 数据全部来自主线程：到达/解析统计由 mqtt::SnapshotProtocolRuntime 提供，
// 订阅 QoS 与重连状态直接读 MqttClient 的线程安全快照。
// 布局：8 列 topic 运行统计表 + 指令审计/消息元数据两个可折叠明细表；F3 在非文本输入态切换显隐。
#include "protocol_panel.hpp"
#include <unordered_map>

// ImGui::GetScale（DPI 缩放）
#include "imgui_internal.h"
// 指令审计快照
#include "io/command_service.hpp"
// State::timed
#include "main_window.hpp"
#include "mqtt/protocol_stats.hpp"
#include "protocol/message_metadata.hpp"
#include "protocol/radar_wire.hpp"
#include "video/video_decoder.hpp"
namespace RoboGo::panel {
namespace {

// F3 开关状态：提到文件作用域，供 IsProtocolPanelVisible() 查询（盲操覆盖层要让位）。
bool g_protocol_panel_visible = false;

/**
 * @brief 用 string_view 绘制纯文本，不解释 '%'、不做拷贝。
 * @note 思路：TextUnformatted 接收首尾指针，直接传 string_view 可避免每帧构造 std::string。
 */
void TextStringView(const std::string_view text) {
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

// 速率着色：0 速率（含无数据）用中性灰，避免把「没在发」误读成故障；有速率统一用绿色。
ImVec4 RateColor(const double rate) {
    if (rate <= 0.0) return ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
    return ImVec4(0.55f, 0.85f, 0.62f, 1.0f);
}

}  // namespace

namespace {

using TopicSubscriptionMap =
        std::unordered_map<std::string, RoboGo::io::MqttClient::TopicSubscription>;

/**
 * @brief 赛前自检区：MQTT/订阅、HEVC 解码器、比赛数据、本机实时数据四行 PASS/FAIL。
 * @param state 只读全局状态，用 timed.Query 判断 GameStatus/RobotDynamicStatus 是否过期。
 * @param mqtt_client 只读连接状态，Connected 才算通过。
 * @param subscriptions SUBACK 结果列表，用于统计失败项与 QoS1 项数。
 * @param now 本帧统一时间基准，避免同一行内多次取 clock 造成判定不一致。
 * @note 订阅总数阈值 23 写死，与当前下行订阅集合保持一致；新增订阅需要同步修改这一处。
 */
void DrawSelfCheck(const State &state, RoboGo::io::MqttClient &mqtt_client,
                   const std::vector<RoboGo::io::MqttClient::TopicSubscription> &subscriptions,
                   const std::chrono::steady_clock::time_point now) {
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "赛前自检");
    const bool mqtt_connected =
            mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected;
    std::size_t sub_failed = 0;
    std::size_t sub_qos1 = 0;
    for (const auto &subscription : subscriptions) {
        if (!subscription.ok) {
            ++sub_failed;
        } else if (subscription.granted_qos == 1) {
            ++sub_qos1;
        }
    }
    const auto game_timing = state.timed.Query("GameStatus", now);
    const auto dynamic_timing = state.timed.Query("RobotDynamicStatus", now);
    const bool decoder_ready = RoboGo::video::VideoDecoder::IsCodecCompiled(
            RoboGo::video::VideoCodec::Hevc);
    // 统一行格式：彩色 [PASS/FAIL] + 名称 + 灰色详情，方便一眼扫出失败项。
    const auto check_line = [](const char *name, const bool ok, const char *detail) {
        ImGui::TextColored(ok ? ImVec4(0.55f, 0.85f, 0.62f, 1.0f)
                              : ImVec4(0.95f, 0.42f, 0.42f, 1.0f),
                           "[%s] %s", ok ? "PASS" : "FAIL", name);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", detail);
    };
    char detail[160];
    std::snprintf(detail, sizeof(detail), "订阅 %zu 项，失败 %zu，QoS1 %zu",
                  subscriptions.size(), sub_failed, sub_qos1);
    check_line("MQTT/订阅", mqtt_connected && subscriptions.size() == 23 && sub_failed == 0,
               detail);
    check_line("HEVC 解码器", decoder_ready, decoder_ready ? "已编译" : "不可用");
    check_line("比赛数据", game_timing.validity == RoboGo::state::DataValidity::Fresh,
               RoboGo::state::ToString(game_timing.validity));
    check_line("本机实时数据", dynamic_timing.validity == RoboGo::state::DataValidity::Fresh,
               RoboGo::state::ToString(dynamic_timing.validity));
}

/**
 * @brief 下行 topic 运行统计表：到达、最近到达、时效、10s 速率、解析失败、SUBACK、摘要。
 * @param snapshot 协议运行统计的只读快照，按 topic 记录计数、速率与最近字段摘要。
 * @param subscription_by_topic 订阅状态按 topic 建好的索引，供 SUBACK/QoS 列 O(1) 查询。
 * @param scale DPI 缩放；表高固定 360*scale，列宽按 StretchProp 比例分配。
 * @note 只列 direction==Downstream 的条目；metadata 为空（未注册 topic）直接跳过。
 */
void DrawTopicRuntimeTable(const State &state, const mqtt::ProtocolRuntimeSnapshot &snapshot,
                           const TopicSubscriptionMap &subscription_by_topic,
                           const std::chrono::steady_clock::time_point now, const float scale) {
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "下行 topic 运行统计");
    const ImGuiTableFlags table_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                        ImGuiTableFlags_SizingStretchProp |
                                        ImGuiTableFlags_ScrollY;
    // BeginTable 返回 false（表被裁剪或空间不足）时直接返回，此时无需再调用 EndTable。
    if (!ImGui::BeginTable("##protocol_runtime", 8, table_flags,
                           ImVec2(0.0f, 360.0f * scale))) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Topic", ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn("到达", ImGuiTableColumnFlags_WidthStretch, 0.8f);
    ImGui::TableSetupColumn("最近到达", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn("时效", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn("10s 速率", ImGuiTableColumnFlags_WidthStretch, 0.9f);
    ImGui::TableSetupColumn("解析失败", ImGuiTableColumnFlags_WidthStretch, 0.9f);
    ImGui::TableSetupColumn("SUBACK/QoS", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn("最近字段摘要", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableHeadersRow();

    // 统计表只关心下行 topic：上行条目没有本地解析统计，未登记的 topic 也没有固定列语义。
    for (const mqtt::TopicRuntimeSnapshot &entry : snapshot.topics) {
        if (entry.metadata == nullptr ||
            entry.metadata->direction != protocol::MessageDirection::Downstream) {
            continue;
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        TextStringView(entry.metadata->topic);

        ImGui::TableNextColumn();
        ImGui::Text("%llu", static_cast<unsigned long long>(entry.arrivals));

        ImGui::TableNextColumn();
        if (entry.last_arrival == std::chrono::steady_clock::time_point{}) {
            ImGui::TextDisabled("从未");
        } else {
            const double seconds = std::chrono::duration<double>(now - entry.last_arrival).count();
            ImGui::Text("%.1f s 前", seconds);
        }

        ImGui::TableNextColumn();
        // 时效四态：Fresh 绿、Stale 琥珀并显示秒数、Lost 红、Unknown 灰（尚未收到过）。
        const auto timing = state.timed.Query(entry.metadata->topic, now);
        switch (timing.validity) {
            case RoboGo::state::DataValidity::Fresh:
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.62f, 1.0f), "实时");
                break;
            case RoboGo::state::DataValidity::Stale:
                ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "过期 %.1fs",
                                   timing.age.count() / 1000.0);
                break;
            case RoboGo::state::DataValidity::Lost:
                ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "失效");
                break;
            case RoboGo::state::DataValidity::Unknown:
                ImGui::TextDisabled("—");
                break;
        }

        ImGui::TableNextColumn();
        ImGui::TextColored(RateColor(entry.arrival_rate_10s), "%.2f", entry.arrival_rate_10s);

        ImGui::TableNextColumn();
        if (entry.parse_failures > 0) {
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "%llu",
                               static_cast<unsigned long long>(entry.parse_failures));
        } else {
            ImGui::TextDisabled("0");
        }

        ImGui::TableNextColumn();
        const auto found = subscription_by_topic.find(std::string(entry.metadata->topic));
        if (found == subscription_by_topic.end()) {
            ImGui::TextDisabled("未确认");
        } else if (!found->second.ok) {
            ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "失败(%d)",
                               found->second.granted_qos);
        } else {
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.62f, 1.0f), "QoS%d",
                               found->second.granted_qos);
        }

        ImGui::TableNextColumn();
        if (entry.last_summary.empty()) {
            ImGui::TextDisabled("—");
        } else {
            ImGui::TextUnformatted(entry.last_summary.c_str());
        }
    }
    ImGui::EndTable();
}

/**
 * @brief 指令审计表（默认折叠）：展示 CommandService 最近 20 条记录。
 * @param now 本帧时间基准，用于算「N s 前」。
 * @param scale DPI 缩放；表高固定 200*scale。
 * @note 状态配色：Submitted 蓝、Acked 绿、Rejected/Failed/Timeout 红、其余灰；记录按更新时刻倒序。
 */
void DrawCommandAudit(const std::chrono::steady_clock::time_point now, const float scale) {
    if (!ImGui::CollapsingHeader("指令审计（最近 20 条）")) {
        return;
    }
    const auto records = RoboGo::io::CommandService::Default().Snapshot();
    const ImGuiTableFlags audit_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                        ImGuiTableFlags_SizingStretchProp |
                                        ImGuiTableFlags_ScrollY;
    if (!ImGui::BeginTable("##command_audit", 6, audit_flags,
                           ImVec2(0.0f, 200.0f * scale))) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("时间", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("指令", ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn("类别", ImGuiTableColumnFlags_WidthStretch, 0.8f);
    ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthStretch, 0.9f);
    ImGui::TableSetupColumn("字节", ImGuiTableColumnFlags_WidthStretch, 0.7f);
    ImGui::TableSetupColumn("详情", ImGuiTableColumnFlags_WidthStretch, 3.2f);
    ImGui::TableHeadersRow();
    if (records.empty()) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("暂无指令记录");
    }
    // 只取最后 20 条，并从新到旧渲染（records 按追加顺序存储）。
    const std::size_t begin = records.size() > 20 ? records.size() - 20 : 0;
    for (std::size_t index = records.size(); index > begin; --index) {
        const RoboGo::io::CommandRecord &record = records[index - 1];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const double age = std::chrono::duration<double>(now - record.updated_at).count();
        ImGui::TextDisabled("%.1fs 前", age);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(record.label.c_str());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(RoboGo::io::ToString(record.command_class));
        ImGui::TableNextColumn();
        ImVec4 color(0.72f, 0.75f, 0.80f, 1.0f);
        switch (record.status) {
            case RoboGo::io::CommandStatus::Submitted:
                color = ImVec4(0.62f, 0.82f, 0.98f, 1.0f);
                break;
            case RoboGo::io::CommandStatus::Acked:
                color = ImVec4(0.55f, 0.85f, 0.62f, 1.0f);
                break;
            case RoboGo::io::CommandStatus::Rejected:
            case RoboGo::io::CommandStatus::Failed:
            case RoboGo::io::CommandStatus::Timeout:
                color = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
                break;
        }
        ImGui::TextColored(color, "%s", RoboGo::io::ToString(record.status));
        ImGui::TableNextColumn();
        ImGui::Text("%zu", record.bytes);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(record.detail.c_str());
    }
    ImGui::EndTable();
}

/**
 * @brief 消息元数据表（默认折叠）：编译期登记的全部协议 topic 静态说明。
 * @param scale DPI 缩放；表高固定 240*scale。
 * @note 数据来自 protocol::AllMessageMetadata()，与运行统计无关，即使没收到消息也会列出。
 */
void DrawMetadataTable(const float scale) {
    if (!ImGui::CollapsingHeader("消息元数据（32 条）")) {
        return;
    }
    const ImGuiTableFlags metadata_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                           ImGuiTableFlags_SizingStretchProp |
                                           ImGuiTableFlags_ScrollY;
    if (!ImGui::BeginTable("##protocol_metadata", 6, metadata_flags,
                           ImVec2(0.0f, 240.0f * scale))) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("消息", ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn("方向", ImGuiTableColumnFlags_WidthStretch, 0.7f);
    ImGui::TableSetupColumn("频率", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("触发式", ImGuiTableColumnFlags_WidthStretch, 0.7f);
    ImGui::TableSetupColumn("客户端", ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn("字段摘要", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableHeadersRow();
    for (const protocol::MessageMetadata &metadata : protocol::AllMessageMetadata()) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        TextStringView(metadata.topic);
        ImGui::TableNextColumn();
        TextStringView(protocol::ToString(metadata.direction));
        ImGui::TableNextColumn();
        ImGui::Text("%.0f / %.0f", metadata.hz, metadata.max_hz);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(metadata.triggered ? "是" : "否");
        ImGui::TableNextColumn();
        TextStringView(protocol::ToString(metadata.client_usage));
        ImGui::TableNextColumn();
        TextStringView(metadata.field_summary);
    }
    ImGui::EndTable();
}

}  // namespace

/**
 * @brief F3 协议调试浮窗入口，每帧由主窗口 UI 线程调用。
 * @param state 只读全局状态，用于数据时效与赛前自检。
 * @param mqtt_client 读取连接/重连/订阅快照，本函数不修改连接状态。
 * @note 侧作用：F3 切换 g_protocol_panel_visible；点右上角关闭或窗口不可见时同样写回该标志。
 * @note 窗口位置取主视口 (18%, 10%)、尺寸 860x560*scale，并带 NoSavedSettings，不写入 imgui.ini。
 */
void ShowProtocolPanel(const State &state, RoboGo::io::MqttClient &mqtt_client) {
    const ImGuiIO &io = ImGui::GetIO();
    // 处于文本输入态时不响应 F3，避免在输入框里打字时误触切换。
    if (ImGui::IsKeyPressed(ImGuiKey_F3, false) && !io.WantTextInput) {
        g_protocol_panel_visible = !g_protocol_panel_visible;
    }
    if (!g_protocol_panel_visible) {
        return;
    }

    // 本帧一次性取齐三份线程安全快照 + 统一时间基准，避免绘制过程中数值跳变。
    const mqtt::ProtocolRuntimeSnapshot snapshot = mqtt::SnapshotProtocolRuntime();
    const auto reconnect = mqtt_client.get_reconnect_status();
    const auto subscriptions = mqtt_client.get_subscription_status();
    const auto now = std::chrono::steady_clock::now();

    // 订阅状态是线性列表，先按 topic 建索引，表内每行查 SUBACK 结果才是 O(1)。
    std::unordered_map<std::string, RoboGo::io::MqttClient::TopicSubscription> subscription_by_topic;
    subscription_by_topic.reserve(subscriptions.size());
    for (const auto &subscription : subscriptions) {
        subscription_by_topic.emplace(subscription.topic, subscription);
    }

    const float scale = ImGui::GetScale();
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->Size.x * 0.18f, viewport->Size.y * 0.10f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(860.0f * scale, 560.0f * scale), ImGuiCond_FirstUseEver);

    bool window_open = true;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing;
    // 标题在 "###" 之前带 radar 线格式，方便现场确认两端用的是同一套雷达编码；### 之后为固定窗口 ID。
    const std::string title = "协议调试 radar=" +
                              std::string(protocol::ToString(protocol::GetRadarWireFormat())) +
                              "###protocol_debug_panel";
    // Begin 返回 false 说明窗口被折叠或整体裁剪；此时仍要 End 平衡窗口栈，并同步关闭标志。
    if (!ImGui::Begin(title.c_str(), &window_open, flags)) {
        ImGui::End();
        if (!window_open) g_protocol_panel_visible = false;
        return;
    }

    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f),
                       "协议调试  F3 关闭  radar=%s",
                       std::string(protocol::ToString(protocol::GetRadarWireFormat())).c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("订阅 %zu 项", subscriptions.size());

    ImGui::Separator();
    ImGui::TextDisabled("重连：连续失败 %u  下次重试 %lld ms  最近原因 %s",
                        reconnect.consecutive_failures,
                        static_cast<long long>(reconnect.next_retry_ms),
                        reconnect.last_disconnect_reason.empty()
                                ? "(无)"
                                : reconnect.last_disconnect_reason.c_str());
    ImGui::TextDisabled("未知 topic：累计 %llu  最近 %s",
                        static_cast<unsigned long long>(snapshot.unknown_topic_count),
                        snapshot.last_unknown_topic.empty()
                                ? "(无)"
                                : snapshot.last_unknown_topic.c_str());
    ImGui::TextDisabled("数据时效：过期 %zu  失效 %zu（断链后自动标记）",
                        state.timed.StaleCount(now), state.timed.LostCount());

    DrawSelfCheck(state, mqtt_client, subscriptions, now);
    DrawTopicRuntimeTable(state, snapshot, subscription_by_topic, now, scale);

    DrawCommandAudit(now, scale);
    DrawMetadataTable(scale);

    ImGui::End();
    if (!window_open) {
        g_protocol_panel_visible = false;
    }
}

/**
 * @brief 查询 F3 协议面板当前是否可见。
 * @return true 表示浮窗正在显示；盲操覆盖层据此让位，避免两层 HUD 叠字。
 */
bool IsProtocolPanelVisible() {
    return g_protocol_panel_visible;
}

}  // namespace RoboGo::panel
