# 需求—任务—验收—证据追踪表

> 对应《RM2027-通信后端对比分析报告》F01–F22。状态：完成 / 部分 / 阻塞 / 维持现状。
> 证据路径均相对仓库根目录；外部硬件项在测试报告中单列。

| ID | 报告结论 | 任务 | AC | 状态 | 证据 |
|---|---|---|---|---|---|
| F01 | 发送前集中校验 | Task 1 | AC-1 | 完成 | `outgoing_validator.*` + PublishCommand 门禁；三条直发路径已收敛 |
| F02 | 固定 VPS/SPS/PPS | Task 5 | AC-3 | 完成（真实流待现场） | `resources/hevc_param_sets_2026.h265`、`video_decoder.*` |
| F03 | 全链路统计 | Task 4 | AC-3 | 完成 | `video_stats.*`、`perf_stats.*`、F12 |
| F04 | RuneActivateCommand 入口 | Task 6 | AC-4 | 完成 | `command_sender.hpp`、`commander_panel.cpp`、`RuneCommandTests` |
| F05 | 雷达双线上格式 | Task 7 | AC-4 | 完成（官方实机待现场） | `radar_wire.*`、`--radar-wire-format` |
| F06 | 多 codec 探测 | Task 8 | AC-4 | 完成（本地能力；真实码流待现场） | `video_decoder.*`、`--video-codec`；HEVC/H264/MJPEG |
| F07 | 协议元数据 | Task 9 | AC-5/8 | 完成 | `message_metadata.*` |
| F08 | JSON/字段检查器 | Task 9 | AC-5 | 部分（只读字段摘要，无任意 JSON 编辑） | `protocol_panel.*` |
| F09 | 场景回放 | Task 10 | AC-5 | 完成 | `tools/mock_rm_server.py`、`examples/scenarios/hud_demo.json` |
| F10 | UDP 故障注入 | Task 11 | AC-6 | 完成 | `tools/udp_weaknet_proxy.py`、`tests/test_python_tools.py` |
| F11 | 视频发送/编码矩阵 | Task 12 / 12b | AC-6 | 完成 | `tools/hevc_udp_sender.py`；`tests/hevc_encode_matrix.cpp` 7/7 |
| F12 | 独立 C++ SDK | Task 15 / 15b | AC-7 | 完成（真实码流待现场） | `sdk/`；`rm2027_video_test`、Python numpy 拉帧 |
| F13 | C ABI / Python | Task 16 | AC-7 | 完成（消息） | `sdk/include/rm2027_sdk/rm2027_c.h`、`sdk/python/rm2027_sdk.py` |
| F14 | 通用协议/图传面板 | Task 9 | AC-5 | 以 F3 只读页落地，不引入 PyQt | `protocol_panel.cpp` |
| F15 | 自研 broker 替换 | 维持现状 | — | 未替换（报告结论：不建议） | 仍用 async_mqtt + Python mock |
| F16 | 退避与重订阅 | Task 3 | AC-2 | 完成 | `reconnect_backoff.hpp`、`mqtt_client.cpp` |
| F17 | 测试矩阵 | Task 14 | AC-9/10 | 完成（本地自动化；CI 配置已就绪，远端未执行） | `tests/run_all.py`、`tests/results/latest.json`、`tests/results/smoke_ui.png`、`.github/workflows/ci.yml` |
| F18 | 协议生成/差异工具 | Task 13 | AC-8 | 完成 | `tools/check_protocol.py` |
| F19 | 协议调研/移植文档 | Task 13/18 | AC-8 | 完成 | `docs/PROTOCOL-NOTES.md`、`docs/MAINTENANCE.md` |
| F20 | 订阅 QoS1 / SUBACK | Task 2 | AC-2 | 完成 | `mqtt_client.*`；`granted_qos1=23` |
| F21 | clientID/上下线审计 | Task 10 | AC-5 | 仅测试工具 | `tools/mock_rm_server.py` |
| F22 | 元数据驱动 GUI | Task 9/18 | AC-5/8 | 部分（只读调试页，不自动生成编辑表单） | `protocol_panel.cpp`、`message_metadata.cpp` |

## AC → 证据索引

| AC | 证据 |
|---|---|
| AC-1 | `TestOutgoingValidator` + `TestPublishCommandGate`（非法时 publish_calls=0）+ `p0_features` CommandService 预检；`tests/results/ctest.log` |
| AC-2 | `tests/results/smoke_app.log`；TestReconnectBackoff/TestEventDedup |
| AC-3 | `tests/results/ctest.log`（video_stats/video_receiver）；`docs/TEST-REPORT.md` 第 5 节 |
| AC-4 | `RuneCommandTests`、雷达往返测试、`--video-codec` 能力探测；HEVC/H264/MJPEG 均已编译 |
| AC-5 | 场景/Python 测试；F3 页实现，23 个下行 topic 均有最近字段摘要，并显示时效与指令审计；`examples/scenarios/hud_demo.json`；`mock_rm_server.py --replay` 抓包回放（`tests/results/p0_replay_f3.png`）；`smoke_ui.png` 窗口渲染校验 |
| AC-6 | `tests/test_video_tools.py`、弱网代理测试；`hevc_encode_matrix` 7/7 |
| AC-7 | `sdk/tests/sdk_test.cpp`、`sdk/tests/video_receiver_test.cpp`、`tests/test_sdk_python.py`；视频 C ABI/Python 已通过 |
| AC-8 | `tools/check_protocol.py` 正向/负向；`docs/*.md` |
| AC-9 | `tests/results/latest.json`（含构建步 6/6；`--skip-build` 为 5/5）；CTest 8/8；Python 22/22；RoboGoTests 843；`--fail-on-skip` 严格门禁；CI 工作流已配置但远端未执行；性能未采样 |
| AC-10 | 本表 + `docs/TEST-REPORT.md` 已知限制 |

## P0 基础设施补充

| ID | 能力 | 状态 | 证据 |
|---|---|---|---|
| P0-1 | TimedState：来源/更新时刻/Fresh/Stale/Lost | 完成 | `src/state/timed_state.*`、`p0_features`、F3 时效列 |
| P0-2 | CommandService：预检/限频/幂等/回执/审计 | 完成 | `src/io/command_service.*`、`p0_features`、F3 指令审计、SentryCtrlResult 关联 |
| P0-3 | 角色化呈现 + 盲操模式 | 完成（本地） | 指挥台/普通 HUD 分流；F5 全屏盲操覆盖层；F3 协议页自动让位；`tests/results/p0_blind_mode.png` |
| P0-4 | 失效安全：失焦/断链清零、300ms 控制看门狗、告警与恢复 | 完成 | `keyboard_mouse_state_manager.*`、`header_panel.*`、`command_service.cpp` Tick 断链取消；`tests/results/p0_control_watchdog.png` |
| P0-5 | 赛前自检 + 抓包回放 | 完成（本地） | F3 自检区；`mock_rm_server.py --replay`（binary-v2 解析/CRC/倍速/循环）；1178 条真实抓包联调；`tests/results/p0_replay_f3.png` |
| P0-6 | 视频降级：最新帧优先、断流冻帧、异常遮罩 | 完成（本地） | 有界队列丢旧帧；`IsVideoDisplayReady`；`ShowVideoHealthMask`；`tests/results/p0_video_mask.png` |

## 未关闭项（必须在交付说明中保留）

1. 现场项：真实裁判系统 SUBACK/图传参数集/硬件解码/Windows 构建/真实性能采样。
2. 盲操覆盖层、控制告警与图传遮罩已在 Xvfb 验证遮挡/文案/恢复；真实赛场光照与致盲场景下的人工可读性需现场确认。
3. 抓包回放只重放 MQTT 下行，不模拟真实网络抖动；弱网仍用 `udp_weaknet_proxy.py`/停启 broker 验证。
4. FFmpeg 因 libx265 采用 GPL v2+；部署环境需提供 `libx265.so.199`。
