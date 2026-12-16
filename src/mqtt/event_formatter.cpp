// 1) FormatEventText：把协议 2.2.x 的 Event(event_id + param) 翻成中文战况文案；
// 2) PushEventToast：按事件重要度决定是否入队顶部提示，并维护队列长度与过期。
// 数据流：由 MQTT handler 在解析出 Event 消息后调用；FormatEventText 只读 Event 返回
// std::string，PushEventToast 会写 State::event_toasts（UI 层再只读消费）。
// 设计要点：
// · 事件 ID 1~16 逐个 switch，每个分支都对 param 做格式兜底：参数缺逗号、取值未知时
// 一律把原始值拼进文案（如「未知事件: ID=99, 参数=xyz」），绝不静默丢弃——
// 赛场出现新协议扩展时要能靠日志补全处理；
// · robot_id → 中文名统一查 app/robot_registry::GetRobotName，不在本文件硬编码编号；
// · 提示定级 level 0 普通 / 1 重要 / 2 危急，-1 表示只进日志不弹提示；
// 队列先剔除超过 6 秒的旧项（与渲染端淡出时长一致），再追加，最后裁到最多 6 条；
// · 时间统一用 steady_clock，不受系统时间调整影响。
// 依赖：messages.pb.h、app/robot_registry.hpp、logging/logging.hpp。
// 注意：本文件是唯一写 event_toasts 的地方；渲染端（header_panel.cpp）只读。
// Event 消息文案翻译与顶部提示入队实现。
// 线程模型：FormatEventText/EventLogLevel 为纯函数；PushEventToast 仅由主线程 Event handler
// 调用并写 State::event_toasts，UI 随后只读消费，因此队列本身不加锁。
// 不变量：未知 ID/参数必须保留原值；日志级别与 Toast 级别是两套映射；Toast 最多 6 条，
// 只在新事件入队前按 steady_clock 清理超过 6000ms 的旧项，没有后台定时清理线程。
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <google/protobuf/message.h>
#include <messages.pb.h>
// [/pch-split]
#include "mqtt/event_formatter.hpp"
// GetRobotName：robot_id -> 中文名
#include "app/robot_registry.hpp"
#include "logging/logging.hpp"
// MQTT 事件展示逻辑所属命名空间。
namespace RoboGo::mqtt {

using RoboGo::app::robot_registry::GetRobotName;  // 复用机器人编号到中文名的唯一映射，避免在事件文件复制阵营/兵种表。

// 匿名命名空间：仅供本文件事件文案拆分参数使用。
namespace {

    // 把形如 "a,b" 的参数按首个逗号拆成两段；找不到逗号返回空。
    // 思路：只按第一个逗号分割，第二段允许再含逗号，保持原始参数不被二次解释。
    // 返回值：pair(first, second) 或 nullopt，调用方必须判 has_value() 再做兜底文案。
    std::optional<std::pair<std::string, std::string>> SplitByComma(const std::string &param) {  // 返回首逗号前后的两段；无逗号为 nullopt，空段也会原样保留。
        const size_t comma_pos = param.find(',');  // 只找第一个逗号，后续逗号留在 second 中。
        if (comma_pos == std::string::npos) {  // 参数不满足最基本的两段格式。
            return std::nullopt;  // 通知调用方使用原始参数兜底。
        }
        return std::make_pair(param.substr(0, comma_pos), param.substr(comma_pos + 1));  // first 不含逗号，second 跳过首个逗号但保留其余原文。
    }

}  // namespace

/**
 * @brief 把 Event(event_id + param) 翻成中文战况文案。
 * @param event 已反序列化的 protobuf 消息（只读）。
 * @note 思路：按 1~16 逐个 switch；带参数的分支统一走 SplitByComma 或字符串比对，参数格式不符、取值未知、ID 未识别时一律把原始值拼进文案，保证赛场出现新协议扩展时能靠日志定位，
 *        而不是静默丢信息。
 * @return 可直接写进日志/事件流的 std::string。
 */
std::string FormatEventText(const Event &event) {
    std::string text;  // 准备返回值；每个 switch 分支负责赋值。
    switch (event.event_id()) {  // 按 Event 字段 1 的 int32 编号分发；当前协议定义 1~16。
        // 击杀事件：协议规定「参数 1 = 被击杀者，参数 2 = 击杀者」，如 "1,101" 表示 101 击毁 1
        case 1: {
            const auto parts = SplitByComma(event.param());  // 击杀参数按“被击杀者,击杀者”拆分。
            if (parts.has_value()) {  // 格式正确时翻译两个机器人 ID。
                // 注意顺序：first 是被击杀者，second 才是击杀者。用「×」代替「击杀了」，
                // 例：蓝1 × 红1，既短又符合击杀流的阅读习惯。
                text = GetRobotName(parts->second) + " × " + GetRobotName(parts->first);  // second 是击杀者、first 是被击杀者；GetRobotName 负责编号到名称。
            } else {  // 缺少逗号等格式错误：保留原始 param。
                // 参数格式不符合预期（没有逗号）时原样附上
                text = "击杀事件: " + event.param();  // 原始参数直接进入文案，不猜测击杀关系。
            }
            // 结束 event_id=1 分支，继续 switch 之后的返回。
            break;
        }
        // 前哨站被摧毁（红方前哨站为 11，蓝方前哨站为 111）
        case 2: {
            const std::string &param = event.param();  // case 2：前哨站目标 ID 字符串。
            std::string target_name;  // 准备被摧毁前哨的显示名。
            if (param == "11") {  // 协议规定 11 为红方前哨站。
                target_name = "红前哨";  // 映射为红前哨。
            } else if (param == "111") {  // 协议规定 111 为蓝方前哨站。
                target_name = "蓝前哨";  // 映射为蓝前哨。
            } else {  // 大能量机关参数无法拆分时保留原文。
                // 未知 ID 时附上原始值，便于排查
                target_name = "前哨" + param;  // 未知 ID 不丢弃，拼接原始参数。
            }
            text = target_name + "被摧毁";  // 生成前哨摧毁事件文本。
            // 结束 event_id=2 分支，避免落入后续事件。
            break;
        }
        // 大能量机关激活成功（参数形如 "10,9.6"：激活臂数,平均环数）
        case 3: {
            const auto parts = SplitByComma(event.param());  // 大能量机关参数按“成功臂数,平均环数”拆分。
            if (parts.has_value()) {  // 格式正确时分别输出臂数和平均环数。
                text = "大能量机关: " + parts->first + " 臂 / " + parts->second + " 环";  // first 为激活成功臂数，second 为平均环数（浮点文本原样保留）。
            } else {  // 飞镖参数无法拆分时保留原文。
                text = "大能量机关: " + event.param();  // 参数异常时输出原始值。
            }
            // 结束 event_id=3 分支。
            break;
        }
        // 能量机关进入已激活状态（1 小能量机关，2 大能量机关）
        case 4: {
            const std::string &param = event.param();  // case 4：能量机关激活类型字符串。
            if (param == "1") {  // 能量机关类型 1：小能量机关。
                text = "小能量机关激活";  // 编号 1 的固定文案。
            } else if (param == "2") {  // 能量机关类型 2：大能量机关。
                text = "大能量机关激活";  // 编号 2 的固定文案。
            } else {  // 前哨 ID 非 11/111：保留未知目标值。
                text = "能量机关激活: " + param;  // 未知激活类型保留原始参数。
            }
            // 结束 event_id=4 分支。
            break;
        }
        // R 前哨阵地改变控制状态（1 红临时 / 2 红完全 / 3 蓝临时 / 4 蓝完全）
        case 5: {
            const std::string &param = event.param();  // case 5：R 前哨控制状态字符串。
            std::string state_name;  // 准备阵地控制状态名。
            if (param == "1") state_name = "红临时";  // 状态 1：红方临时控制。
            else if (param == "2") state_name = "红完全";  // 状态 2：红方完全控制。
            else if (param == "3") state_name = "蓝临时";  // 状态 3：蓝方临时控制。
            else if (param == "4") state_name = "蓝完全";  // 状态 4：蓝方完全控制。
            else state_name = "未知(" + param + ")";  // 未知状态码原文保留。
            text = "红前哨: " + state_name;  // case 5 固定添加“红前哨”前缀；此处仅描述代码实际输出。
            // 结束 event_id=5 分支；R/B 前缀与状态码的对应关系需作者对照协议确认。
            break;
        }
        // B 前哨阵地改变控制状态（参数含义与 case 5 相同）
        case 6: {
            const std::string &param = event.param();  // case 6：B 前哨控制状态字符串。
            std::string state_name;  // 准备阵地控制状态名。
            if (param == "1") state_name = "红临时";  // 状态 1：红方临时控制。
            else if (param == "2") state_name = "红完全";  // 状态 2：红方完全控制。
            else if (param == "3") state_name = "蓝临时";  // 状态 3：蓝方临时控制。
            else if (param == "4") state_name = "蓝完全";  // 状态 4：蓝方完全控制。
            else state_name = "未知(" + param + ")";  // 未知状态码原文保留。
            text = "蓝前哨: " + state_name;  // case 6 固定添加“蓝前哨”前缀；状态码仍按 1~4 解释。
            // 结束 event_id=6 分支；R/B 命名及状态码语义需作者确认。
            break;
        }
        // R 基地阵地改变控制方（1 红完全 / 2 蓝临时）
        case 7: {
            const std::string &param = event.param();  // case 7：R 基地控制状态字符串。
            if (param == "1") {  // R 基地参数 1：红方完全控制。
                text = "红基地: 红完全";  // case 7 参数 1 的完整含义。
            } else if (param == "2") {  // R 基地参数 2：蓝方临时控制。
                text = "红基地: 蓝临时";  // case 7 参数 2 的完整含义。
            } else {  // 能量机关类型非 1/2：保留原值。
                text = "红基地: 未知(" + param + ")";  // 其他参数按未知控制状态展示。
            }
            // 结束 event_id=7 分支；参数编号与控制方/控制程度的对应关系需作者确认。
            break;
        }
        // B 基地阵地改变控制方（1 蓝完全 / 2 红临时）
        case 8: {
            const std::string &param = event.param();  // case 8：B 基地控制状态字符串。
            if (param == "1") {  // B 基地参数 1：蓝方完全控制。
                text = "蓝基地: 蓝完全";  // case 8 参数 1 的完整含义。
            } else if (param == "2") {  // B 基地参数 2：红方临时控制。
                text = "蓝基地: 红临时";  // case 8 参数 2 的完整含义。
            } else {  // 基地控制值未识别：保留原值。
                text = "蓝基地: 未知(" + param + ")";  // 其他参数按未知控制状态展示。
            }
            // 结束 event_id=8 分支；参数编号与控制方/控制程度的对应关系需作者确认。
            break;
        }
        // 飞镖命中（第一个参数命中方：1 红 / 2 蓝；第二个参数命中目标）
        case 9: {
            const auto parts = SplitByComma(event.param());  // 飞镖参数按“命中方,目标编号”拆分。
            if (parts.has_value()) {  // 格式正确时解析命中方与目标。
                const std::string side_name = (parts->first == "1") ? "红" : "蓝";  // 参数 1 为红方命中、2 为蓝方命中；当前其他值也按“蓝”显示，并非校验后的严格映射。
                const std::string &target = parts->second;  // 目标编号：1 前哨、2 基地固定、3 随机固定、4 随机移动、5 末端移动。

                std::string target_name;  // 准备被摧毁前哨的显示名。
                if (target == "1") target_name = "前哨";  // 目标 1：前哨站。
                else if (target == "2") target_name = "基地固定";  // 目标 2：基地固定目标。
                else if (target == "3") target_name = "基地随机固定";  // 目标 3：基地随机固定目标。
                else if (target == "4") target_name = "基地随机移动";  // 目标 4：基地随机移动目标。
                else if (target == "5") target_name = "基地末端移动";  // 目标 5：基地末端移动目标。
                else target_name = "目标" + target;  // 未知目标编号保留原文。

                text = side_name + "飞镖命中" + target_name;  // 拼接命中方与目标名。
            } else {  // 装配结果超出 0~8：保留原值。
                text = "飞镖命中: " + event.param();  // 缺少逗号时保留原始参数。
            }
            // 结束 event_id=9 分支；命中方非 "1" 即显示“蓝”是现有兜底，是否应保留未知值需作者确认。
            break;
        }
        // 对方飞镖闸门开启（无参数）
        case 10:
            text = "敌方飞镖闸门开启";  // event_id=10，无参数。
            // 结束无参数的 event_id=10 分支。
            break;
        // 基地遭到攻击（无参数，每次触发有 5s 内置冷却）
        case 11:
            text = "我方基地遭攻击";  // event_id=11，无参数；协议有 5 秒内置冷却。
            // 结束 event_id=11 分支；“我方”是否为固定视角文案需作者确认。
            break;
        // 对方前哨站停转（无参数）
        case 12:
            text = "敌方前哨停转";  // event_id=12，无参数。
            // 结束 event_id=12 分支。
            break;
        // 对方基地护甲展开（无参数）
        case 13:
            text = "敌方基地护甲展开";  // event_id=13，无参数。
            // 结束 event_id=13 分支。
            break;
        // 重装战亡临时激活，进入强制退出缓冲期（无参数）
        case 14:
            text = "重装战亡，进入强制退出缓冲";  // event_id=14，无参数。
            // 结束 event_id=14 分支。
            break;
        // 装配结果（0 成功 ~ 8 缓冲期到期强制结束）
        case 15: {
            const std::string &param = event.param();  // case 15：装配结果码字符串。
            // 装配结果名称。
            std::string result_name;
            if (param == "0") result_name = "成功";  // 装配结果 0。
            else if (param == "1") result_name = "拔出";  // 装配结果 1。
            else if (param == "2") result_name = "超时";  // 装配结果 2。
            else if (param == "3") result_name = "离开装配区过久";  // 装配结果 3。
            else if (param == "4") result_name = "重装战亡";  // 装配结果 4。
            else if (param == "5") result_name = "四级难度未满足完成协作时限";  // 装配结果 5。
            else if (param == "6") result_name = "主动退出";  // 装配结果 6。
            else if (param == "7") result_name = "完成装配但结算时未检测到有能量单元";  // 装配结果 7。
            else if (param == "8") result_name = "缓冲期到期，装配流程强制结束";  // 装配结果 8。
            else result_name = "未知结果(" + param + ")";  // 未知结果码保留原文。
            text = "装配: " + result_name;  // 添加统一的装配事件前缀。
            // 结束 event_id=15 分支；结果码 0~8 以现有协议文案为准，新增编码走未知兜底。
            break;
        }
        // 重装成功安装模块化 42mm 发射机构（无参数）
        case 16:
            text = "重装安装 42mm 发射机构";  // event_id=16，无参数。
            // 结束 event_id=16 分支。
            break;
        // 未识别的事件 ID：打印 ID 与原始参数，便于后续补全处理
        default:
            text = "未知事件: ID=" + std::to_string(event.event_id()) + ", 参数=" + event.param();  // 未识别 ID 同时保留数字编号和原始参数。
            // 结束 default 分支；未知事件仍会返回非空文案并进入后续日志流程。
            break;
    }
    return text;  // 返回独立文案，调用方可写日志、摘要或 Toast。
}

/**
 * @brief 事件写入系统日志时的级别（0 INFO / 1 WARNING / 2 ERROR）。
 * @note 摧毁、飞镖命中、基地攻击、重装战亡用红色；控制权、装配、护甲、42mm 等用琥珀色；
 *       普通击杀与能量机关保持 INFO。日志面板据此着色，重要事件不用逐字读也能定位。
 */
int EventLogLevel(const uint32_t event_id) {
    switch (event_id) {  // 日志级别只按 event_id 映射，不解析 param。
        // 前哨站被摧毁
        case 2:
        // 飞镖命中
        case 9:
        // 基地遭到攻击
        case 11:
        // 重装战亡进入缓冲期
        case 14:
            return 2;  // case 2/9/11/14：ERROR(2) 红色高亮。
        // 阵地控制权变更
        case 5: case 6: case 7: case 8:
        // 敌方飞镖闸门开启
        case 10:
        // 敌方前哨停转
        case 12:
        // 敌方基地护甲展开
        case 13:
        // 装配结果
        case 15:
        // 42mm 安装成功
        case 16:
            return 1;  // case 5~8/10/12/13/15/16：WARNING(1) 琥珀色。
        // 击杀、能量机关等
        default:
            return 0;  // default 及 case 1/3/4：INFO(0)。
    }
}

/**
 * @brief 按事件重要度决定是否把提示压入 State::event_toasts。
 * @param state 会被写入 event_toasts；event_id —— 用于定级；text —— 已翻好的文案。
 * @note 思路：level=-1 表示纯日志事件（能量机关等）直接返回；0 普通 / 1 重要 / 2 危急。入队前先 remove_if 掉超过 6 秒的旧项（与渲染端淡出时长一致），
 *        追加后若超过 6 条则丢最旧，防止长时间运行队列无限增长。
 */
void PushEventToast(State &state, uint32_t event_id, const std::string &text) {
    // -1 表示不提示（纯日志事件）
    int level = -1;  // -1 表示只写系统日志、不进入顶部提示。
    switch (event_id) {  // 日志级别只按 event_id 映射，不解析 param。
        // 击杀：普通提示
        case 1: level = 0; break;  // 击杀：普通提示。
        // 前哨站被摧毁：危急
        case 2: level = 2; break;  // 前哨摧毁：危急。
        // 阵地控制变更：重要
        case 5: case 6: case 7: case 8: level = 1; break;  // 四类阵地/基地控制权变化：重要。
        // 飞镖命中：危急（2027 命中会致盲并大幅扣血）
        case 9: level = 2; break;  // 飞镖命中：危急。
        // 对方飞镖闸门开启：重要
        case 10: level = 1; break;  // 敌方飞镖闸门开启：重要。
        // 基地遭到攻击：危急
        case 11: level = 2; break;  // 基地遭攻击：危急。
        // 对方前哨站停转：重要
        case 12: level = 1; break;  // 敌方前哨停转：重要。
        // 对方基地护甲展开：重要
        case 13: level = 1; break;  // 敌方基地护甲展开：重要。
        // 重装战亡进入缓冲期：危急
        case 14: level = 2; break;  // 重装战亡缓冲：危急。
        // 装配结果：重要
        case 15: level = 1; break;  // 装配结果：重要。
        // 模块化 42mm 安装成功：重要
        case 16: level = 1; break;  // 42mm 安装成功：重要。
        // 其余事件（能量机关等）只进日志，不弹提示
        default: break;  // 未登记事件保持 level=-1。
    }
    if (level < 0) {  // 纯日志事件在此短路。
        // 不获取时间、不清理也不追加 Toast；系统日志已由调用方另行写入。
        return;
    }
    const auto now = std::chrono::steady_clock::now();  // 使用单调时钟计算提示年龄。
    // 先剔除超过 6 秒的旧提示（与渲染端淡出时长一致），避免队列越积越长。
    state.event_toasts.erase(  // erase-remove 惯用法，真正删除过期元素。
            std::remove_if(state.event_toasts.begin(), state.event_toasts.end(),  // 把待保留提示前移，返回新的逻辑结尾。
                           [&now](const EventToast &toast) {  // 谓词捕获当前时刻，逐条检查年龄。
                               return std::chrono::duration_cast<std::chrono::milliseconds>(now - toast.time).count() > 6000;  // 严格超过 6000ms 才删除；等于 6000ms 仍保留到下一次写入。
                           }),  // 结束 remove_if，逻辑结尾传给 erase。
            state.event_toasts.end());  // 删除从新逻辑结尾到原 vector 末尾的过期项。
    state.event_toasts.push_back(EventToast{text, now, level});  // 追加新提示，字段顺序为正文、本地时刻、级别。
    if (state.event_toasts.size() > 6) {  // 超过 6 条时需要限制队列长度。
        // 同时最多保留 6 条，丢弃最旧
        state.event_toasts.erase(state.event_toasts.begin());  // 删除最旧的队首元素；vector 保持时间顺序。
    }
}

}  // namespace RoboGo::mqtt
