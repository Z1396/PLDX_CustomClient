// 比赛展示文案：阶段码、建筑名等「协议数值 -> 中文」的唯一来源。
// 各面板只读这里，避免同一个阶段码在顶部状态栏和指挥台各写一份、改文案时漏改。
//
// 线程模型：纯函数，可在任意线程调用；返回静态字符串，无分配。
#pragma once

// uint32_t：协议阶段码类型。
#include <cstdint>

namespace RoboGo::app::match_display {

/**
 * @brief 把比赛阶段码转换为中文显示名。
 * @param stage GameStatus.current_stage 的协议值。
 * @return 静态中文文案；未知阶段返回“未知阶段”。
 * @note 对应协议 2.2.3 GameStatus.current_stage：
 *       0 未开始 / 1 准备 / 2 自检 / 3 五秒倒计时 / 4 比赛中 / 5 结算。
 */
inline const char *StageName(uint32_t stage) {
    // 按协议阶段码逐分支返回文案。
    switch (stage) {
        // 尚未开赛。
        case 0: return "未开始比赛";
        // 赛前准备。
        case 1: return "准备阶段";
        // 裁判系统自检。
        case 2: return "裁判系统自检";
        // 开局前五秒倒计时。
        case 3: return "五秒倒计时";
        // 比赛进行中。
        case 4: return "比赛中";
        // 比赛结算。
        case 5: return "比赛结算中";
        // 未来协议新增或非法值：明确显示未知，不伪装成某个已知阶段。
        default: return "未知阶段";
    }
}

}  // namespace RoboGo::app::match_display
