// protocol_panel.cpp：F3 协议调试页实现（主视口偏左上方的浮窗，每帧 UI 线程调用）。
//
// 数据全部来自主线程：到达/解析统计由 mqtt::SnapshotProtocolRuntime 提供，
// 订阅 QoS 与重连状态直接读 MqttClient 的线程安全快照。
// 布局：8 列 topic 运行统计表 + 指令审计/消息元数据两个可折叠明细表；F3 在非文本输入态切换显隐。
// 解析语义：本页只展示 MQTT 分发层记录的到达数、解析失败数和成功 handler 写入的最近摘要，
// 不在 UI 线程重新解析 payload；arrivals 在解析前累计，parse_failures 单独累计。
// 复制语义：运行时/订阅/指令快照按值复制计数、字符串和记录，表格绘制不再修改源数据；
// topic 与元数据的 string_view 只在绘制时读取静态或快照内存。本页没有剪贴板写入/复制按钮。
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
namespace {  // 面板内部符号放在匿名命名空间，限制链接可见性。

// F3 开关状态：提到文件作用域，供 IsProtocolPanelVisible() 查询（盲操覆盖层要让位）。
bool g_protocol_panel_visible = false;

/**
 * @brief 用 string_view 绘制纯文本，不解释 '%'、不做拷贝。
 * @note 思路：TextUnformatted 接收首尾指针，直接传 string_view 可避免每帧构造 std::string。
 */
void TextStringView(const std::string_view text) {
    ImGui::TextUnformatted(text.data(), text.data() + text.size());  // 首尾指针直接交给 TextUnformatted：不把文本当 printf 格式串，因此 % 不会被解释。
}

// 速率着色：0 速率（含无数据）用中性灰，避免把「没在发」误读成故障；有速率统一用绿色。
ImVec4 RateColor(const double rate) {
    if (rate <= 0.0) return ImVec4(0.72f, 0.75f, 0.80f, 1.0f);  // rate<=0 包括无消息和速率窗口已衰减到 0，统一显示中性灰。
    return ImVec4(0.55f, 0.85f, 0.62f, 1.0f);  // 有正到达速率时使用绿色；这里只表达是否有流量，不判断数据是否新鲜。
}

}  // namespace

namespace {  // 第二个匿名命名空间放置 topic 索引和各明细表绘制函数。

using TopicSubscriptionMap =  // 以 topic 字符串为键、订阅状态值为值的哈希索引类型。
        std::unordered_map<std::string, RoboGo::io::MqttClient::TopicSubscription>;  // MqttClient::TopicSubscription 保存 SUBACK 是否成功及实际 granted_qos。

/**
 * @brief 赛前自检区：MQTT/订阅、HEVC 解码器、比赛数据、本机实时数据四行 PASS/FAIL。
 * @param state 只读全局状态，用 timed.Query 判断 GameStatus/RobotDynamicStatus 是否过期。
 * @param mqtt_client 只读连接状态，Connected 才算通过。
 * @param subscriptions SUBACK 结果列表，用于统计失败项与 QoS1 项数。
 * @param now 本帧统一时间基准，避免同一行内多次取 clock 造成判定不一致。
 * @note 订阅总数阈值 23 写死，与当前下行订阅集合保持一致；新增订阅需要同步修改这一处。
 */
void DrawSelfCheck(const State &state, RoboGo::io::MqttClient &mqtt_client,
                   const std::vector<RoboGo::io::MqttClient::TopicSubscription> &subscriptions,  // mqtt_client 为非 const 引用，因为订阅/重连快照接口不是 const；本函数不调用连接控制操作。
                   const std::chrono::steady_clock::time_point now) {  // now 由入口统一传入，保证各自检行使用同一时刻。
    ImGui::Separator();  // 自检区上方画分隔线。
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "赛前自检");  // 绘制浅蓝色「赛前自检」标题。
    const bool mqtt_connected =  // 只有连接状态为 Connected 才视为 MQTT 已连接。
            mqtt_client.get_connection_state() == RoboGo::io::MqttClient::ConnectionState::Connected;  // 读取线程安全的连接状态并与 Connected 比较。
    std::size_t sub_failed = 0;  // SUBACK 失败项从 0 开始累计。
    std::size_t sub_qos1 = 0;  // 成功且 granted_qos==1 的订阅数从 0 开始累计。
    for (const auto &subscription : subscriptions) {  // 遍历本帧订阅状态快照。
        if (!subscription.ok) {  // ok=false 表示订阅未成功确认。
            ++sub_failed;  // 失败计数加一。
        } else if (subscription.granted_qos == 1) {  // 仅在成功分支统计 QoS1，避免把失败项携带的 QoS 值误算为有效订阅。
            ++sub_qos1;  // QoS1 计数加一。
        }
    }
    const auto game_timing = state.timed.Query("GameStatus", now);  // 查询 GameStatus 的时效，判定基于 State::timed 中记录的最近更新时刻。
    const auto dynamic_timing = state.timed.Query("RobotDynamicStatus", now);  // 查询 RobotDynamicStatus 的时效，用于本机实时数据自检。
    const bool decoder_ready = RoboGo::video::VideoDecoder::IsCodecCompiled(  // 查询当前构建是否编译了 HEVC 解码器支持，而不是判断解码器此刻是否已打开。
            RoboGo::video::VideoCodec::Hevc);  // VideoCodec::Hevc 是赛前视频链路检查对象。
    // 统一行格式：彩色 [PASS/FAIL] + 名称 + 灰色详情，方便一眼扫出失败项。
    const auto check_line = [](const char *name, const bool ok, const char *detail) {
        ImGui::TextColored(ok ? ImVec4(0.55f, 0.85f, 0.62f, 1.0f)  // 通过 ok 在绿色和红色之间选择。
                              : ImVec4(0.95f, 0.42f, 0.42f, 1.0f),  // 三元表达式选择 PASS 绿色或 FAIL 红色。
                           "[%s] %s", ok ? "PASS" : "FAIL", name);  // 固定输出 [PASS]/[FAIL] 与名称，name 作为 %s 参数而非格式串。
        ImGui::SameLine();  // 详情接在同一行。
        ImGui::TextDisabled("%s", detail);  // 详情使用灰色禁用文字色。
    };
    char detail[160];  // 订阅详情文本缓冲区。
    std::snprintf(detail, sizeof(detail), "订阅 %zu 项，失败 %zu，QoS1 %zu",  // 格式化总订阅数、SUBACK 失败数和 QoS1 数。
                  subscriptions.size(), sub_failed, sub_qos1);  // 总数来自快照大小，失败与 QoS1 来自上面的遍历。
    check_line("MQTT/订阅", mqtt_connected && subscriptions.size() == 23 && sub_failed == 0,  // MQTT 自检要求已连接、订阅数恰为 23 且无失败；新增下行 topic 时必须同步调整阈值。
               detail);  // 传入格式化后的订阅详情；即使已连接，数量或失败项不符也会 FAIL。
    check_line("HEVC 解码器", decoder_ready, decoder_ready ? "已编译" : "不可用");  // HEVC 项只反映编译期支持情况。
    check_line("比赛数据", game_timing.validity == RoboGo::state::DataValidity::Fresh,  // 比赛数据只有 Fresh 才通过，Stale/Lost/Unknown 均失败。
               RoboGo::state::ToString(game_timing.validity));  // 把时效枚举转为中文/可读字符串作为详情。
    check_line("本机实时数据", dynamic_timing.validity == RoboGo::state::DataValidity::Fresh,  // 本机实时数据同样要求 RobotDynamicStatus 为 Fresh。
               RoboGo::state::ToString(dynamic_timing.validity));  // 显示实时数据的具体时效状态。
}

/**
 * @brief 下行 topic 运行统计表：到达、最近到达、时效、10s 速率、解析失败、SUBACK、摘要。
 * @param snapshot 协议运行统计的只读快照，按 topic 记录计数、速率与最近字段摘要。
 * @param subscription_by_topic 订阅状态按 topic 建好的索引，供 SUBACK/QoS 列 O(1) 查询。
 * @param scale DPI 缩放；表高固定 360*scale，列宽按 StretchProp 比例分配。
 * @note 只列 direction==Downstream 的条目；metadata 为空（未注册 topic）直接跳过。
 */
void DrawTopicRuntimeTable(const State &state, const mqtt::ProtocolRuntimeSnapshot &snapshot,
                           const TopicSubscriptionMap &subscription_by_topic,  // 订阅索引与统一时刻以常量引用/值传入，不在表内修改。
                           const std::chrono::steady_clock::time_point now, const float scale) {  // scale 用于固定表高和 DPI 换算，函数返回时不留下表格状态。
    ImGui::Separator();  // 统计表上方画分隔线。
    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f), "下行 topic 运行统计");  // 绘制浅蓝色分区标题。
    const ImGuiTableFlags table_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |  // 表格标志：内部竖边框、行背景、按比例伸展列宽。
                                        ImGuiTableFlags_SizingStretchProp |  // SizingStretchProp 允许按权重分配可用宽度。
                                        ImGuiTableFlags_ScrollY;  // ScrollY 在固定高度内启用纵向滚动。
    // BeginTable 返回 false（表被裁剪或空间不足）时直接返回，此时无需再调用 EndTable。
    if (!ImGui::BeginTable("##protocol_runtime", 8, table_flags,
                           ImVec2(0.0f, 360.0f * scale))) {  // 8 列，高度固定为 360*scale；BeginTable 失败时不能调用 EndTable。
        return;  // 提前返回；此时没有已开启的表格需要结束。
    }
    ImGui::TableSetupScrollFreeze(0, 1);  // 冻结首行表头，纵向滚动时保持列名可见。
    ImGui::TableSetupColumn("Topic", ImGuiTableColumnFlags_WidthStretch, 2.2f);  // Topic 列权重 2.2，显示完整 topic 名。
    ImGui::TableSetupColumn("到达", ImGuiTableColumnFlags_WidthStretch, 0.8f);  // 到达列权重 0.8，显示累计消息数。
    ImGui::TableSetupColumn("最近到达", ImGuiTableColumnFlags_WidthStretch, 1.1f);  // 最近到达列权重 1.1，显示距本帧 now 的秒数。
    ImGui::TableSetupColumn("时效", ImGuiTableColumnFlags_WidthStretch, 1.1f);  // 时效列权重 1.1，显示 State::timed 的 Fresh/Stale/Lost/Unknown。
    ImGui::TableSetupColumn("10s 速率", ImGuiTableColumnFlags_WidthStretch, 0.9f);  // 10s 速率列权重 0.9，单位为消息/秒。
    ImGui::TableSetupColumn("解析失败", ImGuiTableColumnFlags_WidthStretch, 0.9f);  // 解析失败列权重 0.9，显示累计 protobuf/flat 解析失败。
    ImGui::TableSetupColumn("SUBACK/QoS", ImGuiTableColumnFlags_WidthStretch, 1.1f);  // SUBACK/QoS 列权重 1.1，显示确认结果和实际 QoS。
    ImGui::TableSetupColumn("最近字段摘要", ImGuiTableColumnFlags_WidthStretch, 3.0f);  // 最近字段摘要列权重 3.0，展示成功处理后保存的最近一条摘要。
    ImGui::TableHeadersRow();  // 提交列设置并绘制表头行。

    // 统计表只关心下行 topic：上行条目没有本地解析统计，未登记的 topic 也没有固定列语义。
    for (const mqtt::TopicRuntimeSnapshot &entry : snapshot.topics) {  // 遍历快照中的全部 topic 运行时条目（包含未收到消息的已登记项）。
        if (entry.metadata == nullptr ||  // metadata 为空说明未注册；direction 非 Downstream 说明是上行或其他方向，均不列入。
            entry.metadata->direction != protocol::MessageDirection::Downstream) {  // 只展示下行消息，避免上行缺失本地解析统计造成误解。
            continue;  // 跳过不满足条件的条目。
        }
        ImGui::TableNextRow();  // 为该 topic 开始新的一行。
        ImGui::TableNextColumn();  // 移到第 1 列 Topic。
        TextStringView(entry.metadata->topic);  // metadata->topic 是静态 string_view；直接绘制，不复制为临时 std::string。

        ImGui::TableNextColumn();  // 移到第 2 列到达数。
        ImGui::Text("%llu", static_cast<unsigned long long>(entry.arrivals));  // arrivals 是分发前记录的累计到达数，包含后续解析失败的消息。

        ImGui::TableNextColumn();  // 移到第 3 列最近到达时间。
        if (entry.last_arrival == std::chrono::steady_clock::time_point{}) {  // 默认 time_point{} 表示从未记录到该 topic 的消息。
            ImGui::TextDisabled("从未");  // 从未到达时显示灰色「从未」。
        } else {  // 已到达时计算距本帧 now 的时长。
            const double seconds = std::chrono::duration<double>(now - entry.last_arrival).count();  // 用 steady_clock 计算秒数，不受系统时间调整影响。
            ImGui::Text("%.1f s 前", seconds);  // 以一位小数显示「N s 前」。
        }

        ImGui::TableNextColumn();  // 移到第 4 列数据时效。
        // 时效四态：Fresh 绿、Stale 琥珀并显示秒数、Lost 红、Unknown 灰（尚未收到过）。
        const auto timing = state.timed.Query(entry.metadata->topic, now);  // 按 topic 查询全局数据时效；它与「最近到达」不同，可能由 handler 更新 TimedState。
        switch (timing.validity) {  // 根据四种时效分别着色和格式化；枚举必须覆盖全部状态。
            case RoboGo::state::DataValidity::Fresh:  // Fresh：在数据有效期内。
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.62f, 1.0f), "实时");  // 绿色显示「实时」。
                break;  // 结束 Fresh 分支。
            case RoboGo::state::DataValidity::Stale:  // Stale：超过新鲜阈值但尚未到 Lost。
                ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "过期 %.1fs",  // 琥珀色显示过期时长。
                                   timing.age.count() / 1000.0);  // timing.age 为毫秒，除以 1000 转成秒。
                break;  // 结束 Stale 分支。
            case RoboGo::state::DataValidity::Lost:  // Lost：断链或超时后判定失效。
                ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "失效");  // 红色显示「失效」。
                break;  // 结束 Lost 分支。
            case RoboGo::state::DataValidity::Unknown:  // Unknown：尚无足够数据判断。
                ImGui::TextDisabled("—");  // 灰色破折号占位。
                break;  // 结束 Unknown 分支。
        }

        ImGui::TableNextColumn();  // 移到第 5 列 10 秒平均到达率。
        ImGui::TextColored(RateColor(entry.arrival_rate_10s), "%.2f", entry.arrival_rate_10s);  // arrival_rate_10s 是最近 10 个一秒桶之和除以 10；窗口未满时读数会偏低，0 为灰色。

        ImGui::TableNextColumn();  // 移到第 6 列解析失败数。
        if (entry.parse_failures > 0) {  // 仅在累计解析失败大于 0 时高亮。
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "%llu",  // 琥珀色显示失败计数，提示检查 payload 或协议版本。
                               static_cast<unsigned long long>(entry.parse_failures));  // 转换为 %llu 所需类型。
        } else {  // 无失败时走灰色分支。
            ImGui::TextDisabled("0");  // 显示 0，明确不是无数据。
        }

        ImGui::TableNextColumn();  // 移到第 7 列 SUBACK/QoS。
        const auto found = subscription_by_topic.find(std::string(entry.metadata->topic));  // 用静态 topic 构造 std::string 查询哈希索引；此处会为查询键分配临时字符串。
        if (found == subscription_by_topic.end()) {  // 找不到订阅记录表示尚未收到 SUBACK 或该 topic 未订阅。
            ImGui::TextDisabled("未确认");  // 显示「未确认」，不把它等同于订阅失败。
        } else if (!found->second.ok) {  // 找到记录但 ok=false：订阅被拒或失败。
            ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "失败(%d)",  // 红色显示失败及 granted_qos 字段中的数值（失败时不代表已授予 QoS）。
                               found->second.granted_qos);  // 传入失败记录的 QoS/返回码数值。
        } else {  // ok=true：SUBACK 成功。
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.62f, 1.0f), "QoS%d",  // 绿色显示实际授予的 QoS，而不是客户端请求值。
                               found->second.granted_qos);  // 传入 SUBACK 实际授予的 QoS 值。
        }

        ImGui::TableNextColumn();  // 移到第 8 列最近字段摘要。
        if (entry.last_summary.empty()) {  // 摘要为空表示尚未有成功 handler 写入，或该消息没有摘要。
            ImGui::TextDisabled("—");  // 灰色破折号占位。
        } else {  // 有摘要时直接显示快照中已拷贝的字符串。
            ImGui::TextUnformatted(entry.last_summary.c_str());  // 使用 TextUnformatted 防止摘要中的 % 被当成格式说明符；只展示最近一条，不提供历史或剪贴板写入。
        }
    }
    ImGui::EndTable();  // 结束统计表，与成功的 BeginTable 配对。
}

/**
 * @brief 指令审计表（默认折叠）：展示 CommandService 最近 20 条记录。
 * @param now 本帧时间基准，用于算「N s 前」。
 * @param scale DPI 缩放；表高固定 200*scale。
 * @note 状态配色：Submitted 蓝、Acked 绿、Rejected/Failed/Timeout 红、其余灰；记录按更新时刻倒序。
 */
void DrawCommandAudit(const std::chrono::steady_clock::time_point now, const float scale) {
    if (!ImGui::CollapsingHeader("指令审计（最近 20 条）")) {  // 折叠头关闭时内容不渲染。
        return;  // 提前返回，避免在折叠状态下获取指令快照和创建表格。
    }
    const auto records = RoboGo::io::CommandService::Default().Snapshot();  // 从 CommandService 单例取最近记录的完整值快照；快照复制记录及字符串，后续后台更新不影响本帧。
    const ImGuiTableFlags audit_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |  // 审计表使用内部竖线、行背景、伸展列宽和纵向滚动。
                                        ImGuiTableFlags_SizingStretchProp |  // 与 topic 表相同的比例列宽策略。
                                        ImGuiTableFlags_ScrollY;  // 固定 200*scale 高度并允许滚动。
    if (!ImGui::BeginTable("##command_audit", 6, audit_flags,  // 6 列：时间、指令、类别、状态、字节、详情。
                           ImVec2(0.0f, 200.0f * scale))) {  // BeginTable 失败时直接返回，不能调用 EndTable。
        return;  // 无已开启表格，无需 EndTable。
    }
    ImGui::TableSetupScrollFreeze(0, 1);  // 冻结表头。
    ImGui::TableSetupColumn("时间", ImGuiTableColumnFlags_WidthStretch, 1.0f);  // 时间列权重 1.0。
    ImGui::TableSetupColumn("指令", ImGuiTableColumnFlags_WidthStretch, 2.2f);  // 指令列权重 2.2。
    ImGui::TableSetupColumn("类别", ImGuiTableColumnFlags_WidthStretch, 0.8f);  // 类别列权重 0.8。
    ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthStretch, 0.9f);  // 状态列权重 0.9。
    ImGui::TableSetupColumn("字节", ImGuiTableColumnFlags_WidthStretch, 0.7f);  // 字节数列权重 0.7。
    ImGui::TableSetupColumn("详情", ImGuiTableColumnFlags_WidthStretch, 3.2f);  // 详情列权重 3.2。
    ImGui::TableHeadersRow();  // 绘制表头。
    if (records.empty()) {  // 没有任何指令记录时显示一行空状态。
        ImGui::TableNextRow();  // 空状态也从新行开始。
        ImGui::TableNextColumn();  // 移到第一列；后续列留空。
        ImGui::TextDisabled("暂无指令记录");  // 灰色显示「暂无指令记录」。
    }
    // 只取最后 20 条，并从新到旧渲染（records 按追加顺序存储）。
    const std::size_t begin = records.size() > 20 ? records.size() - 20 : 0;  // 超过 20 条时只取末尾 20 条，否则从 0 开始。
    for (std::size_t index = records.size(); index > begin; --index) {  // 从 records.size() 递减到 begin+1，实现从最新追加记录向旧记录遍历；无符号索引在 index>begin 时安全。
        const RoboGo::io::CommandRecord &record = records[index - 1];  // index 为 1-based 序号，index-1 才是 vector 下标。
        ImGui::TableNextRow();  // 开始一条指令记录行。
        ImGui::TableNextColumn();  // 第 1 列：距记录最近更新时刻的秒数。
        const double age = std::chrono::duration<double>(now - record.updated_at).count();  // 使用统一 now 计算年龄，updated_at 是状态更新时间而非首次发送时间。
        ImGui::TextDisabled("%.1fs 前", age);  // 灰色显示一位小数秒数。
        ImGui::TableNextColumn();  // 第 2 列：指令标签。
        ImGui::TextUnformatted(record.label.c_str());  // 以非格式化文本显示 label，避免 % 被解释。
        ImGui::TableNextColumn();  // 第 3 列：指令类别。
        ImGui::TextUnformatted(RoboGo::io::ToString(record.command_class));  // ToString 返回静态类别名，直接以非格式化文本绘制。
        ImGui::TableNextColumn();  // 第 4 列先设默认灰色，再按状态覆盖。
        ImVec4 color(0.72f, 0.75f, 0.80f, 1.0f);  // 默认颜色用于未知或未特别处理的状态。
        switch (record.status) {  // 按指令状态选择颜色。
            case RoboGo::io::CommandStatus::Submitted:  // Submitted：已提交，等待结果。
                color = ImVec4(0.62f, 0.82f, 0.98f, 1.0f);  // 蓝色表示进行中/已提交。
                break;  // 结束 Submitted 分支。
            case RoboGo::io::CommandStatus::Acked:  // Acked：已确认。
                color = ImVec4(0.55f, 0.85f, 0.62f, 1.0f);  // 绿色表示成功确认。
                break;  // 结束 Acked 分支。
            case RoboGo::io::CommandStatus::Rejected:  // Rejected：被拒绝。
            case RoboGo::io::CommandStatus::Failed:  // Failed：发送或执行失败。
            case RoboGo::io::CommandStatus::Timeout:  // Timeout：等待超时。
                color = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);  // 三种失败终态统一红色。
                break;  // 结束失败状态分支。
        }  // 结束状态 switch，未覆盖状态保留灰色。
        ImGui::TextColored(color, "%s", RoboGo::io::ToString(record.status));  // 以 %s 绘制状态枚举文本，颜色由上面的分支决定。
        ImGui::TableNextColumn();  // 第 5 列：指令字节数。
        ImGui::Text("%zu", record.bytes);  // 使用 %zu 绘制 size_t 类型的 record.bytes。
        ImGui::TableNextColumn();  // 第 6 列：详情。
        ImGui::TextUnformatted(record.detail.c_str());  // 详情来自快照中的 std::string，按非格式化文本显示。
    }
    ImGui::EndTable();  // 结束审计表。
}

/**
 * @brief 消息元数据表（默认折叠）：编译期登记的全部协议 topic 静态说明。
 * @param scale DPI 缩放；表高固定 240*scale。
 * @note 数据来自 protocol::AllMessageMetadata()，与运行统计无关，即使没收到消息也会列出。
 */
void DrawMetadataTable(const float scale) {
    if (!ImGui::CollapsingHeader("消息元数据（32 条）")) {  // 元数据折叠头默认收起；标题中的 32 是当前登记表数量文案。
        return;  // 收起时提前返回，不遍历元数据或建表。
    }
    const ImGuiTableFlags metadata_flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |  // 元数据表使用竖线、行背景、比例列宽和纵向滚动。
                                           ImGuiTableFlags_SizingStretchProp |  // 与其他调试表保持一致的尺寸策略。
                                           ImGuiTableFlags_ScrollY;  // 固定高度 240*scale。
    if (!ImGui::BeginTable("##protocol_metadata", 6, metadata_flags,  // 6 列：消息、方向、频率、触发式、客户端、字段摘要。
                           ImVec2(0.0f, 240.0f * scale))) {  // 建表失败时直接返回，不能调用 EndTable。
        return;  // 提前结束元数据绘制。
    }
    ImGui::TableSetupScrollFreeze(0, 1);  // 冻结表头。
    ImGui::TableSetupColumn("消息", ImGuiTableColumnFlags_WidthStretch, 2.2f);  // 消息 topic 列权重 2.2。
    ImGui::TableSetupColumn("方向", ImGuiTableColumnFlags_WidthStretch, 0.7f);  // 方向列权重 0.7。
    ImGui::TableSetupColumn("频率", ImGuiTableColumnFlags_WidthStretch, 1.0f);  // 频率列权重 1.0，显示常规/最大 Hz。
    ImGui::TableSetupColumn("触发式", ImGuiTableColumnFlags_WidthStretch, 0.7f);  // 触发式列权重 0.7，显示是/否。
    ImGui::TableSetupColumn("客户端", ImGuiTableColumnFlags_WidthStretch, 1.3f);  // 客户端用途列权重 1.3。
    ImGui::TableSetupColumn("字段摘要", ImGuiTableColumnFlags_WidthStretch, 3.0f);  // 字段摘要列权重 3.0。
    ImGui::TableHeadersRow();  // 绘制表头。
    for (const protocol::MessageMetadata &metadata : protocol::AllMessageMetadata()) {  // 遍历编译期登记的全部消息元数据；与是否收到、解析是否成功无关。
        ImGui::TableNextRow();  // 每条元数据开始一行。
        ImGui::TableNextColumn();  // 第 1 列 topic。
        TextStringView(metadata.topic);  // string_view 直接绘制静态元数据，不做字符串拷贝。
        ImGui::TableNextColumn();  // 第 2 列方向。
        TextStringView(protocol::ToString(metadata.direction));  // ToString(direction) 返回静态文本。
        ImGui::TableNextColumn();  // 第 3 列频率。
        ImGui::Text("%.0f / %.0f", metadata.hz, metadata.max_hz);  // 显示登记的常规频率与最大频率，%.0f 仅改变显示精度，不是实测速率。
        ImGui::TableNextColumn();  // 第 4 列是否触发式。
        ImGui::TextUnformatted(metadata.triggered ? "是" : "否");  // triggered 为真显示「是」，否则显示「否」。
        ImGui::TableNextColumn();  // 第 5 列客户端使用方式。
        TextStringView(protocol::ToString(metadata.client_usage));  // 将枚举转换为静态用途说明。
        ImGui::TableNextColumn();  // 第 6 列协议字段摘要。
        TextStringView(metadata.field_summary);  // 摘要为静态 string_view，按原样绘制。
    }
    ImGui::EndTable();  // 结束元数据表。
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
    const ImGuiIO &io = ImGui::GetIO();  // 读取本帧 ImGui 输入状态，用于判断是否正在文本输入。
    // 处于文本输入态时不响应 F3，避免在输入框里打字时误触切换。
    if (ImGui::IsKeyPressed(ImGuiKey_F3, false) && !io.WantTextInput) {  // F3 按下且 WantTextInput 为 false 时才切换；false 表示不要求按键重复触发。
        g_protocol_panel_visible = !g_protocol_panel_visible;  // 异或翻转全局可见标志，实现 F3 开/关。
    }
    if (!g_protocol_panel_visible) {  // 关闭状态下不读取统计快照、不创建窗口。
        return;  // 提前返回；F3 已在上面处理，因此下一帧可重新打开。
    }

    // 本帧一次性取齐三份线程安全快照 + 统一时间基准，避免绘制过程中数值跳变。
    const mqtt::ProtocolRuntimeSnapshot snapshot = mqtt::SnapshotProtocolRuntime();  // 取协议运行时快照：内部深拷贝每个 topic 的最近摘要、未知 topic 字符串和累计值；metadata 指针仍指向静态表。
    const auto reconnect = mqtt_client.get_reconnect_status();  // 取重连状态值快照，包含连续失败、下次重试和最近断开原因。
    const auto subscriptions = mqtt_client.get_subscription_status();  // 取订阅状态 vector 快照，供计数、建索引和表格显示。
    const auto now = std::chrono::steady_clock::now();  // 统一本帧 steady_clock 时间，供最近到达、数据时效和指令年龄共用。

    // 订阅状态是线性列表，先按 topic 建索引，表内每行查 SUBACK 结果才是 O(1)。
    std::unordered_map<std::string, RoboGo::io::MqttClient::TopicSubscription> subscription_by_topic;
    subscription_by_topic.reserve(subscriptions.size());  // 预留与订阅数相同的桶容量，减少建索引时的重复 rehash。
    for (const auto &subscription : subscriptions) {  // 遍历订阅快照。
        subscription_by_topic.emplace(subscription.topic, subscription);  // emplace 复制 topic 字符串和订阅状态；若 topic 重复则保留首个，不覆盖已有索引项。
    }

    const float scale = ImGui::GetScale();  // 读取 DPI 缩放，用于初始窗口尺寸和表高。
    const ImGuiViewport *viewport = ImGui::GetMainViewport();  // 取主视口尺寸。
    ImGui::SetNextWindowPos(  // 首次使用时把窗口放在视口 (18%,10%)，之后允许用户拖动并由 ImGui 保存本次会话布局。
        ImVec2(viewport->Size.x * 0.18f, viewport->Size.y * 0.10f), ImGuiCond_FirstUseEver);  // ImGuiCond_FirstUseEver 只在尚无窗口状态时应用该位置。
    ImGui::SetNextWindowSize(ImVec2(860.0f * scale, 560.0f * scale), ImGuiCond_FirstUseEver);  // 初始尺寸 860x560 乘缩放；FirstUseEver 同样只在首次使用时生效。

    bool window_open = true;  // window_open 初始为 true，窗口右上角关闭按钮会把它改为 false。
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings |  // 不保存到 imgui.ini，出现时不抢焦点。
                                   ImGuiWindowFlags_NoFocusOnAppearing;  // 组合窗口标志。
    // 标题在 "###" 之前带 radar 线格式，方便现场确认两端用的是同一套雷达编码；### 之后为固定窗口 ID。
    const std::string title = "协议调试 radar=" +  // 标题前缀显示当前 radar 线格式，### 后是稳定的 ImGui 窗口 ID。
                              std::string(protocol::ToString(protocol::GetRadarWireFormat())) +  // GetRadarWireFormat/ToString 提供当前编码格式名。
                              "###protocol_debug_panel";  // 拼接固定 ID，避免标题中的 radar 文本变化导致窗口状态丢失。
    // Begin 返回 false 说明窗口被折叠或整体裁剪；此时仍要 End 平衡窗口栈，并同步关闭标志。
    if (!ImGui::Begin(title.c_str(), &window_open, flags)) {  // Begin 返回 false 可能表示折叠或被裁剪。
        ImGui::End();  // 失败路径也必须 End，以匹配本次 Begin。
        if (!window_open) g_protocol_panel_visible = false;  // 如果 Begin 同时报告用户关闭，则同步全局可见标志。
        return;  // 提前返回，不绘制窗口内容。
    }

    ImGui::TextColored(ImVec4(0.62f, 0.82f, 0.98f, 1.0f),  // 窗口内再次显示标题和 radar 线格式。
                       "协议调试  F3 关闭  radar=%s",  // 拼接临时 std::string 并 c_str 给 %s；仅用于本行格式化显示。
                       std::string(protocol::ToString(protocol::GetRadarWireFormat())).c_str());  // 与标题使用同一份静态格式信息。
    ImGui::SameLine();  // 同一行右侧显示订阅总数。
    ImGui::TextDisabled("订阅 %zu 项", subscriptions.size());  // 数量来自本帧 vector 快照。

    ImGui::Separator();  // 基本信息上方画分隔线。
    ImGui::TextDisabled("重连：连续失败 %u  下次重试 %lld ms  最近原因 %s",  // 重连行：连续失败次数与下次重试等待毫秒数。
                        reconnect.consecutive_failures,  // consecutive_failures 为 unsigned，next_retry_ms 转为 long long 匹配 %lld。
                        static_cast<long long>(reconnect.next_retry_ms),  // 下一参数：下次重试毫秒数。
                        reconnect.last_disconnect_reason.empty()  // 最近断开原因为空时显示「(无)」。
                                ? "(无)"  // 非空时使用快照中的原因字符串。
                                : reconnect.last_disconnect_reason.c_str());  // 终止重连格式化参数。
    ImGui::TextDisabled("未知 topic：累计 %llu  最近 %s",  // 未知 topic 行：累计次数和最近一个未知 topic 名称。
                        static_cast<unsigned long long>(snapshot.unknown_topic_count),  // unknown_topic_count 是启动以来未匹配处理函数的累计数。
                        snapshot.last_unknown_topic.empty()  // 最近未知 topic 为空时显示「(无)」。
                                ? "(无)"  // 非空时显示快照深拷贝的最近名称。
                                : snapshot.last_unknown_topic.c_str());  // 终止未知 topic 格式化参数。
    ImGui::TextDisabled("数据时效：过期 %zu  失效 %zu（断链后自动标记）",  // 数据时效行：当前 Stale 数量和 Lost 总数。
                        state.timed.StaleCount(now), state.timed.LostCount());  // StaleCount(now) 按统一时刻统计；LostCount 不需要 now。

    DrawSelfCheck(state, mqtt_client, subscriptions, now);  // 绘制赛前自检区，复用本帧状态、连接和订阅快照。
    DrawTopicRuntimeTable(state, snapshot, subscription_by_topic, now, scale);  // 绘制下行 topic 统计表，传入统一 now 和缩放。

    DrawCommandAudit(now, scale);  // 绘制可折叠的指令审计表。
    DrawMetadataTable(scale);  // 绘制可折叠的静态消息元数据表。

    ImGui::End();  // 结束主调试窗口，与成功的 Begin 配对。
    if (!window_open) {  // End 后检查关闭按钮状态。
        g_protocol_panel_visible = false;  // 用户点击右上角关闭时清除全局标志，使 IsProtocolPanelVisible 下一帧返回 false。
    }
}

/**
 * @brief 查询 F3 协议面板当前是否可见。
 * @return true 表示浮窗正在显示；盲操覆盖层据此让位，避免两层 HUD 叠字。
 */
bool IsProtocolPanelVisible() {
    return g_protocol_panel_visible;  // 直接返回文件作用域的可见标志，不依赖窗口是否被折叠或裁剪。
}

}  // namespace RoboGo::panel
