// team_util.hpp：阵营判断、己方阵营默认值与雷达 ID 排列的共享工具。
// 上游：State 中的己方静态身份与雷达消息；下游：地图、雷达面板和其他需要区分红蓝方的 UI。
// 线程模型：只读 State 与常量并返回值，不修改状态，可在主线程之外只读调用；State 本身的并发安全由调用方保证。
// 头文件包含守卫：防止同一头文件被重复包含。
#pragma once

// 预编译头：集中包含标准库与第三方头。
#include <pch.hpp>
// State 完整定义（robot_static_status / radar_info_to_client）。
#include "main_window.hpp"
// kRadarRobotIds* 雷达槽位常量。
#include "app/robot_registry.hpp"
// std::vector：雷达 robot_id 列表。
#include <vector>

// 团队/阵营相关的共享工具，消除各面板重复实现。
namespace RoboGo::app::team_util {

/**
 * @brief 判断一个 robot_id 属于哪一方：< 100 为红方，>= 100 为蓝方。
 * @param robot_id 协议机器人编号。
 * @return true=红方，false=蓝方。
 * @note 协议里蓝方编号统一是红方 +100，全仓所有阵营判断都应走这里，
 *       避免各处手写 "< 100" 造成口径漂移。
 * @note 纯函数：只读入参，不修改全局状态，可在任意线程调用。
 */
inline bool IsRedRobotId(uint32_t robot_id) {
    // 编号 1~99 为红方；100 及以上为蓝方（实际蓝方通常为红方 +100）。
    return robot_id < 100;
}

/**
 * @brief 判断己方是否红方。
 * @param state 全局状态；通过 robot_static_status 读取己方编号。
 * @return 己方编号 <100 返回 true；缺少静态状态时按红方处理。
 * @note 缺数据时的红方默认值与顶部状态栏/其他面板一致。
 * @note 调用方必须先用 has_value() 守卫其他解引用；本函数内部已处理空 optional，
 *       但 RadarRobotIds 等函数仍要求 radar_info_to_client 已存在。
 */
inline bool WeAreRed(const State &state) {
    // 没有己方静态编号时按红方；有值时按 robot_id 判断。
    return !state.robot_static_status.has_value() || IsRedRobotId(state.robot_static_status->robot_id());
}

/**
 * @brief 把雷达槽位映射成 robot_id 列表（2027 标准是 8 槽位：对方 1/3/4/7 + 己方 1/3/4/7，红/蓝在前两种排序）。
 * @param state 全局状态，必须已经包含 radar_info_to_client。
 * @param we_red 己方是否红方，决定返回列表中红/蓝双方的排列顺序。
 * @return 按协议显示顺序排列的 robot_id 副本。
 * @note 判据是 robots_info_size()：2027 协议 2.2.19 每次只发 8 台，所以正常都走 8 槽位表；
 *       ≥12 的 12 槽位表只为兼容旧版本/第三方 12 槽位实现保留，实际比赛不会命中。
 *       两套表都不含 5/105——5 号步兵仍存在，但雷达不上报 5；12 槽位表里的 2/102 是保留位、6/106 是空中系统。
 * @note 纯函数：只读入参，不修改全局状态，可在任意线程调用。
 */
inline std::vector<uint32_t> RadarRobotIds(const State &state, bool we_red) {
    // 12 槽位表的两种阵营排列。
    using RoboGo::app::robot_registry::kRadarRobotIdsRedFirst;
    // 引入蓝方在前的 12 槽位兼容表。
    using RoboGo::app::robot_registry::kRadarRobotIdsBlueFirst;
    // 2027 标准 8 槽位表的两种阵营排列。
    using RoboGo::app::robot_registry::kRadarRobotIdsRedFirst8;
    // 引入蓝方在前的 8 槽位标准表。
    using RoboGo::app::robot_registry::kRadarRobotIdsBlueFirst8;
    // 调用方保证 optional 有值；这里解引用 protobuf 雷达消息以读取机器人数。
    const auto &radar = *state.radar_info_to_client;
    // 机器人数组达到 12 条时使用旧版兼容表。
    if (radar.robots_info_size() >= 12) {
        // 我方为红方时蓝方排在前，否则红方排在前（与地图打点/显示顺序一致）。
        return we_red ? std::vector<uint32_t>(kRadarRobotIdsBlueFirst.begin(), kRadarRobotIdsBlueFirst.end())
                      // 否则返回红方在前的 12 槽位表副本。
                      : std::vector<uint32_t>(kRadarRobotIdsRedFirst.begin(), kRadarRobotIdsRedFirst.end());
    }
    // 其余情况按 2027 的 8 槽位表返回，同样保持“对方在前、己方在后”的显示顺序。
    return we_red ? std::vector<uint32_t>(kRadarRobotIdsBlueFirst8.begin(), kRadarRobotIdsBlueFirst8.end())
                  // 否则返回红方在前的 8 槽位表副本。
                  : std::vector<uint32_t>(kRadarRobotIdsRedFirst8.begin(), kRadarRobotIdsRedFirst8.end());
}

}  // namespace RoboGo::app::team_util
