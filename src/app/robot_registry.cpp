// robot_registry.cpp：把协议 robot_id 转为日志/事件使用的阵营与兵种短名。
// 上游：MQTT 消息中的机器人 ID 文本；下游：事件日志、Toast 与 UI 文案。
// 线程模型：纯解析与字符串构造，只读常量，可在任意线程调用；未知/非法 ID 不抛异常。
// 机器人 ID 与显示名的映射实现。
#include "app/robot_registry.hpp"
// 无异常整数解析（from_chars + std::expected）
#include "app/number_parser.hpp"
// IsRedRobotId：阵营判定单一来源
#include "app/team_util.hpp"
#include "logging/logging.hpp"
namespace RoboGo::app::robot_registry {

/**
 * @brief GetRobotName
 * @note 纯函数：只读入参，不修改全局状态，可在任意线程调用。
 */
std::string GetRobotName(const std::string &robot_id) {
    // 空字符串无法解析为协议编号，先记录异常输入。
    if (robot_id.empty()) {
        // 警告中明确指出收到空 ID，便于排查上游字段缺失。
        SPDLOG_WARN("收到空机器人ID");
        // 返回统一兜底名称。
        return "未知机器人";
    }

    // 不抛异常，失败带具体原因
    const auto parsed_id = RoboGo::app::ParseInteger<int>(robot_id);
    // expected 不含值表示整数格式、范围或尾随字符不合法。
    if (!parsed_id.has_value()) {
        // 记录原始 ID 与具体解析失败原因。
        SPDLOG_WARN("机器人ID解析失败 robot_id={} reason={}", robot_id,
                    // 参数续行：解析错误文本。
                    RoboGo::app::ToString(parsed_id.error()));
        // 解析失败同样使用“未知机器人”，避免 UI 出现空名称。
        return "未知机器人";
    }
    // 解析成功后取出 int 编号。
    const int id = *parsed_id;

    // 按编号是否小于 100 判断红/蓝阵营。
    const bool is_red = team_util::IsRedRobotId(static_cast<uint32_t>(id));
    // 换算成 1~11 的兵种编号
    const int num = is_red ? id : id - 100;
    // 红方直接使用原编号，蓝方减去 100 得到兵种/建筑序号。
    const std::string prefix = is_red ? "红" : "蓝";

    // 日志/Toast 用短名：红1 / 红3 / 蓝3 / 红基地 / 红前哨，避免长串兵种名挤满事件流。
    // 建筑编号按 2027 协议附录二：10 = 基地，11 = 前哨（注意不是 12，2026 的 12 已经改了）。
    if (num >= 1 && num <= 9) {
        // 1~9 号战斗/特殊单位返回“阵营+序号”的短名。
        return prefix + std::to_string(num);
    }
    // 10 号在 2027 协议中为基地。
    if (num == 10) {
        // 返回带阵营前缀的基地名称。
        return prefix + "基地";
    }
    // 11 号在 2027 协议中为前哨。
    if (num == 11) {
        // 返回带阵营前缀的前哨名称。
        return prefix + "前哨";
    }
    // 其他未特判编号保留数字并加“号”，避免丢失可诊断信息。
    return prefix + std::to_string(num) + "号";
}

}  // namespace RoboGo::app::robot_registry

