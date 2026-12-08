# RoboGo 测试报告

- 测试日期：2026-12-07
- 代码版本：工作区（含 P0 状态时效、指令服务、失效安全、抓包回放与图传降级，未提交 Git）
- 测试环境：WSL2 Ubuntu 24.04、Linux 6.6、x86_64、16 vCPU；Clang 18.1.3 + libc++ 18.1.3；CMake 3.28.3；Ninja；Python 3.12.3
- FFmpeg：8.1 本地重建（`--enable-pic --enable-gpl --enable-libx265 --enable-cuvid`），含 HEVC/H264/MJPEG 解码、HEVC 编码与 cuvid；许可证 GPL v2+，运行时依赖 `libx265.so.199`
- 图形环境：Xvfb 1280x800x24（无真实 GPU，Vulkan 仅 llvmpipe 软件实现）

## 1. 结论

| 项目 | 结果 |
|---|---|
| Release 构建 | 通过 |
| CTest | 8/8 通过 |
| RoboGoTests 断言 | 843 checks, 0 failed |
| P0 基础设施 | `p0_features` 通过：TimedState 时效判定 + CommandService 预检/限频/幂等/回执/超时 |
| P0 失效安全/呈现 | 通过：300ms 控制看门狗（断链触发红色横幅、重连自动解除）、窗口失焦/断链清零按键、F5 盲操全屏覆盖、图传断流冻帧遮罩 |
| 抓包回放 | 通过：`network_capture.bin` 解析 1178 条 MQTT 下行，按时间线回放后 F3 到达计数与“实时”时效正常 |
| Python 测试 | 22/22 通过（新增 3 项抓包回放单测） |
| mock 协议自检 | 通过（23/23 下行编码解码、上行闭环） |
| 协议一致性检查 | 通过；注入漂移的负向测试正确返回 1 |
| HEVC 编码矩阵（Task 12b） | 7/7 通过：720p/1080p、GOP 30/60/120、B 帧、intra-refresh、10bit、4:4:4 |
| SDK 视频（Task 15b） | CTest `sdk_video` 通过（320x180 RGBA）；Python numpy 拉帧通过 |
| 启动冒烟（Xvfb + mock） | 通过；23 个 topic SUBACK 全部成功，granted_qos1=23 |
| UI 截图校验（Xvfb + scrot + Pillow） | 通过；窗口非全黑，mean≈70–71、peak=255、colors≈9600 |
| 一键验证 `tests/run_all.py --with-app --xvfb --fail-on-skip` | 通过 6 / 执行 6，失败 0，跳过 0，pass_rate=1.0 |
| 头文件规范 | 61 个手写头统一为 `.hpp`；构建、CTest、Python、门禁全部回归通过。保留 `gen/messages.pb.h`（protoc 生成）、`sdk/include/rm2027_sdk/rm2027_c.h`（C ABI）、`3rdparty/imgui/include/my_imgui_config.h`（第三方配置） |
| 可维护性重构 | 第一批：State 拆为 `MatchSnapshot`/`SessionState`/`UiState`；`CommandActions` 门面；F1 装配独立文件；F3 协议页拆 4 个区块；`TrimAscii` 去重。第二批：登录拆到 `start_panel_login.cpp`（`start_panel.cpp` 947 行）、战术地图拆到 `commander_panel_map.cpp`；第三批：哨兵/飞镖/空中页签拆到 `commander_panel_tabs.cpp`、共享控件拆到 `commander_panel_controls.*`；第四批：指挥台按左/中/右栏拆为 `commander_panel_left/center/right.cpp`，布局与原语拆到 `commander_panel_layout.*`（`commander_panel.cpp` 1,719→285 行）。行为不变，门禁 6/6 |
| 综合指挥台数据核对（rm2027-sim-server） | 与模拟服务器 `/api/state` 逐项一致：红 306/82/166/12、蓝 101 阵亡/103 166/104 54/107 418；基地 9100/9400、前哨 0/700、经济 5340、伤害 10002:8357、控制度 0:0、科技 4。修复中途接入时 `GlobalUnitStatus` 只给当前血量导致的血条满格问题（按 2027 规则最大血量兜底） |
| 本地严格门禁 `--skip-build --with-app --xvfb --fail-on-skip` | 通过 5 / 执行 5；跳过项按失败计 |

## 2. 执行命令与证据

```sh
unset LD_LIBRARY_PATH
python3 build.py --release --no-run
ctest --test-dir build/linux-release --output-on-failure
python3 -m unittest discover -s tests -p "test_*.py" -v
python3 tools/mock_rm_server.py --selftest
python3 tools/check_protocol.py
python3 tests/run_all.py --with-app --xvfb --fail-on-skip
```

CI 工作流（`.github/workflows/ci.yml`）执行等价命令：
`python3 build.py --release --no-run` + `python3 tests/run_all.py --skip-build --with-app --xvfb --fail-on-skip`。

原始日志位于 `tests/results/`：

| 文件 | 内容 |
|---|---|
| `latest.json` | 一键验证逐项结果与通过率 |
| `build.log` | 构建输出 |
| `ctest.log` | CTest 输出 |
| `protocol_check.log` | 协议一致性 |
| `mock_selftest.log` | mock 自检 |
| `python_tools.log` | 22 项 Python 测试 |
| `smoke_app.log` | 启动冒烟与 SUBACK |
| `smoke_mock.log` | 冒烟期间 broker 日志 |
| `smoke_ui.png` | 冒烟窗口截图（自动校验非全黑；扫描平均亮度/峰值/颜色数） |

关键实测输出：

```text
MQTT SUBACK 结果 peer=127.0.0.1:56743 ok=23 failed=0 granted_qos1=23
843 checks, 0 failed
Ran 22 tests ... OK
100% tests passed, 0 tests failed out of 8
[PASS] p0_features TimedState + CommandService
[PASS] sdk_video 320x180 sequence=1 frame_count>0 non_zero=57600
HEVC 编码矩阵：7 项，失败 0
通过 6 / 执行 6，失败 0，跳过 0
UI 截图通过 mean≈70–71 peak=255 colors≈9600
```

### 2.1 P0 UI 与回放实测截图（Xvfb 1280×800）

| 截图 | 验证点 |
|---|---|
| `tests/results/p0_blind_mode.png` | F5 盲操覆盖层完全遮住登录页/正常 HUD，显示阶段/倒计时/HP/弹量/热量与图传；F3 打开时覆盖层自动让位，F5 可退出 |
| `tests/results/p0_control_watchdog.png` | 比赛中断开 mock broker 后 300ms 内出现红色横幅“控制链路异常……按键已释放” |
| `tests/results/p0_video_mask.png` | 比赛模式无 UDP 图传时显示“图传未就绪：等待视频流”遮罩，正常 HUD/准星仍可用 |
| `tests/results/p0_replay_f3.png` | `--replay` 回放 2026-12-05 抓包：F3 显示 GameStatus/RobotDynamicStatus 等到达计数、10s 速率与“实时”时效 |

控制看门狗恢复验证：重启 broker 后日志出现 `控制链路已恢复：KeyboardMouseControl 重新发布成功`，红色横幅自动消失。

## 3. 测试用例覆盖

| 类别 | 用例 | 结果 |
|---|---|---|
| 发送校验 | CustomControl 60/61B、CustomByteBlock 300/301B、MapClick 6/7/8B、键盘 16bit、robot_health 0/8/9、雷达 0/8/9、topic/type 不匹配 | 通过 |
| 重连退避 | 失败 0/1/2/3/4/5/6/7/1000 次对应 100→5000ms | 通过 |
| Event 去重 | 窗口内重投抑制、窗口后恢复、不同 payload、环形溢出、Reset | 通过 |
| 雷达双格式 | nested/flat 往返、非法长度拒绝、默认 nested | 通过 |
| 元数据 | 32 条、9 上行/23 下行、订阅 topic 全覆盖 | 通过 |
| Rune | 字段=1、10Hz 限频、未连接不误报、二次确认 | 通过（39 断言） |
| 视频统计/重组 | 分片计数、速率窗口、非法长度、槽覆盖 | 通过（`video_stats`、`video_receiver`） |
| 场景回放 | 合法场景执行、非法 JSON/topic 拒绝、倍速/循环 | 通过 |
| 抓包回放 | binary-v2 文件头/CRC/记录边界、只回放 MQTT RX、时间戳排序、倍速/循环 | 通过（3 项 Python 单测 + 1178 条真实抓包联调） |
| 失效安全 | 窗口失焦清零、断链停止上报并清零、300ms 看门狗触发/恢复、断链时 CommandService 待回执指令标 Failed | 通过（代码审查 + Xvfb 断链截图） |
| 盲操/图传遮罩 | F5 全屏覆盖、F3 让位、图传未就绪/断流提示不遮挡操作 | 通过（截图） |
| F3 最近摘要 | 23 个下行 topic 全部写入最近字段摘要；新增“时效”列（实时/过期/失效）与“指令审计”表；UI 截图自动校验窗口已渲染 | 通过（`smoke_ui.png` + 摘要代码审查） |
| P0 时效/指令 | TimedState 的 Fresh/Stale/Lost/Unknown、断链标记；CommandService 的非法包拒绝、断链拒绝、3s 地图限频、幂等窗口、关键动作确认、哨兵回执、回执超时、断链取消待回执指令 | 通过（`p0_features`） |
| 弱网代理 | 丢包/重复/乱序/坏长度/帧号跳变计数与 seed 复现 | 通过 |
| HEVC 发送工具 | NAL 识别、帧切分、分片头、回环 UDP 重组 | 通过（5 项） |
| HEVC 编码矩阵 | 7 组配置均编码并回读解码成功；intra-refresh 产生 1 个关键帧 | 通过（`hevc_encode_matrix`） |
| SDK | 15 条原生结构编解码、C ABI 空指针/非法 JSON/重复 stop、Python 经 mock 收发 | 通过（137 断言 + 1 集成） |
| SDK 视频 | UDP 分片→重组→HEVC 解码→RGBA；C ABI 与 Python numpy 均校验 320x180 像素 | 通过（`sdk_video` + Python） |
| 协议一致性 | 正向通过、负向漂移检出 | 通过 |

## 4. 分项验收状态

| AC | 状态 | 证据/说明 |
|---|---|---|
| AC-1 发送校验 | 通过 | 边界断言 + PublishCommand/CommandService 门禁；非法时 publish 调用次数=0；三条直发路径已收敛 |
| AC-2 QoS/SUBACK/重连 | 通过 | granted_qos1=23；退避与去重单测；断链后 TimedState 标记 Lost |
| AC-3 图传恢复与指标 | 部分通过 | 参数集注入、分片/解码指标与 F12 已测；真实官方流恢复需现场 |
| AC-4 codec/雷达/Rune | 通过（本地能力） | 雷达与 Rune 通过；HEVC/H264/MJPEG 解码器均已编译进新 FFmpeg |
| AC-5 协议调试与场景 | 通过 | F3 页、场景回放、clientID/订阅审计 |
| AC-6 弱网与发送工具 | 通过 | 代理与分片发送通过；HEVC 编码矩阵 7/7（Task 12b） |
| AC-7 SDK/C/Python | 通过（本地） | 消息 SDK/C/Python 通过；视频接收 C ABI 与 Python numpy 拉帧通过（Task 15b） |
| AC-8 一致性与文档 | 通过 | 检查脚本正/负向、文档四件套与追踪表 |
| AC-9 构建/回归/性能 | 部分通过 | 构建与回归全绿；性能未在真实 GPU 采样，按未验证处理 |
| AC-10 交付质量 | 4/5 | 本地交付项全部完成；真实 broker/图传/硬件仍需现场 |

## 5. 未验证与现场项

1. **真实裁判系统 broker**：未连接 `192.168.12.1`，SUBACK QoS、实际 topic 集合与断线行为需现场确认。
2. **官方图传码流**：未接入真实图传；内嵌参数集为 RM2026 抓取样本，分辨率变化后需替换。
3. **硬件解码**：当前仅有 llvmpipe 软件 Vulkan；hevc_cuvid 未在真实 GPU 上验证（新库已编译 cuvid 解码器）。
4. **盲操/告警现场可读性**：Xvfb 下已验证遮挡与文案正确；真实赛场光照、图传致盲时的人工可读性需队员现场确认。
5. **真实抓包回放时延**：回放按抓包时间线工作，但不模拟真实 broker 的网络抖动；断链/弱网仍用 `udp_weaknet_proxy.py` 与停启 broker 验证。
6. **性能数值**：未采集真实 GPU 下帧时间；`F12` 指标与热路径原子/快照设计已通过静态审查。
7. **GitHub Actions 远端执行**：`.github/workflows/ci.yml` 已配置，但本机无法运行 GitHub Runner，未宣称远端 CI 已通过；本地等价门禁已全绿。
8. **FFmpeg 分发合规**：为启用 HEVC 编码引入 libx265（GPL），新库许可证为 GPL v2+；部署环境需安装 `libx265.so.199`。此前 Task 12b/15b 的阻塞已由本次重建解除。

## 6. 复现与清理

```sh
# 完整复现
python3 tests/run_all.py --with-app --xvfb

# 清理测试残留（如有）
rm -rf tests/results
pkill -f tools/mock_rm_server.py || true
pkill -f 'build/linux-release/RoboGo' || true
```

测试使用空闲端口与临时文件，连续执行两次结果一致；未发现残留进程。
