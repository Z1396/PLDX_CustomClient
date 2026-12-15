# 2027 协议高风险语义与代码消费对照

> 依据：`proto/messages.proto` 内注释（提取自官方 2027 V1.0.0 §2.2）、本仓库实现、
> 《RM2027-通信后端对比分析报告》与目标项目 `docs/V1.0.0-变更分析.md` 的交叉核对。
> 本文不复制官方原文；页码级引用以官方 PDF 为准。

## 1. 必须警惕的语义变化

| 字段 | 风险 | 当前处理 | 消费位置 |
|---|---|---|---|
| `GlobalUnitStatus.base_shield` / `enemy_base_shield` | 字段名仍是 shield，2027 语义已变为「基地阵地控制状态」（1 己方完全 / 2 对方临时…） | 注释明确标注；未按护盾值使用 | `handlers_match.cpp` → 顶部胶囊 |
| `GlobalUnitStatus.robot_health` | 元素数由 10 变为 8（己方 1/3/4/7 + 对方 1/3/4/7） | 发送校验允许 0 或 8；接收按下标映射 8 槽 | `handlers_match.cpp`、小地图/状态面板 |
| 机器人最大血量 | `GlobalUnitStatus` 只给当前血量，不携带 max；中途接入时血条会把残血画成满血 | 按 2027 规则基础值兜底（重装 400，科技核心 1/2/3 级升至 450/500/600；步兵 250；哨兵 600），敌方的最大血量靠观测值向上修正 | `robot_registry.hpp`、`handlers_match.cpp` |
| `GameStatus.end_reason` | 9 项改为 7 项且整体重编号 | 文案表按 2027 编号维护，未知值回退 | `handlers_match.cpp`、事件文案 |
| `Event.event_id` | 大量编号复用（5/6 改为前哨阵地控制，7/8 改为基地控制方） | 文案表按 2027 维护；QoS1 重投 1 秒窗口去重 | `event_formatter.cpp`、`event_dedup.cpp` |
| `RadarInfoToClient` | proto 代码块与字段表存在 nested/packed 歧义 | 默认 nested；`--radar-wire-format flat` 切 24 个 packed uint32 | `radar_wire.cpp`、`handlers_ui.cpp` |
| `RobotModuleStatus` | 17mm/42mm 发射机构更名为「测速模块」，proto 字段名未变 | 仅按字段语义展示，不按旧名推断 | 状态面板 |
| 机器人 ID | 2/102 为保留位；1=重装、3/4=步兵、5=废弃步兵、6=空中系统、7=哨兵、8=飞镖、9=雷达；蓝方为红方 +100 | 登录只提供常用操作手槽位（1/3/4/6）；ID 映射集中在 `robot_registry` | `start_panel.cpp`、`team_util.hpp` |
| `CustomControl` | data 上限 30→60 字节 | 发送校验 60B | `outgoing_validator.cpp` |
| `MapClickInfo/Cmd.robot_id` | 固定 7 字节 | 发送校验 7B；群发填 7 个 0 | `outgoing_validator.cpp`、`keyboard_mouse_state_manager.cpp` |

## 2. 频率与触发约束

| 消息 | 官方频率 | 代码处理 |
|---|---|---|
| `KeyboardMouseControl` | 75Hz | 独立线程 14ms≈71Hz |
| `CustomControl` | 75Hz（本队私有包按 10Hz 下发） | `custom_control_payload` 100ms 节流 |
| `CustomByteBlock` | 50Hz | 已订阅并保存最近一帧；仅接收 ≤300B，超限包在 F3 标记「超限」且不覆盖有效值 |
| `GameStatus` | 5Hz | 原样覆盖 |
| `GlobalUnitStatus` 等 | 1Hz | 原样覆盖 |
| `MapClickCmd`、`DartCommand`、`RuneActivateCommand`、`SentryCtrlCommand` 等 | 触发式，≤10Hz | Rune 本地 10Hz 限频；其余由 UI 操作触发 |

## 3. 线上格式兼容

- **雷达**：nested 为默认（与既有实现/第三方一致）；flat 仅显式配置，不做自动猜测。
- **JSON/日志**：始终使用规范结构，不随线格式变化。
- **配置持久化**：`config.toml`（运行目录优先，其次可执行文件同目录）的 `[radar] wire_format`；命令行显式参数优先并写回。

## 4. 升级步骤（2027 → 下一版）

1. 用官方新版字段表更新 `proto/messages.proto`，把删除字段设为 `reserved`。
2. 重新生成 `gen/`，更新 `message_metadata.cpp` 的频率/方向/字段摘要。
3. 按 `check_protocol.py` 的失败项修订阅表与元数据。
4. 对照本文逐条核对语义变化，更新 handler、文案表与 UI 消费点。
5. 补边界测试：新增/变更字段的长度、数量、枚举与触发频率。
6. 更新 `docs/TEST-REPORT.md` 与 `docs/FIELD-CHECKLIST.md`，标注未验证项。

## 5. 证据与限制

- 本仓库未持有官方 PDF 原文，页码级核对依赖团队规则文档；本文只记录代码可见事实与已交叉确认的语义。
- 真实裁判系统对 `RadarInfoToClient` 的实际写法、SUBACK QoS 与保留字段行为，需现场抓包确认。
