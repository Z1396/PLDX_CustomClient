# RoboGo 操作说明

> 适用版本：2027 赛季自定义终端（本仓库当前工作区）
> 所有命令均在仓库根目录执行。Linux 下如遇 `GLIBCXX_... not found`，先执行 `unset LD_LIBRARY_PATH`。

## 1. 构建

```sh
# 推荐入口：自动选择 clang/libc++ 或 gcc，并生成 build/linux-release/RoboGo
python3 build.py --release --no-run

# 等价 CMake 方式
cmake --preset linux-release
cmake --build --preset linux-release -j 8

# 只构建单元测试
cmake --build --preset linux-release --target RoboGoTests RuneCommandTests
```

产物：

| 路径 | 说明 |
|---|---|
| `build/linux-release/RoboGo` | 主程序 |
| `build/linux-release/RoboGoTests` | 轻量单元测试 |
| `build/linux-release/sdk/librm2027_sdk.a` | 独立通信 SDK（静态库） |
| `build/linux-release/librm2027_c.so` | C ABI 共享库（Python/ctypes 用） |

本机一键构建：`python3 build.py --release --no-run`（自动选择 GCC/Clang + Ninja）；赛场运行统一按 Linux 准备。

## 2. 启动与登录

### 2.1 连接本地模拟裁判系统（推荐日常联调）

```sh
# 终端 1：模拟裁判系统（自带 MQTT broker，默认 127.0.0.1:3333）
python3 tools/mock_rm_server.py --robot-id 3

# 终端 2：客户端；ROBOGO_DEV_ROBOT_ID 会以 3 号步兵自动登录
ROBOGO_DEV_ROBOT_ID=3 ./build/linux-release/RoboGo --dev --video-test --capture off
```

`--dev` 已把 MQTT 地址指向 `127.0.0.1:3333`。若要连别的端口，显式给 `--mqtt_server tcp://127.0.0.1:<端口>`，并同时设置 `ROBOGO_DEV_MQTT_PORT=<端口>`（开发自动登录会覆盖地址，见第 7 节）。

### 2.2 连接真实裁判系统

```sh
./build/linux-release/RoboGo --mqtt_server tcp://192.168.12.1:3333
```

在登录面板选择阵营与机器人后登录；或设置 `ROBOGO_DEV_ROBOT_ID=<id>` 自动登录（仅联调使用）。

### 2.3 无桌面环境（CI/服务器）

```sh
Xvfb :99 -screen 0 1600x1000x24 &
DISPLAY=:99 XDG_SESSION_TYPE=x11 ./build/linux-release/RoboGo --dev --video-test
```

X11 后端会提供系统标题栏；WSLg 下 Linux 后端会自动检测并强制 GLFW 走 X11（XWayland），因此正常能看到标题栏和关闭按钮。若环境没有 XWayland，仍可用 `Ctrl+C` 或 `pkill -f build/linux-release/RoboGo` 结束。

### 2.4 一键验证与门禁

```sh
# 完整本地验证（构建 + 协议 + CTest + mock + Python + 启动/UI 截图）
python3 tests/run_all.py --with-app --xvfb --fail-on-skip

# 已有构建产物时的快速门禁
python3 tests/run_all.py --skip-build --with-app --xvfb --fail-on-skip
```

- `--fail-on-skip`：任一步骤被跳过也返回非 0，用于本地/CI 强制全量执行。
- 启动冒烟会用 `xdotool` 定位 `RoboGo` 窗口、`scrot` 截图，并用 Pillow 检查画面非全黑；缺少工具或 `--with-app` 时该项跳过。
- 截图保存在 `tests/results/smoke_ui.png`，逐项结果保存在 `tests/results/latest.json`。
- GitHub Actions 工作流 `.github/workflows/ci.yml` 执行等价门禁；远端 Runner 的实际结果需在推送后查看 Actions 页面。

## 3. 常用命令行参数

| 参数 | 说明 |
|---|---|
| `--dev` | MQTT 指向 `127.0.0.1:3333` |
| `--mqtt_server tcp://host:port` | 指定裁判系统地址 |
| `--mqtt-qos0` | 下行订阅回退 QoS0（默认 QoS1）；启动日志会打印实际 granted QoS |
| `--video_port 3334` | UDP 图传端口 |
| `--video-test` | 合成视频源，无图传时验证渲染/上传链路 |
| `--video-codec hevc\|h264\|jpeg\|auto` | 图传 codec；默认 hevc。新 FFmpeg 已含 HEVC/H264/MJPEG 解码器 |
| `--hevc-param-sets <file>` | 指定 Annex-B VPS/SPS/PPS 文件，替代内嵌 94B 兜底 |
| `--no-hevc-param-sets` | 关闭参数集兜底，只使用码流内参数 |
| `--capture off\|mqtt\|all` | 网络抓包档位，赛场建议 `off` 或 `mqtt` |
| `--radar-wire-format nested\|flat` | 雷达线上格式；默认 nested，显式指定会写入配置 |
| `--serial /dev/ttyUSB0` | 外接 RS232 手柄 |
| `--serial-baud 115200` | 手柄波特率 |
| `--serial-raw` | 打印手柄原始帧，用于核对私有布局 |
| `--serial-scale 900` | 摇杆满杆像素速度 |

## 4. 界面快捷键

| 键 | 功能 |
|---|---|
| `F12` | 性能浮层（网络—重组—解码—显示四区指标） |
| `F3` | 协议调试页（默认隐藏）：topic 计数/10s 速率/解析错误/数据时效/最近字段摘要/SUBACK/重连状态/雷达格式/指令审计 |
| `F5` | 盲操模式：全屏覆盖层保留图传/阶段倒计时/HP/弹量/热量；F3 打开时自动让位，再按 F5 退出 |
| `F1` | 重装装配浮层 |
| `Esc` | 切换比赛模式 |
| `M` | 小地图地形分层 |
| `I` | UDP 图传反转 |

## 5. 协议调试与联调工具

### 5.1 场景回放

```sh
python3 tools/mock_rm_server.py --robot-id 3 \
  --scenario examples/scenarios/hud_demo.json --repeat 3 --speed 2
```

场景格式：

```json
{"steps": [
  {"at": 0.0, "topic": "GameStatus", "data": {"current_round": 1, "current_stage": 4}},
  {"at": 1.5, "topic": "Event", "data": {"event_id": 9, "param": "1,2"}}
]}
```

`at` 为秒；`--repeat 0` 表示无限循环；`--speed` 为倍速。非法 JSON/topic/字段会在监听前报错退出。

### 5.2 抓包回放（真实下行复盘）

`--capture mqtt` 会生成 `logs/<会话>/network_capture.bin`。用内置 broker 回放其中的 MQTT 下行：

```sh
python3 tools/mock_rm_server.py --port 4333 \
  --replay logs/2026-12-05_14-26-01.199/network_capture.bin \
  --replay-speed 1 --replay-repeat 1
# 另开终端启动 RoboGo，服务器填 127.0.0.1:4333
```

- 只回放 **MQTT 接收**记录；UDP 图传分片不回放（体积大，视频请用 `--video-test` 或真实图传）。
- 文件格式 binary-v2：校验文件头/记录魔数/CRC；损坏记录跳过并计数。
- 启动后等待客户端连接再按原始时间线发送（最多等 10s）；`--replay-repeat 0` 表示无限循环。
- 回放模式不模拟上行响应，适合复盘下行状态与 UI；需要指令闭环时请用普通 mock 或 `--scenario`。

### 5.3 UDP 弱网代理

```sh
# 真实图传 3334 -> 代理 3335 -> 客户端 --video_port 3335
python3 tools/udp_weaknet_proxy.py --listen-port 3335 --target-port 3334 \
  --loss-rate 0.02 --duplicate-rate 0.01 --reorder-window 3 --delay-ms 5 --seed 7
```

支持 `--burst-loss`、`--bad-length-rate`、`--frame-skip-rate`、`--duration`；结束输出 JSON 计数。同 seed 可复现。

### 5.4 HEVC 分片发送

```sh
python3 tools/hevc_udp_sender.py --file demo.h265 --host 127.0.0.1 --port 3334 \
  --fps 30 --duration 5
```

只发送现成 `.h265`，不编码。随附 FFmpeg 无 HEVC 编码器，实时编码需自行准备带 libx265 的 FFmpeg。

## 6. 独立 SDK（消息通信）

```cpp
#include <rm2027_sdk/client.hpp>
#include <rm2027_sdk/messages.hpp>

rm2027::Client::Options opt;
opt.host = "127.0.0.1";
opt.port = 3333;
opt.client_id = "3";
rm2027::Client client(opt);
client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus> st) {
    // 回调在 IO 线程执行，禁止阻塞
});
client.start();
auto cmd = std::make_unique<rm2027::DartCommand>();
cmd->target_id = 1;
client.send(std::move(cmd));
```

构建示例：`cmake --build --preset linux-release --target rm2027_sdk_api_demo`。
C/Python：`build/linux-release/librm2027_c.so` 与 `sdk/python/rm2027_sdk.py`。

SDK 同时提供独立视频接收（Task 15b）：

```cpp
#include <rm2027_sdk/video_receiver.hpp>

rm2027::VideoReceiverOptions video_options;
video_options.port = 3334;
video_options.codec = "hevc";
rm2027::VideoReceiver video(video_options);
video.start();
rm2027::VideoFrame frame;
if (video.wait_for_frame(frame, 1000)) {
    // frame.rgba 为 RGBA，行连续
}
video.stop();
```

C ABI 使用 `rm_video_receiver_*`；Python 使用
`VideoReceiver(port=3334).read_frame()`（需要 numpy）。详见 `sdk/README.md`。

## 7. 已知行为与限制

1. `ROBOGO_DEV_ROBOT_ID` 自动登录会把 MQTT 地址重置为 `127.0.0.1:3333`；使用其他端口时同时设置 `ROBOGO_DEV_MQTT_HOST` / `ROBOGO_DEV_MQTT_PORT`。
2. 默认请求下行 QoS1，但 broker 可降级授予 QoS0；`F3` 页与日志显示实际 granted QoS。请求 QoS1 全部降级时会输出 WARN。
3. 触发式 Event 在 1 秒窗口内按完整 payload 去重，避免 QoS1 重投重复弹提示。
4. 内嵌 HEVC 参数集来自一次 RM2026 流抓取，分辨率/编码器变化后需用 `--hevc-param-sets` 替换。
5. 随附 FFmpeg 为 8.1 本地重建：含 HEVC/H264/MJPEG 解码、HEVC（libx265）编码与 cuvid；许可证 GPL v2+，运行依赖 `libx265.so.199`。
6. Linux 下 `libunwind: bad fde` 提示来自 libc++ 与静态 FFmpeg 的栈展开信息，不影响运行。
7. 失效安全：窗口失焦或断链时键鼠状态立即清零；比赛模式下 300ms 无成功 `KeyboardMouseControl` 上报会触发控制看门狗，顶部显示红色“控制链路异常”横幅并释放按键，恢复后自动消失。断链期间等待回执的指令会标为 Failed（不补发）。
8. 图传断流：比赛模式下保留最后一帧并显示“图传中断”遮罩；从未收到画面时显示“图传未就绪”。遮罩不影响键鼠控制与 F3/F5/F12。
9. 盲操模式（F5）只改变呈现，不改变控制链路；打开 F3 协议页时覆盖层暂时让位，关闭 F3 后恢复。

## 8. 结束运行

- 关闭窗口（X11 标题栏）或终端 `Ctrl+C`
- 兜底：`pkill -f 'build/linux-release/RoboGo'`
- 停止 mock：在其终端按 `q`，或 `pkill -f tools/mock_rm_server.py`
