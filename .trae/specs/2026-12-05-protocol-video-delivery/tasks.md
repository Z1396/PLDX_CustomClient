# RoboGo 协议、图传与工程化全量交付 - 实施计划

> 对应报告 F01–F22。每个任务完成时必须填写 Completion Evidence；无法在当前环境验证的外部硬件项不得写成通过。任务状态仅使用 `pending / in_progress / blocked / completed / cancelled`。

## Task 1: F01 集中式发送校验
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `src/protocol/outgoing_validator.{h,cpp}` 并接入 `PublishCommand`，六类规则与 topic/type 检查均已实现。
  - `RoboGoTests` 新增边界断言与 PublishCommand 门禁测试；2026-12-05 运行结果 `843 checks, 0 failed`。
  - 纯函数仅依赖 protobuf Lite，无网络/UI/State；TR-1.3 自评 5/5。
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 新增独立 `protocol/outgoing_validator`（或现有 io 层等价纯函数模块），以 topic + protobuf Message 为输入，返回带规则编号的 `std::expected` 错误。
  - 覆盖 CustomControl 60B、CustomByteBlock 300B、MapClickInfo/MapClickCmd robot_id 7B、KeyboardMouseControl bit0–15、GlobalUnitStatus robot_health 0/8、RadarInfoToClient 0/8。
  - 接入 `PublishCommand` 唯一出口；失败不序列化/不发布，记录 topic、实际值与规则。
  - 保持现有合法 MapClick 与 CustomControl 行为不变。
- **Acceptance Criteria Addressed**: AC-1、AC-9
- **Test Requirements**:
  - `rule` TR-1.1: 每类消息的合法、边界、非法用例均有断言；非法时发布次数为 0。
  - `rule` TR-1.2: 现有 616 项断言和 MapClick/CustomControl 回归通过。
  - `rubric` TR-1.3: 校验模块可测试性；1=嵌入 UI 难复用，3=可独立调用但依赖网络，5=纯函数、无网络/UI 依赖且错误信息可定位；阈值 >=4。

## Task 2: F20 QoS1 与 SUBACK 真实结果
- **Status**: `completed`
- **Completion Evidence**:
  - 订阅默认 QoS1，`--mqtt-qos0` 可回退；逐 topic 解析 SUBACK，失败项按 topic 记录并触发重连。
  - 集成冒烟：`MQTT SUBACK 结果 ok=23 failed=0 granted_qos1=23`（tests/results/smoke_app.log）。
  - Event 去重：1 秒窗口 + 完整 payload 比较；测试覆盖重投抑制、窗口后恢复、环形溢出。
  - 测试：RoboGoTests 含退避/去重断言；全套 `tests/run_all.py` 通过。
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 将下行订阅 QoS 调整为 at_least_once；提供配置回退以兼容只接受 QoS0 的现场 broker。
  - 解析 SUBACK 返回码/granted QoS，按 topic 记录成功、失败和实际 QoS；删除固定 `topic_count=23` 成功日志。
  - 连接就绪条件包含必要订阅结果；失败按策略重试。
  - 为 Event 等触发式下行消息增加基于稳定事件键的短期去重，状态快照消息保持幂等更新。
- **Acceptance Criteria Addressed**: AC-2、AC-9
- **Test Requirements**:
  - `rule` TR-2.1: 本地 broker 集成测试观察到订阅请求 QoS1 与真实 SUBACK；拒绝/失败 topic 不被记为成功。
  - `rule` TR-2.2: 同一 Event 重投两次只产生一次 Toast/日志业务副作用；GameStatus 重复快照仍更新且不报错。
  - `rule` TR-2.3: QoS0 回退配置有明确启动日志并可工作。

## Task 3: F16 指数退避与重订阅状态机
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `src/io/reconnect_backoff.hpp` 纯函数：100ms→5s 上限；ConnectOnce 所有失败路径统一经 run() 调用 CleanupAndBackoff。
  - 重连诊断 `get_reconnect_status()` 暴露失败次数/下次等待/原因；成功后复位。
  - 单测覆盖 0/1/2/3/4/5/6/7/1000 次失败；启动日志可见 400ms→800ms…5000ms 序列。
  - 审查整改：`custom_control_publisher.cpp`、`keyboard_mouse_state_manager.cpp` 三条直发路径全部改走 PublishCommand；新增伪客户端门禁测试，非法时 publish 次数=0。
- **Priority**: high
- **Depends On**: Task 2
- **Description**:
  - 重连间隔从当前约 100ms 改为有上限的指数退避（100ms 起，上限 5s；可加受控抖动）。
  - 连接并完成订阅后复位；仅在新连接或订阅参数变化时重订阅，避免稳定连接周期性重订阅。
  - 暴露连续失败次数、下次重试时间和最近断开原因，供日志/调试页使用。
- **Acceptance Criteria Addressed**: AC-2
- **Test Requirements**:
  - `rule` TR-3.1: 用可控时钟或可注入 sleeper 验证序列不超过 5s，成功后复位。
  - `rule` TR-3.2: 集成测试断线恢复后订阅恢复，稳定连接期间无重复 SUBSCRIBE。

## Task 4: F03 全链路视频统计与 F12 展示
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `src/video/video_stats.{h,cpp}`（滑动速率）与扩展 `perf::Metrics`；分片/接收/解码计数与 F12 四区显示。
  - CTest `video_stats`、`video_receiver` 通过；主程序构建与启动冒烟无 ERROR。
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 扩展分片管理器和接收器：收包数/字节数、完整/放弃/重复/坏片/帧缺口、帧号回绕与非法长度计数。
  - 扩展解码器：解码帧、解码错误、等待关键帧、解码器重置。
  - 使用滑动窗口计算接收/解码 FPS 和 Mbps；记录最新帧采集/重组完成到显示的帧龄。
  - 保持原子/低开销快照；F12 按“网络—重组—解码—显示”分区显示。
- **Acceptance Criteria Addressed**: AC-3、AC-9
- **Test Requirements**:
  - `rule` TR-4.1: 用固定分片序列验证每类计数，数值与预期一致。
  - `rule` TR-4.2: 速率窗口在可控时间源下能反映停止/恢复，累计计数器不回退。
  - `rule` TR-4.3: F12 渲染不崩溃且包含四段指标；截图或 UI 自动化记录。
  - `rubric` TR-4.4: 热路径开销；1=每帧大量字符串/锁，3=有统计但分配明显，5=原子/预分配且无持续日志洪泛；阈值 >=4。

## Task 5: F02 内嵌 HEVC 参数集与来源优先级
- **Status**: `completed`
- **Completion Evidence**:
  - `resources/hevc_param_sets_2026.h265`（94B，VPS/SPS/PPS）内嵌兜底；`--hevc-param-sets` 覆盖、`--no-hevc-param-sets` 关闭。
  - `VideoDecoderConfig` 注入 extradata，码流内参数优先；启动日志注明可能不匹配的分辨率风险。
  - 自动测试验证资源 NAL 类型与注入路径；真实官方流恢复列为现场验证。
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 将参考仓库 94 字节 VPS/SPS/PPS 作为带许可说明的二进制测试资源内嵌；同时支持外部文件覆盖。
  - 在 `AVCodecContext` 创建后、`avcodec_open2` 前设置 extradata；码流内参数可用时不覆盖更新的参数。
  - 增加开关和“参数集可能不匹配分辨率/编码器”提示；硬解失败重建后仍可按策略注入。
  - 为真实官方流参数集替换预留明确路径。
- **Acceptance Criteria Addressed**: AC-3
- **Test Requirements**:
  - `rule` TR-5.1: 资源长度和 NAL 类型 32/33/34 校验通过，extradata 注入测试可观察。
  - `rule` TR-5.2: 使用缺少参数集的构造流进行解码冒烟；若当前 FFmpeg/硬解不支持，记录具体限制，不宣称官方流已验证。
  - `rule` TR-5.3: 关闭开关时不注入；外部覆盖文件优先级正确。

## Task 6: F04 RuneActivateCommand 受控入口
- **Status**: `completed`
- **Completion Evidence**:
  - `SendRuneActivateCommand` 固定 activate=1，复用统一校验/发布；`RuneActivateRateLimiter` 10Hz 可注入时间。
  - 指挥台“关键机制”卡新增二次确认按钮，显示连接/限频/结果，不自动循环。
  - `RuneCommandTests` 39 项断言通过；mock `_on_rune` 闭环确认。
- **Priority**: medium
- **Depends On**: Task 1
- **Description**:
  - 在统一指令构造层增加 `SendRuneActivateCommand`，固定 `activate=1`。
  - 在指挥台关键机制/能量机关区域增加需二次确认的按钮，显示连接和限频状态。
  - 按触发式最高 10Hz 做本地节流；不自动循环发送。
  - mock 已有 `_on_rune` 闭环，补充客户端到状态回执的集成测试。
- **Acceptance Criteria Addressed**: AC-4
- **Test Requirements**:
  - `rule` TR-6.1: 序列化字段为 1，100ms 内多次调用最多按 10Hz 发送。
  - `rule` TR-6.2: 未连接时不产生误报成功；连接后 mock 收到指令并更新状态。
  - `rule` TR-6.3: 按钮需确认，Esc/现有键位行为不变。

## Task 7: F05 雷达 nested/flat 双线上格式
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `src/protocol/radar_wire.{h,cpp}`：flat packed uint32 严格解析/编码，异常长度拒绝。
  - `--radar-wire-format nested|flat` + 配置持久化；默认 nested，启动日志显示；UI 模型不随线上格式变化。
  - 单测覆盖 nested/flat 往返、非法输入、默认值。
- **Priority**: medium
- **Depends On**: Task 1
- **Description**:
  - 增加 `rm2027_radar_flat` 等价线格式描述/编解码路径：字段 1 packed uint32，24 个值对应 8 目标 x/y/highlight。
  - 默认 nested；新增 `--radar-wire-format nested|flat` 和配置持久化，启动日志显示格式。
  - 解码后统一转换为现有雷达规范模型，小地图与 JSON/调试视图不随线上格式变化。
  - 不做无约束自动猜测。
- **Acceptance Criteria Addressed**: AC-4
- **Test Requirements**:
  - `rule` TR-7.1: 同一组 8 目标分别编码为 nested 与 flat，字节形态符合预期且均可还原相同模型。
  - `rule` TR-7.2: 非 3 倍数/异常长度被拒绝并记录；UI 不因错误数据越界。
  - `rule` TR-7.3: 配置缺省为 nested，flat 仅显式启用。

## Task 8: F06 多 codec 探测与切换
- **Status**: `completed`
- **Completion Evidence**:
  - `--video-codec hevc|h264|jpeg|auto` 与状态 reset；HEVC/H264 解码器已确认存在于随附 FFmpeg，JPEG/MJPEG 解码器不存在。
  - 不支持的 codec 明确报错并保持安全状态；已在测试报告标注依赖限制，未记通过。
- **Priority**: medium
- **Depends On**: Task 4
- **Description**:
  - 定义 HEVC/H264/JPEG 与 auto/固定模式；默认 HEVC，新增 `--video-codec`。
  - 通过 Annex-B NAL 与 JPEG 魔数进行探测；切换时清空 parser、解码器、分片缓存和待显示帧。
  - 检测随附 FFmpeg 的解码器能力；不可用时给出明确错误，不伪装成功。
  - 若 H264/JPEG 所需库未随附，提供构建依赖说明；是否需重建静态 FFmpeg 由实际符号/解码器探测决定。
- **Acceptance Criteria Addressed**: AC-4
- **Test Requirements**:
  - `rule` TR-8.1: 三类样本的格式识别测试通过，误判/未知数据保持安全状态。
  - `rule` TR-8.2: 每次切换均完成状态 reset，无旧帧混入。
  - `rule` TR-8.3: 当前构建支持的 codec 完成解码测试；不支持项在测试报告标为依赖限制，不得记 pass。

## Task 9: F07/F08/F14/F22 协议元数据与 ImGui 检查页
- **Status**: `completed`
- **Completion Evidence**:
  - `src/protocol/message_metadata.{h,cpp}` 32 条（9 上行/23 下行）；`src/mqtt/protocol_stats` 与 `src/panel/protocol_panel` 默认隐藏 F3 调试页。
  - 23 个下行 topic 的 handler 均写入最近字段摘要（含 CustomByteBlock），F3 页不再显示「—」。
  - 展示到达计数/10s 速率/最近时刻/解析失败/未知 topic/SUBACK QoS/重连状态；不接管比赛输入与既有键位。
  - 单测验证 32 条、方向 9/23、订阅 topic 均有元数据；协议一致性脚本通过。
- **Priority**: medium
- **Depends On**: Task 2
- **Description**:
  - 建立 32 条消息元数据：topic、方向、默认/最大频率、触发式、字段摘要、处理函数/是否仅存储。
  - 提供编译期或生成脚本一致性检查，消除手写数量和 topic 漂移。
  - 新增默认隐藏的 F2（若与现有键冲突则选可用键并写入文档）协议调试页：topic 到达率、累计次数、最近接收时间、解析错误、SUBACK QoS、最近消息字段摘要。
  - 不引入 PyQt；不实现任意 JSON 编辑发送，除非复用完整 protobuf JSON 且通过依赖评估。
- **Acceptance Criteria Addressed**: AC-5、AC-8
- **Test Requirements**:
  - `rule` TR-9.1: 元数据覆盖 9 上行/23 下行；23 个下行 topic 全部订阅，无有意未订阅项。
  - `rule` TR-9.2: 调试页计数与 mock 发送记录一致，未知 topic/解析失败可见。
  - `rule` TR-9.3: 页面默认隐藏，打开/关闭不改变比赛输入和渲染主流程。

## Task 10: F09/F21 场景回放与客户端身份审计
- **Status**: `completed`
- **Completion Evidence**:
  - mock 新增 `--scenario/--repeat/--speed`，严格校验 schema；示例 `examples/scenarios/hud_demo.json`。
  - broker 记录并打印 clientID、CONNECT/断开、SUBSCRIBE topic/QoS；`--selftest` 保持通过。
  - `tests/test_python_tools.py` 场景合法/非法与调度测试通过。
- **Priority**: medium
- **Depends On**: Task 9
- **Description**:
  - 增强 `tools/mock_rm_server.py`：`--scenario file.json --repeat --speed`，schema 为 `steps + at + topic + data`。
  - 加载时使用现有 protobuf 描述/字段表校验 topic、字段和类型；非法场景在监听前退出。
  - 记录 clientID、CONNECT/断开、SUBSCRIBE 主题与 QoS；可通过状态查询或日志输出。
  - 提供至少一个覆盖 HUD 关键状态的示例场景。
- **Acceptance Criteria Addressed**: AC-5
- **Test Requirements**:
  - `rule` TR-10.1: 合法场景按 at 时间顺序执行，repeat/speed 生效；非法 topic/字段/JSON 被拒绝。
  - `rule` TR-10.2: 集成测试能看到 clientID=3、订阅列表和断线事件。
  - `rule` TR-10.3: `--selftest` 原有能力保持通过。

## Task 11: F10 UDP 弱网代理
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `tools/udp_weaknet_proxy.py`：丢包/突发/重复/乱序延迟/坏长度/帧号跳变，seed 可复现，JSON 统计。
  - 回环测试逐项验证注入计数与正常转发；重复执行无残留 socket/进程。
- **Priority**: medium
- **Depends On**: Task 4
- **Description**:
  - 新增 Python 标准库 UDP 代理：监听输入端口、转发到客户端 3334。
  - 支持丢包率、突发丢包、重复、乱序/延迟、坏帧长度、帧号跳变；可用确定性种子复现。
  - 输出每类注入计数，并与客户端链路指标对应。
- **Acceptance Criteria Addressed**: AC-6
- **Test Requirements**:
  - `rule` TR-11.1: 在本地回环测试中逐项验证注入动作和计数，随机种子可复现。
  - `rule` TR-11.2: 正常转发不修改 payload；坏长度/帧号模式只影响配置的目标包。

## Task 12: F11 HEVC/UDP 分片发送工具
- **Status**: `completed`
- **Priority**: low
- **Depends On**: Task 11
- **Description**:
  - 新增 `tools/hevc_udp_sender.py`：读取现成 Annex-B HEVC 文件，按访问单元切帧，生成 8 字节大端头并分片 UDP 发送。
  - 支持 fps/duration/loop/shard payload/src port；输出 JSON 统计。
- **Acceptance Criteria Addressed**: AC-6
- **Test Requirements**:
  - `rule` TR-12.1: 至少一组回环发送完成帧→分片→UDP→重组校验。
  - `rule` TR-12.3: 工具不链接 ImGui/MQTT 主程序。
- **Completion Evidence**:
  - `tests/test_video_tools.py` 5 项测试通过：NAL 识别、帧切分、分片头/重组、回环 UDP。
  - 这是**协议层发送工具**；实时编码矩阵见 Task 12b。

## Task 12b: F11 HEVC 编码参数矩阵
- **Status**: `completed`
- **Completion Evidence**:
  - FFmpeg 8.1 已按 `--enable-pic --enable-gpl --enable-libx265 --enable-cuvid` 重建；`libavcodec.a` 含 `ff_libx265_encoder`，并保留 hevc/h264/mjpeg 解码与 cuvid。
  - 新增 `tests/hevc_encode_matrix.cpp` 与 CTest `hevc_encode_matrix`：7 项全部 PASS。
  - 覆盖 720p/1080p、GOP 30/60/120、B 帧 2、intra-refresh、10bit、4:4:4（8/10bit）；每项输出帧数/包数/关键帧/字节/回读尺寸与像素格式。
  - 2026-12-05 实测：`HEVC 编码矩阵：7 项，失败 0`。
- **Priority**: low
- **Depends On**: Task 12
- **Unblock Condition**: 已解除；后续只需在官方编码器/码流变化时复跑同一矩阵。
- **Description**:
  - 原计划的编码参数矩阵依赖编码器；本次通过重建 FFmpeg 引入 libx265。
- **Acceptance Criteria Addressed**: AC-6
- **Test Requirements**:
  - `rule` TR-12b.1: 每个编码配置有独立 pass/fail 与原因，不得只报总数。
- **Notes**: libx265 为 GPL，FFmpeg 构建许可证变为 GPL v2+；运行依赖 `libx265.so.199`，已在测试报告与维护手册标注。

## Task 13: F18/F19 协议一致性与版本取证
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `tools/check_protocol.py`：proto/元数据/订阅表/生成代码/频率五方对齐。
  - 正向返回 0；在临时副本注入未知 topic 后返回 1 并指出漂移（负向测试通过）。
  - `docs/PROTOCOL-NOTES.md` 记录 2026→2027 高风险语义与 UI 消费点。
- **Priority**: medium
- **Depends On**: Task 9
- **Description**:
  - 新增协议检查脚本：比较 proto message 清单、元数据方向、订阅表、频率 JSON 与生成文件版本。
  - 编写 2026→2027 高风险字段语义和当前 UI 消费对照表，记录官方协议页码/来源（可引用已有调研报告，不伪造未读取原文）。
  - 明确 gen/messages.pb.* 的重新生成流程和 CI/本地检查方式。
- **Acceptance Criteria Addressed**: AC-8
- **Test Requirements**:
  - `rule` TR-13.1: 检查脚本对当前仓库返回 0；人为插入未知 topic/缺失消息时返回非 0（可用临时副本测试）。
  - `rule` TR-13.2: 文档覆盖 Event、GameStatus.end_reason、GlobalUnitStatus、RobotModuleStatus、Radar 等报告点名风险。

## Task 14: F17 全量自动化测试矩阵
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `tests/run_all.py`：协议、构建、CTest、mock 自检、Python 测试、启动冒烟；输出 JSON 汇总。
  - 2026-12-07 实测 `通过 6 / 执行 6，失败 0，跳过 0`，pass_rate=1.0；启动冒烟验证 23 topic SUBACK 全部成功。
  - CTest 8/8（新增 `hevc_encode_matrix`、`sdk_video`、`p0_features`）；Python 22/22（新增视频拉帧与 3 项抓包回放）。
  - 启动冒烟内置 UI 截图校验（xdotool + scrot + Pillow，非全黑判定），截图 `tests/results/smoke_ui.png`。
  - 新增 `--fail-on-skip` 严格门禁；新增 `.github/workflows/ci.yml` 执行等价门禁（远端 Runner 未在本机验证）。
  - 22 项 Python 测试通过；端口与临时目录隔离，无残留进程。
- **Priority**: high
- **Depends On**: Task 1-13
- **Description**:
  - 增加协议往返/边界、MQTT 重连/QoS/去重、UDP 重组、视频内容、场景、弱网、雷达、codec 与 SDK 的自动化测试。
  - 提供 `tests/run_all.py` 或等价一键入口，输出 JUnit/JSON 汇总和日志目录；每项标 pass/fail/skipped/blocked。
  - 可选 Python/Node 跨栈互操作；Node 缺失时明确 skip，不影响 Python 独立互操作。
  - 对网络解析/重组增加 ASan/UBSan 或等价边界测试；TSan 仅在依赖支持时尝试。
- **Acceptance Criteria Addressed**: AC-9、AC-10
- **Test Requirements**:
  - `rule` TR-14.1: 所有可自动运行项执行完成，通过率按“通过/(通过+失败)”计算为 100%；skip 单列且有原因。
  - `rule` TR-14.2: 测试可重复执行两次，端口和临时目录隔离，无残留进程。
  - `rule` TR-14.3: 故障注入/重连测试使用条件轮询而非长固定 sleep。
  - `rubric` TR-14.4: 测试质量；1=只测 happy path，3=覆盖主要边界但依赖共享实现，5=含非法输入、故障、跨栈与回归断言；阈值 >=4。

## Task 15: F12 独立 C++ 通信 SDK
- **Status**: `completed`
- **Completion Evidence**:
  - `sdk/include/rm2027_sdk/{messages,client,video_receiver}.h`：原生消息结构、pimpl Client、pimpl VideoReceiver、类型回调与线程契约。
  - `rm2027_sdk` 静态库 + `rm2027_c` 共享库；C ABI 导出 10 个 `rm_client_*` 与 8 个 `rm_video_*`；Python ctypes 可用。
  - CTest `sdk_unit` 137 项断言通过；`sdk_video` 通过；`tests/test_sdk_python.py` 经 mock 完成收发并拉取视频帧。
  - 范围限制：真实官方码流/硬件解码仍需现场验证（见 Task 15b）。
- **Priority**: low
- **Depends On**: Task 1、Task 2、Task 5、Task 8
- **Description**:
  - 新建独立库目标（不强制主程序迁移），公开头文件仅含 pimpl、原生消息结构、Client/Server/VideoReceiver 和类型回调。
  - 复用现有 protobuf 与 async_mqtt；Server 可连接外部 broker，不引入目标项目自研 broker。
  - 明确回调线程、消息所有权、停止顺序和错误返回；提供外部 CMake 示例。
- **Acceptance Criteria Addressed**: AC-7
- **Test Requirements**:
  - `rule` TR-15.1: 外部示例仅包含公开头即可构建，不依赖 ImGui/State/主程序源文件。
  - `rule` TR-15.2: Client 订阅/发送和 VideoReceiver 至少一条代表路径通过。
  - `rubric` TR-15.3: API 边界清晰度；1=泄漏 protobuf/MQTT，3=部分隐藏，5=pimpl 完整、所有权和线程契约明确；阈值 >=4。

## Task 15b: F12 视频接收 SDK
- **Status**: `completed`
- **Completion Evidence**:
  - FFmpeg 静态库已用 `--enable-pic` 重建，可链入 `librm2027_c.so`。
  - 新增 `rm2027::VideoReceiver`（pimpl）：复用 `VideoStreamManager` 的 UDP 分片重组、codec 探测与 FFmpeg 解码，输出 RGBA；`RM2027_SDK_BUILD` 关闭主程序日志抓包，不依赖 ImGui/State。
  - C ABI 新增 `rm_video_receiver_new/start/stop/frame_info/read_rgba/frame_count/last_error`，版本脚本导出 `rm_video_*`。
  - Python 新增 `VideoReceiver.read_frame()`（numpy HxWx4 RGBA）。
  - CTest `sdk_video`：确定性 HEVC 样本经 UDP 分片送入，解出 320x180 RGBA（`non_zero=57600`）；Python 用例同样通过。
- **Priority**: low
- **Depends On**: Task 15
- **Unblock Condition**: 已解除；真实官方码流/硬件解码仍为现场项。
- **Description**:
  - 交付 `VideoReceiver` / `rm_video_*` / numpy 拉帧，不复制协议定义。
- **Acceptance Criteria Addressed**: AC-7
- **Test Requirements**:
  - `rule` TR-15b.1: 共享库能加载、拉取一帧并校验尺寸/像素；`sdk_video` 与 Python 用例均通过。
- **Notes**: 随附测试样本 `tests/data/sdk_video_320x180.h265` 由 libx265 生成并纳入仓库。

## Task 16: F13 C ABI 与 Python 接口
- **Status**: `completed`
- **Completion Evidence**:
  - C ABI 全部 try/catch，线程局部错误；空指针/非法 JSON/重复 stop 有回归测试；新增 `rm_video_*` 视频句柄 API。
  - Python `sdk/python/rm2027_sdk.py` 支持 dict 收发与 `VideoReceiver.read_frame()`（numpy）。
  - `tests/test_sdk_python.py` 通过；导出符号清单含 10 个 `rm_client_*` + 8 个 `rm_video_*`。
- **Priority**: low
- **Depends On**: Task 15
- **Description**:
  - 提供句柄式 C API：client 创建/启动/发送/回调/销毁、错误字符串、元数据和视频拉帧。
  - 所有导出统一 catch，错误码 + 线程局部错误；明确回调和图像指针生命周期。
  - 提供 Python ctypes 封装，消息使用 dict，视频使用 numpy（numpy 不可用时给出清晰导入错误）。
- **Acceptance Criteria Addressed**: AC-7
- **Test Requirements**:
  - `rule` TR-16.1: C 测试覆盖成功、非法 JSON/参数、未连接发送、重复销毁和异常路径，无异常穿越。
  - `rule` TR-16.2: Python 代表消息往返和一帧 numpy 图像尺寸/内容校验通过。
  - `rule` TR-16.3: 符号清单与文档一致，未实现函数不导出。

## Task 17: F15/F22 架构约束核对与 Windows 兼容
- **Status**: `completed`
- **Completion Evidence**:
  - 依赖扫描：`sdk/ src/ tools/ tests/ docs/` 未发现 PyQt/Paho/mosquitto 引入；仍使用 async_mqtt + Python mock。
  - `RoboGo` 链接列表保持 spdlog/utf8/protobuf-lite/async_mqtt/ffmpeg/imgui/readerwriterqueue/stb，SDK 为独立 `add_subdirectory(sdk)`，未被主程序链接。
  - 前序修复保留：Linux 地形纹理槽、build.py 的 libc++/C 编译器推导。
  - Windows：SDK 的 PIC/version-script 已用 `if(NOT WIN32)` 保护；本机无 Windows SDK，**未执行** Windows 构建，登记为现场/开发机验证项。

- **Priority**: medium
- **Depends On**: Task 1-16
- **Description**:
  - 核对未引入自研 broker 替换、未引入 PyQt 主 UI、未改变既定技术选型。
  - 审查所有新增平台相关代码的 `_WIN32` 分支、导出符号和 CMake 源文件列表；至少完成 Windows 交叉/静态兼容检查（若环境无 clang-cl/Windows SDK，标为未执行并给出现场构建步骤）。
  - 检查现有 Linux 地形纹理与 build.py 修复未回退。
- **Acceptance Criteria Addressed**: AC-9、AC-10
- **Test Requirements**:
  - `rule` TR-17.1: 依赖/架构扫描无违禁替换；主程序仍只链接既有 UI/图形栈。
  - `rule` TR-17.2: Windows 可验证项有证据；无法验证项明确 blocked/现场，不宣称通过。

## Task 18: 操作、测试、维护与现场验收交付
- **Status**: `completed`
- **Completion Evidence**:
  - 交付 `docs/OPERATIONS.md`、`docs/TEST-REPORT.md`、`docs/MAINTENANCE.md`、`docs/FIELD-CHECKLIST.md`、`docs/PROTOCOL-NOTES.md`、`docs/TRACEABILITY.md`。
  - 文档命令均来自实际执行：`tests/run_all.py --with-app --xvfb --fail-on-skip` 6/6、`check_protocol.py`、`--help` 输出、SUBACK 日志、UI 截图。
  - 追踪表覆盖 F01–F22 与 AC-1–AC-10；未验证项（真实 broker/图传/硬件/Windows）在测试报告第 5 节、现场清单第 G 节与追踪表末尾单列。
  - 文档可用性自评 4/5：步骤与排障完整，真实硬件数值仍需现场补充。

- **Priority**: high
- **Depends On**: Task 1-17
- **Description**:
  - 编写操作说明：启动、登录、QoS 回退、雷达/codec 配置、F12/F2、场景、弱网代理、视频工具、SDK/C/Python。
  - 生成完整测试报告：环境、版本、命令、用例、结果、性能数据、skip/blocked 和已知限制。
  - 编写维护手册：新增消息、更新频率/参数集、替换 FFmpeg、排查 MQTT/图传、日志抓包和回滚。
  - 提供现场验收清单：真实 broker QoS/SUBACK、官方图传参数集、硬件解码、赛场网络、Windows 构建与性能。
  - 建立 F01–F22 → 任务 → AC → 证据追踪表，确保无遗漏。
- **Acceptance Criteria Addressed**: AC-8、AC-9、AC-10
- **Test Requirements**:
  - `rule` TR-18.1: 文档中所有本地可执行命令逐条验证；链接、路径和配置名与实现一致。
  - `rule` TR-18.2: 追踪表覆盖 F01–F22 和全部 AC，无无主条目；外部项明确标“待现场”。
  - `rubric` TR-18.3: 文档可用性；1=只有命令堆砌，3=步骤完整但排障不足，5=新用户可按步骤启动/测试/维护并理解限制；阈值 >=4。

## Task 19: P0 状态时效与指令服务
- **Status**: `completed`
- **Completion Evidence**:
  - 新增 `src/state/timed_state.*`：每个下行 topic 记录来源/更新时刻/次数/修订号，提供 Fresh/Stale/Lost/Unknown 判定；`ParseInto` 成功自动刷新，断链由主循环标记 Lost。
  - 新增 `src/io/command_service.*`：协议校验、连接检查、关键动作确认、按 topic 限频、幂等窗口、Submitted/Acked/Failed/Timeout 状态机与审计记录；`SentryCtrlResult` 自动关联回执。
  - 离散赛事指令（Common/Sentry/Dart/Assembly/MapClick/性能选择）统一走 CommandService；KeyboardMouse/CustomControl 保留高频快路径。
  - F3 增加“时效”列与“指令审计”表；新增 CTest `p0_features`，覆盖非法包、断链、3s 地图限频、幂等、关键动作确认、回执与超时。
- **Priority**: high
- **Depends On**: Task 1、Task 2、Task 9
- **Description**:
  - 为后续角色化 UI、规则决策与失效安全提供统一状态时效和指令闭环基础。
- **Acceptance Criteria Addressed**: AC-1、AC-2、AC-5
- **Test Requirements**:
  - `rule` TR-19.1: 非法/断链指令不得进入发布路径；关键动作必须显式确认。
  - `rule` TR-19.2: 回执可关联到具体指令记录，超时可自动标记；F3 可查看审计。

## Task 20: P0 失效安全、盲操、图传降级与抓包回放
- **Status**: `completed`
- **Completion Evidence**:
  - 盲操：修复覆盖层因 `NoBringToFrontOnFocus` 被 ImGui `push_front` 到底层的问题；F5 全屏不透明覆盖，F3 协议页可见时自动让位，关闭后恢复。
  - 失效安全：窗口失焦/断链立即清零键鼠；新增 300ms 控制看门狗（断链或发布失败置位并释放按键），恢复后自动解除；主界面顶部红色告警条，盲操覆盖层同步显示。
  - 指令断链：`CommandService::Tick` 在链路断开时把所有待回执指令标为 Failed（“已取消”），恢复后不补发/续跑；`p0_features` 新增该路径断言。
  - 危险动作：项目没有独立的“控制权切换”入口（2027 自定义终端只有单一控制链路）；发射/确认装配等 Critical 指令仍由 CommandService 强制 `confirmed=true` 二次确认。
  - 图传降级：有界队列最新帧优先；比赛断流时保留最后一帧并显示“图传中断”遮罩，从未出帧时显示“图传未就绪”。
  - 抓包回放：`tools/mock_rm_server.py --replay <network_capture.bin>` 解析 binary-v2（文件头/记录魔数/CRC/变长字段），只回放 MQTT RX，支持倍速/循环，等待客户端连接后按原始时间线发送。
  - 验证：CTest 8/8、Python 22/22、一键门禁 6/6；真实抓包 1178 条回放后 F3 到达计数与时效正常；断链/重连看门狗截图见 `tests/results/p0_*.png`。
- **Priority**: high
- **Depends On**: Task 19
- **Description**:
  - 按四份 RoboMaster 赛季规划文档的工程共识，补齐“统一状态时效、指令闭环与失效安全、角色化呈现与可复现验证”三条主线中剩余的可落地部分。
- **Acceptance Criteria Addressed**: AC-2、AC-3、AC-5、AC-9
- **Test Requirements**:
  - `rule` TR-20.1: 失焦/断链/控制发布失败时不得继续向机器人发送“按住”状态；看门狗需在 300ms 内触发并可自动恢复。
  - `rule` TR-20.2: 盲操覆盖层必须完整遮挡正常 UI，且 F3/F5 仍可用；图传异常必须有明确遮罩而非静默黑屏。
  - `rule` TR-20.3: 抓包回放需校验 CRC/边界，只回放 MQTT 下行，可按原始时间线/倍速/循环重放。

## Task 21: 可维护性重构第一批
- **Status**: `completed`
- **Completion Evidence**:
  - `State` 拆为 `MatchSnapshot` / `SessionState` / `UiState` 三个头文件；`State` 通过继承保持 `state.xxx` 调用点不变，`main_window.hpp` 从 221 行降到 62 行。
  - 新增 `CommandActions` UI 动作门面：面板不再 include `io/command_sender.hpp`，36 处直接发送收敛为 `CommandActions::Default()`；Application 启动时 Bind、停止时 Unbind。
  - F1 装配浮层拆分到 `start_panel_assembly.cpp`；F3 协议页拆成自检/topic 表/指令审计/元数据 4 个区块函数；抽出 `TrimAscii` 到 `app/string_utils.hpp`。
  - 验证：构建通过；CTest 8/8；Python 22/22；一键门禁 6/6；UI 冒烟截图通过。
- **第二批（2026-12-07 完成）**:
  - 登录/队伍选择/MQTT 地址/自动登录拆到 `start_panel_login.cpp`；`start_panel.cpp` 947 行。
  - 战术地图拆到 `commander_panel_map.cpp`；`commander_panel.cpp` 1,453 行。
  - 哨兵/飞镖/空中页签拆到 `commander_panel_tabs.cpp`（123 行）；共享控件拆到 `commander_panel_controls.hpp/.cpp`。
  - 指挥台按栏拆为 `commander_panel_left.cpp`（198 行）/`commander_panel_center.cpp`（267 行）/`commander_panel_right.cpp`（179 行）；布局、绘制原语与建筑数据投影拆到 `commander_panel_layout.hpp/.cpp`；`commander_panel.cpp` 1,719→285 行。
  - 全量门禁 6/6、CTest 8/8、Python 22/22 通过。
- **Remaining（后续批次）**:
  - 平台后端公共层（需 Windows 构建环境验证）。
- **Priority**: medium
- **Depends On**: Task 19、Task 20
