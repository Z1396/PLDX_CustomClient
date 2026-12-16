// 主 HUD 顶部区声明：绘制状态胶囊、双方队伍条，以及判罚/事件浮层。
#pragma once

// 提供 State 全局状态类型；本模块只读 GameStatus、GlobalLogisticsStatus、
// GlobalUnitStatus、RobotStaticStatus、红蓝机器人数组、判罚与事件 toast。
#include "main_window.hpp"
// 绘制主 HUD 顶部区（全视口无交互覆盖层，元素按定稿绝对坐标自绘）。
// 绘制顺序：居中比分/阶段/金币/状态胶囊，再画左侧红方与右侧镜像蓝方队伍条。
void ShowHeaderPanel(const State &state);

// 绘制判罚横幅：顶部居中的无交互提示条，显示判罚类型与本地倒计时；无生效判罚时什么都不画。
void ShowPenaltyBanner(const State &state);

// 绘制顶部事件提示层：把重要 Event 以短暂浮层堆叠显示（飞镖命中、基地遭攻击、装配结果等）。
void ShowEventToasts(const State &state);

// 绘制控制链路告警条：比赛模式下 300ms 无成功 KeyboardMouseControl 上报时显示红色横幅。
// 由控制看门狗置位；断链、发布失败、上报线程异常都会触发，恢复后自动消失。
void ShowControlHealthBanner();
