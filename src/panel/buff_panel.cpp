// buff_panel.cpp：增益/Buff 状态面板的实现。
//
// 数据流：只读 State::active_buffs，以 robot_static_status 的 robot_id 过滤本车；
// 剩余时间按 buff_left_time 减去距 update_time 的单调时钟流逝秒数估算。
// 不变量：只显示未过期且属于本车的条目；buff_max_time 为进度条分母，
// active_buffs 的清理与限长由 State 维护方负责，本文件不发送任何上行指令。
// 布局：浮动无背景窗口，进度条宽度取当前内容区，高度使用 ImGui 默认帧高，
// 整体位置和 DPI 适配由主窗口布局与 ImGui 主题负责。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include "imgui.h"
#include "imgui_internal.h"
#include <messages.pb.h>
// [/pch-split]
// 引入本面板对应的头文件（含函数声明与依赖）
#include "buff_panel.hpp"
/**
 * @brief 根据 Buff 类型与等级生成展示名称（如「攻击增益 +1」「防御增益 -1」）。
 * @note 思路：先按类型给出基础名，再追加符号化的等级与单位（% 或 /s）。
 */
// buff_type：增益种类编号；buff_level：带符号等级
std::string GetBuffName(uint32_t buff_type, int32_t buff_level) {
    // 用于逐段拼接最终的展示名称
    std::string name;
    // 按增益类型分支拼接基础名称
    switch (buff_type) {
        // 类型 1：攻击增益
        case 1:
            // 基础名称为「攻击增益」
            name = "攻击增益";
            // 跳出 switch
            break;
        // 类型 2：防御增益（区分正负等级）
        case 2:
            // 负等级显示「负防御增益」
            name = buff_level >= 0 ? "防御增益" : "负防御增益";
            // 跳出 switch，进入统一的后缀拼接
            break;
        // 类型 3：射击热量冷却增益
        case 3:
            // 基础名称：射击热量冷却
            name = "射击热量冷却增益";
            // 跳出 switch
            break;
        // 类型 4：底盘功率增益
        case 4:
            // 基础名称：底盘功率
            name = "底盘功率增益";
            // 跳出 switch
            break;
        // 类型 5：回血增益
        case 5:
            // 基础名称：回血
            name = "回血增益";
            // 跳出 switch
            break;
        // 类型 6：可兑换允许发弹量（直接返回，无等级后缀）
        case 6:
            // 该类型不带等级概念，直接返回固定文案
            return "可兑换允许发弹量";
        // 类型 7：地形跨越增益（直接返回，无等级后缀）
        case 7:
            // 该类型不带等级概念，直接返回固定文案
            return "地形跨越增益";
        // 未知类型兜底
        default:
            // 未知类型兜底文案，避免返回空串
            return "未知增益";
    }

    // 取等级绝对值用于显示
    int level = std::abs(buff_level);
    // 名称与等级之间加一个空格
    name.push_back(' ');
    // 正等级带 +，负等级带 -
    name.push_back(buff_level >= 0 ? '+' : '-');
    // 追加等级数值（转字符串）
    name.append(std::to_string(level));
    // 类型 3 为冷却类，单位用 /s
    if (buff_type == 3) {
        // 射击热量冷却增益 - 直接值
        // 冷却类为每秒冷却值，单位用 /s
        name.append("/s");
    // 其余类型均为百分比
    } else {
        // 百分比类型
        // 其余增益为百分比
        name.push_back('%');
    }  // 单位后缀分支结束

    // 返回拼接完成的名称
    return name;
}  // 返回拼接完成的完整名称

/**
 * @brief 根据 Buff 类型返回对应展示颜色，便于按种类区分。
 */
// 参数 buff_type：增益种类编号；返回 ImVec4(R,G,B,A) 颜色（分量 0~1）
ImVec4 GetBuffTypeColor(uint32_t buff_type) {
    // 按类型返回固定调色板颜色（RGBA 分量取值 0~1）
    switch (buff_type) {
        // 攻击增益 - 红色
        case 1:
            // R 通道高 = 红色
            return {1.0f, 0.3f, 0.3f, 1.0f};
        // 防御增益 - 蓝色
        case 2:
            // B 通道高 = 蓝色
            return {0.3f, 0.5f, 1.0f, 1.0f};
        // 射击热量冷却增益 - 橙色
        case 3:
            // R/G 高、B 低 = 橙色
            return {1.0f, 0.7f, 0.2f, 1.0f};
        // 底盘功率增益 - 黄色
        case 4:
            // R/G 高 = 黄色
            return {1.0f, 1.0f, 0.3f, 1.0f};
        // 回血增益 - 绿色
        case 5:
            // G 通道高 = 绿色
            return {0.3f, 1.0f, 0.3f, 1.0f};
        // 可兑换允许发弹量 - 紫色
        case 6:
            // R/B 高 = 紫色
            return {0.7f, 0.3f, 1.0f, 1.0f};
        // 地形跨越增益 - 青色
        case 7:
            // G/B 高 = 青色
            return {0.3f, 1.0f, 1.0f, 1.0f};
        // 未知类型兜底
        default:
            // 灰色
            return {0.7f, 0.7f, 0.7f, 1.0f};
    }
}  // 返回选中的颜色

/**
 * @brief 绘制当前机器人已激活 Buff 列表，含名称、剩余时间进度条与秒数。
 * @note 思路：取当前 robot_id 过滤 active_buffs，按本地经过时间推算剩余秒数并绘制进度条。
 */
// state：全局状态（含静态状态与激活 Buff 列表）
void ShowBuffPanel(const State &state) {
    // 无装饰/不可移动/无背景/不保存设置的浮动窗口
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                                    // 不可拖动 + 透明背景，作为覆盖层使用
                                    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                                    // 不写入 imgui.ini，布局完全由代码控制
                                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;

    // 创建窗口失败（被折叠）则结束
    if (!ImGui::Begin("BuffPanel", nullptr, window_flags)) {
        // 配对 End，避免状态不一致
        ImGui::End();
        // 直接返回，不绘制内容
        return;
    }

    // 可用内容宽度，用于进度条满宽
    ImVec2 content_avail = ImGui::GetContentRegionAvail();
    // 进度条高度（细条）
    float progress_bar_height = 3.0f;

    // Panel title
    // 白色标题文字
    ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "Buff 状态");
    // 标题下方画一条分隔线
    ImGui::Separator();

    // 标题与列表之间留空
    ImGui::Spacing();

    // Get current robot ID
    // 无静态状态则视为 0
    uint32_t current_robot_id = state.robot_static_status.has_value() ? state.robot_static_status->robot_id() : 0;

    // 没有任何激活 Buff 时给出占位提示
    if (state.active_buffs.empty()) {
        // 灰色提示文字
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "无激活的 Buff");
        // 提前返回前结束 Buff 窗口，避免遗漏 End。
        ImGui::End();
        // 无内容可绘制
        return;
    }

    // Get current time for countdown
    // 以当前时刻计算已流逝时间
    auto now = std::chrono::steady_clock::now();

    // Display each buff for current robot only
    // 遍历所有激活 Buff
    for (const auto &buff_entry: state.active_buffs) {
        // 取出本次 Buff 数据
        const Buff &buff = buff_entry.buff;

        // Only show buffs for current robot
        // 仅显示属于本车的 Buff
        if (buff.robot_id() != current_robot_id) {
            // 非本车则跳过
            continue;
        }

        // 生成带等级的名称
        std::string buff_name = GetBuffName(buff.buff_type(), buff.buff_level());
        // 取类型对应颜色
        ImVec4 buff_color = GetBuffTypeColor(buff.buff_type());

        // Calculate elapsed time and remaining time
        // 自上次更新至今的秒数
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - buff_entry.update_time).count();
        // 剩余时间 = 原始剩余 - 流逝
        int remaining_time = static_cast<int>(buff.buff_left_time()) - static_cast<int>(elapsed);

        // Skip if expired (should have been removed above, but double check)
        // 已过期则跳过（双保险）
        if (remaining_time <= 0) {
            // 不绘制过期 Buff
            continue;
        }

        // 剩余比例 = 剩余秒数 / 最大秒数，取值 0~1
        float time_ratio = static_cast<float>(remaining_time) /
                           // 剩余/最大，作为进度比例
                           static_cast<float>(buff.buff_max_time());

        // Buff name with level included in the name
        // 带颜色显示名称
        ImGui::TextColored(buff_color, "%s", buff_name.c_str());

        // Time progress bar
        // 进度条使用 Buff 颜色
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, buff_color);
        // 绘制进度条：比例 + 满宽×细高 + 空覆盖文本
        ImGui::ProgressBar(time_ratio, ImVec2(content_avail.x, progress_bar_height), "");
        // 恢复进度条颜色样式
        ImGui::PopStyleColor();

        // Time text
        // 显示剩余/最大秒数
        ImGui::Text("%d/%d 秒", remaining_time, buff.buff_max_time());

        // 各 Buff 条目之间留空
        ImGui::Spacing();
    }

    // 结束 Buff 面板窗口；空列表提前返回的分支已在上方单独 End。
    ImGui::End();
}
