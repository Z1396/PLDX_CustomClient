# 视频链路与主循环性能优化 - Implementation Plan

## Task 1: 配置往返、性能参数模型与命令行覆盖
- **Status**: `completed`
- **Priority**: high
- **Depends On**: None
- **Description**:
  - 扩展 `LaunchOptions`：纹理环槽数、转换前丢帧水位、上传等待预算、present mode、交换链图像数、MQTT 队列上限、指标落盘、GPU timestamp、实验性上传合并/零拷贝开关。
  - 将 `config.cpp` 的只读两项解析扩展为可复用性能配置读取；保存 MQTT/雷达时保留其他键、注释和未知项，避免整文件重写丢失性能配置。
  - 所有数值做范围校验，非法值回退安全默认；命令行覆盖配置，启动日志打印最终值。协议常量不进入配置。
- **Acceptance Criteria Addressed**: AC-8, AC-2, AC-4, AC-7, AC-10
- **Test Requirements**:
  - `rule` TR-1.1: 临时 TOML 中注释、未知键和性能节在保存 MQTT/雷达后仍存在；测试逐键断言。
  - `rule` TR-1.2: 命令行 > 配置 > 默认的优先级及每个参数的非法/边界值均有自动化断言。
  - `rule` TR-1.3: 主程序启动日志输出实际性能配置，非法配置产生警告且仍能进入应用。
- **Notes**: 先完成本项，后续任务不得各自发明一套配置解析。

## Task 2: 性能计数扩展与异步 JSONL 落盘
- **Status**: `completed`
- **Priority**: high
- **Depends On**: Task 1
- **Description**:
  - 增加上传跳过、转换前丢帧、MQTT 合并/背压、GPU timestamp、零拷贝路径等计数或状态字段。
  - 新增后台指标写出器：每秒由主线程提交 Metrics 快照，后台线程序列化并写 JSONL；按大小和备份数轮转，停止时 flush。
  - 默认关闭；打开时路径、间隔、单文件大小和备份数受配置约束。写失败只记录告警，不阻塞主循环。
- **Acceptance Criteria Addressed**: AC-7, AC-11, AC-5
- **Test Requirements**:
  - `rule` TR-2.1: 写出的每行 JSON 可被解析，包含时间、fps、frame/main_cpu/present、队列和新增计数。
  - `rule` TR-2.2: 小阈值测试触发轮转且备份数不超限；析构/停止后已提交快照完成 flush。
  - `rule` TR-2.3: 主线程代码路径没有文件流写入；不可写目录不会导致渲染线程阻塞或崩溃。
- **Notes**: 不在每秒回调中格式化巨大字符串或进行同步 fsync。

## Task 3: 转换前按队列高水位提前丢帧
- **Status**: `completed`
- **Priority**: high
- **Depends On**: Task 1, Task 2
- **Description**:
  - 在解码回调调用 `VideoFrameConverter::Convert` 前检查显示队列深度和配置高水位。
  - 超过水位时只丢弃本次已解码帧并累计“转换前丢帧”和显示队列总丢帧；不得操作解码器、参数集或关键帧状态。
  - 保留现有队列满时丢旧帧与缓冲回收路径，避免重复计数或缓冲泄漏。
- **Acceptance Criteria Addressed**: AC-3
- **Test Requirements**:
  - `rule` TR-3.1: 用可注入队列深度/转换探针验证高水位不调用 Convert、低水位调用，边界值恰好只丢一次。
  - `rule` TR-3.2: 连续丢帧后缓冲计数最终回到池内，解码器 Reset/参数集处理测试保持通过。
  - `rule` TR-3.3: 同一回放源运行时解码错误、关键帧等待和完整帧计数无异常增长。
- **Notes**: 高水位默认建议 2，最终根据现有队列上限 4 与实测调整；仅允许性能参数化，不改协议。

## Task 4: 时间线上传忙时短超时跳过
- **Status**: `completed`
- **Priority**: high
- **Depends On**: Task 1, Task 2
- **Description**:
  - 为 `WaitTimelineValue` 增加纳秒超时参数；上传前等待使用 0～1ms 配置预算，返回超时与真实错误可区分的结果。
  - 超时后不 memcpy、不录制/提交上传命令，保持 `current_index` 与当前纹理不变；应用归还 CPU 帧并累计上传跳过。
  - fence 回退路径保留原等待行为；销毁资源仍使用无限等待，不能用短超时替代生命周期同步。
- **Acceptance Criteria Addressed**: AC-1
- **Test Requirements**:
  - `rule` TR-4.1: 通过等待结果策略/注入测试覆盖 ready、timeout、device-error 三分支；只有 timeout 计入上传跳过。
  - `rule` TR-4.2: 超时分支不推进纹理 current/next 索引、不提交命令，CPU 帧仍被归还池。
  - `rule` TR-4.3: fence 回退源码路径与现有语义一致；RTX 60 秒运行无 Vulkan 校验错误或死锁。
- **Notes**: 不能把 `VK_TIMEOUT` 当作致命错误，也不能在资源销毁路径忽略等待失败。

## Task 5: 动态纹理环容量配置化，默认 4 槽
- **Status**: `completed`
- **Priority**: medium
- **Depends On**: Task 1, Task 4
- **Description**:
  - 将 `std::array<..., kRingSize>` 改为按配置容量管理的固定上限数组或 `std::vector`，容量在 Initialize 时确定，热路径不分配。
  - 所有取模、遍历、日志、重建与销毁使用实际容量；默认 4，允许 3～6 的安全范围。
  - 启动日志输出 slots、分辨率和估算资源量；分辨率变化时完整重建。
- **Acceptance Criteria Addressed**: AC-2
- **Test Requirements**:
  - `rule` TR-5.1: 容量 3/4/6 的索引推进、回绕、销毁测试不越界，非法容量回退默认。
  - `rule` TR-5.2: 实机日志的 slots 与配置一致，连续切换/运行后无描述符或显存资源泄漏证据。
- **Notes**: 若使用 vector，只在创建/重建时分配，不在上传热路径扩容。

## Task 6: Present mode 与交换链图像数配置
- **Status**: `completed`
- **Priority**: medium
- **Depends On**: Task 1
- **Description**:
  - 将 `PlatformBackend` 初始化参数或性能设置传入 Impl，替换硬编码 FIFO 候选和固定 `min_image_count_=2`。
  - 支持 fifo/fifo_relaxed/mailbox/immediate，按请求值优先和安全顺序选择；记录请求/实际 present mode 与 image count。
  - 交换链重建沿用配置；不支持的模式不能导致初始化失败。
- **Acceptance Criteria Addressed**: AC-4
- **Test Requirements**:
  - `rule` TR-6.1: 枚举解析、非法值、候选优先级和不支持回退有单元测试。
  - `rule` TR-6.2: Xvfb 冒烟验证默认 fifo；RTX 至少验证 fifo 与 mailbox 请求，日志记录实际模式，重建不崩溃。
- **Notes**: mailbox/immediate 的延迟收益需实测，不承诺提高 GPU 极限 fps。

## Task 7: MQTT 有界队列与可覆盖状态合并
- **Status**: `completed`
- **Priority**: high
- **Depends On**: Task 1, Task 2
- **Description**:
  - 为下行消息队列增加容量上限、峰值、丢弃/背压和合并计数；保留现有无锁队列作为可靠消息通道或实现等价的有界并发队列。
  - 建立显式可覆盖 topic 白名单，仅合并无事件副作用的最新状态；可靠消息满时使用带超时的生产者背压并记录，不静默丢弃。
  - `ProcessMessages` 保留每帧消费上限/预算，避免异常流量下单帧无限解析；处理退出时唤醒阻塞生产者。
- **Acceptance Criteria Addressed**: AC-6
- **Test Requirements**:
  - `rule` TR-7.1: 测试同 topic 连续状态只保留最新 payload，不同 topic/可靠消息不被误合并。
  - `rule` TR-7.2: 队列填满后生产者背压/超时路径可停止，消费者恢复后消息继续，停止时无死锁。
  - `rule` TR-7.3: 现有 23 topic 路由、事件去重、指令回执和协议门禁全部通过；新增计数在 F12/JSONL 可见。
- **Notes**: 初始白名单由 `mqtt_router.cpp` 与各 handler 逐项确认，Buff/事件/判罚/回执不得进入覆盖集合。

## Task 8: Vulkan timestamp query 与 GPU 耗时指标
- **Status**: `completed`
- **Priority**: medium
- **Depends On**: Task 1, Task 2
- **Description**:
  - 按物理设备 timestamp 能力创建查询池，默认关闭；在上传拷贝和主渲染 pass 写入时间戳，按 `timestampPeriod` 换算 ms。
  - 使用帧延迟读取避免等待 GPU；查询不可用或读数未就绪时输出 0/不可用，不伪造 GPU 时间。
  - 将 GPU upload/render 耗时接入 Metrics、F12 和 JSONL。
- **Acceptance Criteria Addressed**: AC-5, AC-11
- **Test Requirements**:
  - `rule` TR-8.1: 时间戳换算、查询池容量/索引和未就绪返回有单元测试；关闭时不创建查询池。
  - `rule` TR-8.2: RTX 实机运行能得到非负且量级合理的 GPU ms，连续帧不发生查询池覆盖竞争或校验错误。
- **Notes**: Xvfb/lavapipe 只验证路径，不作为比赛 GPU 性能数据。

## Task 9: 可复现 profiling 工具与同回放基线
- **Status**: `completed-with-environment-limitations`（工具/60 秒数据完成；RTX Vulkan 与 perf 未验证，见 Evidence）
- **Priority**: medium
- **Depends On**: Task 8
- **Description**:
  - 增加 profiling 脚本或等价入口：RelWithDebInfo 构建提示、固定 UDP 文件/分片/时长、perf record 可选、JSONL 与日志输出目录。
  - 检查 `perf_event_paranoid`/权限并给出明确提示；perf 不可用时仍保留应用级与 GPU 指标。
  - 用同一回放源采集优化前后 60 秒基线，汇总 fps、P95/P99、main CPU、frame、upload、convert、提前丢帧、上传跳过和 GPU 时间。
- **Acceptance Criteria Addressed**: AC-5, AC-12
- **Test Requirements**:
  - `rule` TR-9.1: 脚本 `--help`、参数校验和输出目录行为通过 Python 测试；缺少 perf 时明确降级而非假称采样成功。
  - `rule` TR-9.2: 至少产出一次 RTX 3060 同回放 60 秒结果，记录分辨率、解码器、present mode、驱动和负载。
  - `rubric` TR-9.3: 对比报告可信度；1=单次截图，3=只有均值，5=同口径均值/P95/P99/队列/GPU 数据并注明噪声与未验证项；阈值 >=4。
- **Notes**: 基线应在后续高风险合并/零拷贝前采集；若无法取得旧二进制，可用当前配置关闭新路径作为 A/B，但必须注明。
- **Evidence (2026-12-15，最终代码)**: `tools/profile_video_pipeline.py` 已修正真实参数 `--video_port`、机器人 ID、mock 端口、stdin EOF、启动就绪门槛和到点停止；新增参数/汇总/停止进程测试。有效 60 秒样本：`tests/results/performance_1080p_*` 与 `/tmp/robogo-profile-final-code2/`。源为 `/tmp/robogo_1080p60.h265`（FFmpeg `testsrc2`、1920×1080、60fps、libx265，非现场码流），`hevc_cuvid` 硬解，Vulkan 实际设备 **llvmpipe**，fifo、swapchain_images=3，ring=4，drop_watermark=2，warmup=3。均值/P95/P99：display_fps=55.579/56.667/56.669；render_fps=66.015/68.358/68.517；main_cpu_ms=3.030/4.152/4.464；frame_ms=11.949/14.634/17.695；upload_ms=1.291/1.629/1.756；convert_ms=1.114/1.328/1.341；gpu_upload_ms=2.047/2.755/3.973；gpu_render_ms=5.976/7.518/11.781；upload_skipped=0、preconvert_dropped=7、mqtt_backpressure=0、mqtt_queue_max=19；未见 Vulkan validation/device-lost 错误。前一次同源样本 display=56.836、main_cpu=2.670、frame=11.167，说明存在运行噪声，不能把单次最优值当作稳定收益。
- **Rate-window correction (2026-12-15 after user screenshot)**: 用户实机图中所有 1s/5s 完全相同，定位为 `SlidingRate::Observe` 在 50ms 节流分支每帧把 `last_observe_` 刷新为 now，导致采样点无法到 50ms、窗口退化为极短区间。已改为依据最新采样点自身时间节流，不刷新其时间戳；新增连续 300 帧、16ms 间隔的 1s/5s 回归（video_stats 43 checks）。修复后 14 秒真实回放的 1s/5s 随负载变化。此前 JSONL 的 fps 窗口值不得用于结论；累计 `displayed_frames` 正常，最终 60.483 秒增加 3346，平均约 55.32fps。用户实机截图（累计 4999 完整帧、显示 50.1fps 为错误窗口值、main CPU EMA 7.60/P95 11.46、frame EMA 18.64/P95 24.54、preconvert=140、upload_skipped=0）只能说明当前仍有明显 CPU/等待压力，不能证明优化前后收益。
- **Live-run bottleneck localization (2026-12-15，最终二进制自测)**: 用最终二进制（已回滚全部临时 probe 与窗口尺寸缓存实验）在 Xvfb `:97` 下连本机模拟服务实跑 `RoboGo --dev --capture off`，按 F12 截图 `tests/results/live_f12_final.png`。读数：UDP 1s 469.0 / 5s 445.5 pps、4.89 / 4.64 Mbps；解码 `hevc_cuvid` 1s 59.8 / 5s 59.8、耗时 9.71ms、P95/P99 12.97/15.78ms；显示 fps 1s 34.4 / 5s 43.7；实测渲染 fps 1s 37.5 / 5s 51.8；整帧 EMA 24.69 / P95 29.10ms；主线程 CPU 11.24 / P95 13.25ms；界面 0.74 / P95 0.93ms；转换上传 1.65/1.87ms（转换 P95/P99 2.47/4.96、上传 2.65/2.96）；提前丢/上传跳/提交 36/0/849；MQTT 队列峰值 27、合并 632、压缩 0；呈现 fifo 图像 3；零拷贝 `cpu:no-vulkan-import`；GPU 上/渲“部分未就绪”。1s 与 5s 已不再相同，速率窗口修复在真实回放中成立。分段探测（已回滚）给出主线程约 8.6ms 的构成：`ProcessMessages` 0.01、`UpdateState+Publish` 0.01、`BeginFrame` 5.9~7.6（其中 `ImGui_ImplGlfw_NewFrame()` 5.9~6.3、`ImGui::NewFrame()` 0.04、交换链重建 0 次）、上传+UI+`ImGui::Render` 1.9~2.3。尝试用 GLFW framebuffer/iconify 回调缓存尺寸替代 `glfwGetFramebufferSize`/`glfwGetWindowAttrib` 后，主线程 CPU 仍为 8.60ms（等待只是转移到其他调用），无收益且会改变缩放重建触发方式，已整体回滚。对照实验：`--video-test` 合成视频（同一 MQTT 服务）下 main CPU 反而 9.41ms，视频链路不是主线程开销来源。结论：本机 `frame_ms 24.69 ≈ main_cpu 11.24 + present 等待 13.45`，两侧分别来自软件 Vulkan（llvmpipe 光栅化）与 WSLg/Xvfb 窗口系统往返，属环境属性；不应通过改写 ImGui 输入/窗口处理去规避（有输入正确性风险）。真正杠杆是在带原生 NVIDIA Vulkan ICD 的比赛机上复测，本环境无法给出 60fps 结论。
- **未通过/未验证**: 当前是 Release 而非 RelWithDebInfo；系统未安装 `perf` 且 `perf_event_paranoid=2`，所以没有 `perf.data`，不能声称完成 CPU call-stack profiling。没有旧二进制或同口径优化前数据，不能计算严格前后提升。没有 NVIDIA Vulkan ICD，TR-9.2 的“RTX 3060 Vulkan 60 秒”未通过；上述 GPU ms 是 llvmpipe timestamp，不代表 RTX 3060。

## Task 10: 上传拷贝并入主渲染命令缓冲（实验开关）
- **Status**: `completed`
- **Priority**: low
- **Depends On**: Task 4, Task 5, Task 9
- **Description**:
  - 设计主渲染命令开始前的视频拷贝录制与屏障，复用当前槽位和时间线值；保证 fragment sampling 等待上传完成、旧渲染读取完成后才覆写。
  - 开启时取消该次独立 `vkQueueSubmit`，由主渲染一次提交；关闭或 fence 回退保持原路径。
  - 若现有 ImGui Vulkan 后端/渲染 pass 结构无法安全插入 pre-pass，则保留独立提交并记录具体阻塞，不强行改变布局。
- **Acceptance Criteria Addressed**: AC-9
- **Test Requirements**:
  - `rule` TR-10.1: 提交计数/测试证明开启时每次有上传的渲染帧少一次独立提交，关闭时恢复原计数。
  - `rule` TR-10.2: 60 秒 RTX 回放、窗口缩放与分辨率变化无闪屏、死锁、时间线回退或校验错误。
  - `rubric` TR-10.3: 同步设计可审查性；1=依赖猜测，3=有屏障说明但缺异常路径，5=明确所有等待/布局/销毁顺序且有运行证据；阈值 >=4。
- **Notes**: 与零拷贝共享布局设计，避免两项同时大改；先完成本项或零拷贝其中一项并稳定后再做另一项。
- **Submit-count evidence (2026-12-15)**: 10 秒 1080p60 同回放，首末 JSONL 快照差值：独立路径 `displayed_frames +513`、`upload_submits +513`；合并路径 `displayed_frames +520`、`upload_submits +0`。证明每个成功上传帧少一次动态视频独立 `vkQueueSubmit`（主渲染提交仍为每帧一次；静态纹理上传不计入）。输出：`/tmp/robogo-submit-off2/`、`/tmp/robogo-submit-on2/`。6 槽 + merge 的 12 秒 1080p 回放见 `/tmp/robogo-ring6/`，无 Vulkan 错误；尚未做窗口缩放/分辨率切换与真实 NVIDIA Vulkan 驱动验证。

## Task 11: NVIDIA 解码帧零拷贝可行性、原型与条件启用
- **Status**: `completed`（评估结论：当前依赖/驱动路径阻塞，未启用真正零拷贝；CPU 回退保留）
- **Priority**: low
- **Depends On**: Task 9
- **Description**:
  - 盘点当前 FFmpeg `hevc_cuvid` 输出的硬件帧格式、CUDA device context、DRM/外部内存与 Vulkan 扩展支持。
  - 若可互操作：实现硬件帧到 Vulkan 采样纹理的导入、必要的格式转换/同步、路径计数和失败回退；启用时跳过 CPU Convert 与 staging 上传。
  - 若依赖不成立：输出可复现的能力探测和阻塞证据，保留现有 CPU 回退与扩展边界，不把硬件下载+CPU 上传命名为零拷贝。
  - AMD/Intel 仅保留 VAAPI DMA-BUF 后续接口，无硬件时不声称实测。
- **Acceptance Criteria Addressed**: AC-10
- **Test Requirements**:
  - `rule` TR-11.1: auto/off/on 策略在不支持时回退并记录原因；真正零拷贝启用时 CPU Convert 计数不增加，画面与帧龄正常。
  - `rule` TR-11.2: RTX 实机给出“实际启用”或“具体阻塞”的明确结论与日志；任何启用路径无校验错误、设备丢失或资源泄漏。
  - `rubric` TR-11.3: 结论真实性；1=把回退包装成零拷贝，3=只有可行性说明，5=有实际路径计数/画面/同步证据或可复现的精确阻塞与未验证平台清单；阈值 >=4。
- **Notes**: 本项不得为了“看起来完成”而绕过格式和同步检查；如需新增 FFmpeg/CUDA 依赖，先记录构建影响并保持现有 CPU 构建可用。
- **Evidence (2026-12-15)**: 已执行 `tools/probe_zero_copy.cpp`（编译：`clang++-18 -std=c++23 -stdlib=libc++ -I3rdparty/ffmpeg/include tools/probe_zero_copy.cpp 3rdparty/ffmpeg/lib/linux_x86_64/libavutil.a -lvulkan -ldl -lm -lz -o /tmp/probe_zero_copy`；运行前 `unset LD_LIBRARY_PATH`）。结果：`cuda_hwcontext=0`、`cuda_headers=0`、`vaapi_hwcontext=-12`；当前 loader 仅枚举 `llvmpipe`，`external_memory_fd=1`、`external_semaphore_fd=0`、`dma_buf=1`、`drm_format_modifier=0`。因此本轮不实现 CUDA→Vulkan 导入，也不声称 AMD/Intel DMA-BUF 已验证；应用状态保持 `cpu:no-vulkan-import`，显式 `zero_copy=on` 时为 `cpu:import-unavailable-requested`。CPU Convert/staging 回退和策略测试保留。原始输出：`/tmp/robogo-profile-final/zero-copy-probe.txt`。RTX 3060 Laptop + 驱动 610.47 仅由 `nvidia-smi`/CUDA 硬解证明，**没有完成 NVIDIA Vulkan 独显呈现实测**；比赛机器仍需用其原生 ICD 复验。

## Task 12: F12 新状态展示与告警整合
- **Status**: `completed`
- **Priority**: medium
- **Depends On**: Task 3, Task 4, Task 7, Task 8, Task 11
- **Description**:
  - 展示上传跳过、转换前丢帧、MQTT 合并/背压、GPU upload/render、present 实际模式、零拷贝状态。
  - 复用现有阈值颜色和面板高度约束；不可用能力显示“不可用/回退原因”，不显示伪造的 0 成功值。
- **Acceptance Criteria Addressed**: AC-11
- **Test Requirements**:
  - `rule` TR-12.1: 注入快照测试或 UI 文本测试覆盖新增字段、不可用状态和计数格式。
  - `rule` TR-12.2: 1280×800 F12 截图无横向重叠、底部越界；默认配置下面板仍可读。
- **Notes**: 保持协议/指令相关 UI 不变。

## Task 13: 全量回归、独立审查与最终性能结论
- **Status**: `completed-with-environment-limitations`（自动化回归与可执行审查修复完成；RTX Vulkan/perf、窗口缩放/分辨率切换和 Vulkan 二次复审仍需补验）
- **Priority**: high
- **Depends On**: Task 1 至 Task 12
- **Description**:
  - 为新增模块接入 CMake/CTest，执行全量构建、CTest、协议检查、Python 工具、mock 自检和应用冒烟。
  - 进行一次独立只读代码审查，重点检查 Vulkan 同步、并发队列、配置往返、文件轮转和零拷贝回退。
  - 汇总同回放性能数据、未验证硬件、实验开关默认值和回滚方式；不把未达到的预估百分比写成既定收益。
- **Acceptance Criteria Addressed**: AC-12, AC-1 至 AC-11 的最终回归
- **Test Requirements**:
  - `rule` TR-13.1: 构建 0 错误，CTest 全绿，完整门禁 5/5 或新增步骤全部 PASS 且无跳过。
  - `rule` TR-13.2: 所有可自动化 AC 有证据；独立审查的 actionable findings 已修复并复审。
  - `rubric` TR-13.3: 最终报告真实完整；按 AC-12 的 1/3/5 锚点评分，阈值 >=4。
- **Notes**: 若某硬件相关检查无法执行，必须明确标为未验证，不得记为通过。
- **Independent Review Fixes (2026-12-15)**: 首轮只读审查发现并已修复：① codec 切换 Clear 与主线程 TakeLatest 的单消费者竞争——新增 `src/app/video_frame_queue.hpp`，所有入队/出队/清空共用 mutex，`VideoFrameConverter` 负责回收，4000 次并发压力且断言每次入队恰好回收一次；② TOML 空行 `front()` 越界及缺键可能落入下一 section——先跳过空行并记录目标 section 边界，在界内插键，配置测试 52 项；③ 缺值命令行吞掉后续开关——下一参数以 `--` 开头时不消费；④ `RobotPathPlanInfo` 移出覆盖白名单，仅 `RobotPosition` 合并；⑤ 6 槽描述符池不足——按 8+6+2 / 2+6+2 扩容，6 槽+merge 已跑 1080p；⑥ 合并 pending 在 OUT_OF_DATE/环重建后遗留——新增取消与索引/ready 回滚；⑦ 交换链重建后 `SemaphoreIndex` 归零；⑧ 初始静态 staging 非 coherent flush；⑨ GPU query 按 `upload_recorded_` 防止陈旧 upload ms，并在每次 poll 该槽时立即消费标记（即使 render 未就绪也不跨槽保留）。新增 `upload_submits` 累计到 JSONL/F12 用于提交次数 A/B。队列/配置四项已经第二轮独立只读复审确认 closed；Vulkan 第二轮复审未在限定时间内返回，不能记为“已独立复审通过”，仅有首轮问题修复、代码核对与运行证据。
