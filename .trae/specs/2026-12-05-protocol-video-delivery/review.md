# RoboGo 协议、图传与工程化全量交付 - 独立审查

- [x] CP-R1: 干净构建、CTest、一键验证全部通过
  - **Type**: `rule`
  - **Covers**: AC-9
  - **Evidence**: R2：CTest 5/5、一键验证含构建 6/6（`--skip-build` 5/5）、RoboGoTests `843 checks, 0 failed`；R4：CTest 7/7、Python 19/19、完整门禁 6/6；R7：CTest 8/8、Python 22/22、完整门禁 6/6

- [x] CP-R2: 六类发送校验的合法/边界/非法路径按预期工作，且不进入发布路径
  - **Type**: `rule`
  - **Covers**: AC-1
  - **Evidence**: R2：`TestOutgoingValidator` 六类边界 + `TestPublishCommandGate`（非法 publish_calls=0、合法=1、类型错不发布）；三条直发路径已收敛到 `PublishCommand`

- [x] CP-R3: 下行请求 QoS1，SUBACK 逐 topic 解析且无固定成功日志
  - **Type**: `rule`
  - **Covers**: AC-2
  - **Evidence**: R2：冒烟日志 `ok=22 failed=0 granted_qos1=22`；R5：官方 PDF 核对后补齐 CustomByteBlock，`ok=23 granted_qos1=23`

- [x] CP-R4: 重连退避有 5s 上限；QoS1 重投 Event 只产生一次副作用
  - **Type**: `rule`
  - **Covers**: AC-2
  - **Evidence**: R2：`TestReconnectBackoff`、`TestEventDedup` 通过

- [x] CP-R5: 图传参数集兜底、链路统计与 F12 四区可用
  - **Type**: `rule`
  - **Covers**: AC-3
  - **Evidence**: R2：`video_stats`、`video_receiver` 通过；参数集注入测试通过

- [x] CP-R6: 雷达 nested/flat、Rune 限频与二次确认按约束工作
  - **Type**: `rule`
  - **Covers**: AC-4
  - **Evidence**: R2：雷达往返/非法输入测试、`rune_command` 39 断言通过

- [x] CP-R7: 32 条元数据、协议一致性正/负向、场景回放、弱网代理、分片发送可用
  - **Type**: `rule`
  - **Covers**: AC-5、AC-6、AC-8
  - **Evidence**: R2：元数据 32、`check_protocol.py` 正/负向、Python 19/19；R4：HEVC 编码矩阵 7/7；R5：官方 PDF 32 条消息字段逐项一致，23 条下行全部订阅

- [x] CP-R8: 消息 SDK、C ABI、Python 可独立构建与收发；视频接收器可拉帧
  - **Type**: `rule`
  - **Covers**: AC-7
  - **Evidence**: R2：`sdk_unit` 137 断言、Python SDK 经 mock 收发、10 个 C 导出；R4：`sdk_video` 320x180 RGBA、Python numpy 拉帧、`rm_video_*` 8 个导出

- [x] CP-B1: HEVC 编码参数矩阵
  - **Type**: `rule`
  - **Covers**: AC-6
  - **Evidence**: R4 已解除：FFmpeg 8.1 以 `--enable-pic --enable-gpl --enable-libx265` 重建；CTest `hevc_encode_matrix` 7/7（720p/1080p、GOP 30/60/120、B 帧、intra-refresh、10bit、4:4:4）

- [x] CP-B2: SDK 视频接收/numpy 拉帧
  - **Type**: `rule`
  - **Covers**: AC-7（视频部分）
  - **Evidence**: R4 已解除：PIC FFmpeg + `rm2027::VideoReceiver`；C ABI `rm_video_*` 与 Python numpy 均通过 `sdk_video`/`test_sdk_python`

- [ ] CP-B3: 真实裁判系统、官方图传、硬件解码、Windows 构建
  - **Type**: `rule`
  - **Covers**: AC-3、AC-9
  - **Evidence**: 未执行：当前环境无对应硬件/系统（见 `docs/FIELD-CHECKLIST.md`）
  - **Blocker**: 现场环境

- [x] CP-U1: 操作、测试、维护、现场清单可直接使用
  - **Type**: `rubric`
  - **Covers**: AC-8、AC-10
  - **Scale**: 1-5
  - **Anchors**: 1 = 命令与实现不一致；3 = 步骤完整但排障不足；5 = 新维护者可按文档独立启动/测试/维护并理解限制
  - **Pass Threshold**: >= 4
  - **Evidence**: R2：4/5。命令与路径一致；构建步计数已注明；F3 摘要覆盖范围已写明。R4：FFmpeg/SDK 文档已同步编码矩阵与视频 API

- [x] CP-U2: 证据真实完整，未把跳过/阻塞记为通过
  - **Type**: `rubric`
  - **Covers**: AC-10
  - **Scale**: 1-5
  - **Anchors**: 1 = 结论无证据或虚报；3 = 主要结论有证据但限制不全；5 = 每项有命令/结果/限制，外部项明确标注
  - **Pass Threshold**: >= 4
  - **Evidence**: R2：4/5。AC-9 改为部分通过；AC-6/AC-7 当时阻塞单列；无把阻塞写成通过。R4：Task 12b/15b 已解除并更新证据，现场项仍单列

## Review History

### Review R8（可维护性重构第一批）
- **Result**: `pass`
- **Scope**: State 拆分、CommandActions 门面、协议页/装配浮层拆分、Trim 去重。
- **Evidence**: CTest 8/8；Python 22/22；`run_all --with-app --xvfb --fail-on-skip` 6/6；UI 冒烟通过；`main_window.hpp` 221→62 行；`start_panel.cpp` 1,632→947 行；`commander_panel.cpp` 1,719→285 行（布局/地图/页签/控件/三栏拆出）；面板对 `command_sender` 的 include 与直接 `Send*` 调用均为 0。
- **Findings**:
  - `State` 用继承做兼容拆分，现有 `state.game_status` 等调用点零改动；新模块可按需只依赖 `MatchSnapshot`。
  - `CommandActions` 是全局门面，仍不是可注入接口；后续若要多终端/多实例，再升级为注入式 `CommandSink`。
  - 两个巨型面板已完成物理拆分：`start_panel.cpp` 947 行、`commander_panel.cpp` 285 行；指挥台现按「布局原语 / 左栏 / 中栏 / 右栏 / 地图 / 页签 / 控件」分文件，单文件最大 285 行。
  - 平台公共层未动：当前环境无法编译 Windows 后端，强行抽层无法验证。

### Review R7（P0 失效安全/盲操/图传降级/抓包回放）
- **Result**: `pass`
- **Scope**: Task 20：F5 盲操覆盖层、300ms 控制看门狗、断链指令取消、图传断流遮罩、`network_capture.bin` 回放。
- **Evidence**: CTest 8/8；Python 22/22（新增 3 项回放单测）；`run_all.py --with-app --xvfb --fail-on-skip` 6/6；Xvfb 截图 `tests/results/p0_blind_mode.png`、`p0_control_watchdog.png`、`p0_video_mask.png`、`p0_replay_f3.png`；真实抓包 1178 条回放后 F3 到达计数/时效正常。
- **Findings**:
  - 盲操覆盖层根因是 `ImGuiWindowFlags_NoBringToFrontOnFocus` 会使 ImGui `AddWindow` 将窗口 `push_front` 到最底层；移除该标志并改用不透明窗口底，F3 协议页通过 `IsProtocolPanelVisible()` 让位。
  - 控制看门狗以“最近一次成功发布”为基准，断链/发布失败超过 300ms 置位并释放按键；重连后首个成功包自动清除并在日志留痕。
  - 图传断流不再静默撤掉背景：比赛模式下保留最后一帧并叠加“图传中断”遮罩，从未出帧则提示“图传未就绪”。
  - 回放工具只重放 MQTT 下行，不模拟网络抖动；真实 broker/图传/硬件解码仍在 CP-B3 现场项。
  - 本项目没有独立“控制权切换”入口；危险动作的二次确认由 CommandService 的 Critical/confirmed 规则覆盖，未额外发明状态机。
- **Blocked**: 仅 CP-B3（真实裁判系统/官方图传/硬件解码/Windows 构建）。

### Review R1
- **Result**: `fail`
- **Evidence**: 三条直发路径绕过校验（`custom_control_publisher.cpp:104`、`keyboard_mouse_state_manager.cpp:303/375`）；AC-1 缺发布门禁证据；AC-9 性能无数据却标通过；F22 只有静态摘要。
- **Remediation**: 三条路径统一走 `PublishCommand`；新增 `TestPublishCommandGate`；F3 增加最近字段摘要；AC-9 改为部分通过；断言数同步为 843。

### Review R2
- **Result**: `pass`（含 3 项低风险建议，均已处理文档一致性；CP-B1/B2/B3 为已披露阻塞）
- **Evidence**: 一键验证 6/6、CTest 5/5、`843 checks, 0 failed`、`granted_qos1=22`；全仓无绕过 publish；门禁测试与摘要实现经代码核对。
- **Findings**:
  - 文档 6/6 与 `--skip-build` 5/5 的口径已注明。
  - F3 摘要仅 5 个关键 handler 有值，已在测试报告写明覆盖范围。
  - R1/R2 结论已留存于本文件。
- **Blocked**: CP-B1、CP-B2、CP-B3；解除条件见各检查点。

### Review R3（后续本地增强项）
- **Result**: `pass`
- **Scope**: F3 全 topic 最近摘要、UI 截图冒烟、CI/本地门禁。
- **Evidence**: 增量构建通过；`tests/run_all.py --with-app --xvfb --fail-on-skip` 6/6、`--skip-build` 5/5；22 个下行 topic 均有 `RecordTopicSummary`；`smoke_ui.png` 校验 mean≈70.6、peak=255、colors≈9653；`ci.yml` YAML 解析通过。
- **Findings**:
  - F3 摘要字段名与 `proto/messages.proto` 逐一核对，格式符与类型匹配；仅在 `ParseInto` 成功后写入。
  - 截图工具缺失时按 skipped 处理；`--fail-on-skip` 会将跳过项计为门禁失败。
  - `.github/workflows/ci.yml` 只能做静态校验，GitHub Runner 实际执行未在本机验证，已在测试报告第 5 节标注。
- **Blocked**: 仍为 CP-B1、CP-B2、CP-B3。

### Review R4（FFmpeg 重建与阻塞解除）
- **Result**: `pass`
- **Scope**: Task 12b HEVC 编码矩阵、Task 15b 视频 SDK。
- **Evidence**: CTest 7/7；`hevc_encode_matrix` 7/7；`sdk_video` 320x180 RGBA（non_zero=57600）；Python 19/19；`rm2027_c.so` 导出 10 个 `rm_client_*` + 8 个 `rm_video_*`；主程序构建与冒烟回归通过。
- **Findings**:
  - FFmpeg 8.1 重建保留 hevc/h264/mjpeg 解码与 cuvid，新增 libx265；许可证变为 GPL v2+，运行依赖 `libx265.so.199`，已在测试报告/维护手册标注。
  - `VideoReceiver` 复用主程序接收管线；`RM2027_SDK_BUILD` 关闭日志抓包，不依赖 ImGui/State。
  - 视频测试样本为确定性 HEVC 文件；真实官方码流与硬件解码仍为现场项。
- **Blocked**: 仅 CP-B3（真实裁判系统/官方图传/硬件解码/Windows 构建）。

### Review R6（P0 TimedState + CommandService）
- **Result**: `pass`
- **Scope**: 状态时效、指令预检/限频/幂等/回执/审计。
- **Evidence**: CTest 8/8（新增 `p0_features`）；F3 实际截图可见“时效”列与“指令审计”折叠区；启动冒烟 23 topic SUBACK 全成功。
- **Findings**:
  - `ParseInto` 成功才刷新 TimedState，解析失败保留旧时标；断链时主循环标记 Lost。
  - CommandService 关键动作必须 `confirmed=true`；SentryCtrlResult 按 command_id 关联 Ack/Failed；超时由主循环 Tick 推进。
  - 高频 KeyboardMouseControl/CustomControl 保留 PublishCommand 快路径，避免每帧审计开销。
  - 未绑定 CommandService 时自由函数回退 PublishCommand，保证独立测试行为不突变。

### Review R5（官方 2027 通信协议 V1.0.0 对齐）
- **Result**: `pass`
- **Scope**: 按用户上传的《RoboMaster 2027 通信协议 V1.0.0（20261029）》核对消息清单、字段与订阅完整性。
- **Evidence**: PDF 与 `proto/messages.proto` 均为 32 条顶层消息（9 上行/23 下行）；字段名/类型/编号逐项比对一致（`RadarInfoToClient` 的 `repeated uint32` 写法属官方文档已知歧义，本地保留 nested/flat 双格式）。此前唯一缺口 `CustomByteBlock` 已补：订阅、≤300B 校验、保存最近一帧、F3 摘要。
- **Verification**: `check_protocol.py` → `proto=33 metadata=32 up=9 down=23 subscribe=23`；冒烟 `ok=23 failed=0 granted_qos1=23`；CTest 7/7、Python 19/19。
- **Remaining**: Radar 实机线格式、真实 broker/图传需现场确认（CP-B3）。
