# RM2027 独立通信 SDK（Task15 / Task16）

本目录提供不依赖 ImGui / 主程序源码的独立通信库：

- `rm2027_sdk`：静态 C++ 库，pimpl `Client` + `VideoReceiver` + 原生消息结构体；
- `rm2027_c`：共享库，句柄式 C ABI（异常不穿越边界）；
- `python/rm2027_sdk.py`：ctypes 封装，消息与视频接收均可用。

复用仓库已有的 `async_mqtt`、protobuf Lite、`spdlog` 与视频管线
（`src/io/video_stream_receiver`、`src/video/*`），并直接引用
`gen/messages.pb.cc` 与 `src/protocol/message_metadata.cpp`，不复制协议定义。

## 范围与依赖

- **消息**：MQTT 收发、9 条上行、22 条下行订阅、SUBACK/重连。
- **视频**：`VideoReceiver` 完成 UDP 分片重组、codec 探测、FFmpeg 解码，输出 RGBA；
  C ABI 为 `rm_video_*`，Python 为 `read_frame()`（需要 numpy）。
- 随附 FFmpeg 已用 `--enable-pic` 与 libx265 重建；Linux 运行时依赖
  `libx265.so.199`（`libx265-dev`/`libx265-199` 提供）。因 libx265 为 GPL，
  该 FFmpeg 构建的许可证为 GPL v2+，分发前请确认合规。
- HEVC 默认使用内嵌 2026 测试参数集；接真实官方流时请通过
  `hevc_param_sets_file` 指定对应 VPS/SPS/PPS 文件。

## 构建

在仓库根目录：

```bash
unset LD_LIBRARY_PATH
cmake --build --preset linux-release -j8
```

产物（默认）：

- `build/linux-release/sdk/librm2027_sdk.a`
- `build/linux-release/sdk/rm2027_sdk_api_demo`
- `build/linux-release/librm2027_c.so`

## C++ 用法

```cpp
#include "rm2027_sdk/client.hpp"
#include "rm2027_sdk/messages.hpp"

rm2027::Client::Options options;
options.host = "127.0.0.1";
options.port = "3333";
options.client_id = "my-client";

rm2027::Client client(options);
client.on<rm2027::GameStatus>([](std::unique_ptr<rm2027::GameStatus> status) {
    // 回调在 SDK 的 IO 线程执行：不要阻塞。
});
client.start();
client.send(std::make_unique<rm2027::CommonCommand>());
client.stop();
```

线程/所有权契约：

- `start()` 非阻塞；`stop()` 可重复调用，析构自动 `stop()`；
- 所有 `on<T>()` / `on_any()` 回调在 IO 线程执行，禁止阻塞；
- `send(std::unique_ptr<Message>)` 转移所有权，序列化/投递后由 SDK 释放；
- 自动重连：100ms 起指数退避、上限 5s，成功后重新订阅；
- `subscription_status()` 返回真实 SUBACK 结果与 granted QoS。

内置解码的下行：`GameStatus`、`GlobalUnitStatus`、`GlobalLogisticsStatus`、
`Event`、`RobotDynamicStatus`、`RadarInfoToClient`；其余下行可通过 `on_any()`
拿原始 protobuf 负载。

### 视频接收（C++）

```cpp
#include "rm2027_sdk/video_receiver.hpp"

rm2027::VideoReceiverOptions options;
options.bind_address = "0.0.0.0";
options.port = 3334;
options.codec = "hevc";   // hevc | h264 | jpeg | auto

rm2027::VideoReceiver receiver(options);
if (!receiver.start()) {
    // receiver.last_error() 给出 codec 不可用/参数错误等原因
}
rm2027::VideoFrame frame;
if (receiver.wait_for_frame(frame, 1000)) {
    // frame.width / frame.height / frame.rgba（RGBA，行连续）
}
receiver.stop();
```

线程契约：`start()` 非阻塞；`wait_for_frame()` 可在任意线程调用；`stop()` 可重复。
一个实例只支持一次 start 生命周期（stop 后请重新创建实例）。
固定 codec 不可用时 `start()` 返回 false；`auto` 模式按码流探测。

## C ABI

头文件：`include/rm2027_sdk/rm2027_c.h`。所有函数捕获全部异常并通过错误码返回；
`rm_client_last_error()` 为线程局部错误文本。

`rm_client_send_json()` 只支持 9 条上行消息；JSON 支持 int/double/bool/string，
bytes 字段（`CustomControl.data`、`MapClickCmd.robot_id`）使用十六进制字符串
（可带 `0x` 前缀）。未声明字段会被拒绝，缺失字段按 0/false/空串处理。

回调 `rm2027_message_cb(topic, fields_json, user)` 在 IO 线程执行，参数指针只在
回调期间有效；`rm_client_message_name()` / `rm_client_message_fields_json()`
返回的指针在下一次消息或销毁前有效。

视频 C ABI（`rm2027_c.h`）：

```c
rm2027_video_receiver *v = rm_video_receiver_new("0.0.0.0", 3334, "hevc", NULL);
rm_video_receiver_start(v);

unsigned char rgba[320 * 180 * 4];
int width = 0, height = 0;
unsigned long long sequence = 0;
int code = rm_video_receiver_read_rgba(v, rgba, sizeof(rgba),
                                       &width, &height, &sequence, 1000);
/* code == RM2027_OK 时 rgba 为 width*height*4，行连续 RGBA */

rm_video_receiver_stop(v);
rm_video_receiver_destroy(v);
```

错误码新增 `RM2027_ERR_NO_FRAME (-7)`；`rm_video_receiver_frame_info()` 可在
分配缓冲前查询尺寸。

## Python

```bash
unset LD_LIBRARY_PATH
python3 -m unittest tests.test_sdk_python -v
```

```python
from rm2027_sdk import Client, VideoReceiver

client = Client("127.0.0.1", 3333, client_id="py")
client.on_message(lambda topic, data: print(topic, data))
client.start()
client.send("CommonCommand", {"cmd_type": 1, "param": 10})
client.stop()

video = VideoReceiver(bind="0.0.0.0", port=3334, codec="hevc")
video.start()
frame = video.read_frame(timeout=2.0)  # numpy uint8 (H, W, 4)，RGBA
video.close()
```

库文件默认在 `build/linux-release/librm2027_c.so` 查找，也可用环境变量
`RM2027_C_LIB` 指定。消息接口只依赖 Python 标准库；`read_frame()` 额外需要
numpy，未安装时会抛出带安装提示的 `ImportError`。

## 测试

```bash
unset LD_LIBRARY_PATH
ctest --test-dir build/linux-release --output-on-failure
python3 -m unittest tests.test_sdk_python -v
```

`sdk_unit` 覆盖编码/解码边界、JSON 解析、C ABI 空指针/非法输入/重复 stop；
`sdk_video` 用确定性 HEVC 样本经 UDP 分片送入 `VideoReceiver`，校验 320x180
RGBA 帧与像素；`tests/test_sdk_python.py` 启动 `tools/mock_rm_server.py` 做
真实 MQTT 往返，并通过 numpy 校验 Python 视频拉帧。
