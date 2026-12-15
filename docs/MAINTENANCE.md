# RoboGo 维护手册

## 1. 代码结构

| 路径 | 职责 |
|---|---|
| `proto/messages.proto` | 32 条官方消息定义（LITE_RUNTIME） |
| `gen/messages.pb.*` | protoc 生成代码，已入库 |
| `src/protocol/message_metadata.*` | 消息元数据（方向/频率/字段摘要/集成状态） |
| `src/protocol/outgoing_validator.*` | 上行发送前协议约束 |
| `src/protocol/radar_wire.*` | 雷达 nested/flat 线上格式 |
| `src/mqtt/mqtt_router.*` | topic → handler 分发表（唯一订阅来源） |
| `src/mqtt/event_dedup.*` | QoS1 触发式事件去重 |
| `src/io/mqtt_client.*` | 连接/订阅/重连/SUBACK 解析 |
| `src/io/reconnect_backoff.hpp` | 指数退避纯函数 |
| `src/video/*` | 分片重组、HEVC/H264 解码、统计 |
| `src/panel/protocol_panel.*` | F3 协议调试页（含时效/指令审计） |
| `src/panel/start_panel_login.cpp` | 登录/队伍选择/MQTT 地址/自动登录 |
| `src/panel/start_panel_assembly.cpp` | 重装赛前装配面板 + F1 装配浮层 |
| `src/panel/commander_panel_map.cpp` | 指挥台战术地图（底图/雷达点/建筑/点击标记） |
| `src/panel/commander_panel_tabs.cpp` | 指挥台哨兵/飞镖/空中页签 |
| `src/panel/commander_panel_layout.*` | 指挥台三栏布局、共享绘制原语与建筑数据投影 |
| `src/panel/commander_panel_left.cpp` | 指挥台左栏（我方阵容/建筑/资源/图传预览） |
| `src/panel/commander_panel_center.cpp` | 指挥台中栏（KPI/事件流/关键机制） |
| `src/panel/commander_panel_right.cpp` | 指挥台右栏（敌方阵容/建筑/指令/链路） |
| `src/panel/commander_panel_controls.*` | 指挥台共享控件（按钮/徽标/页签主题/色板原语） |
| `src/panel/commander_panel_internal.hpp` | 指挥台内部共享声明（地图/页签/栏区块/单位血量） |
| `src/app/string_utils.hpp` | 通用字符串裁剪等纯工具 |
| `src/state/match_snapshot.hpp` | 比赛快照：协议消息、机器人血量、时效表（`State` 的只读主体） |
| `src/state/session_state.hpp` | 终端本地会话/操作意图（自瞄、小陀螺） |
| `src/state/ui_state.hpp` | 纯界面状态（日志、Toast、序号） |
| `src/state/timed_state.*` | 下行 topic 来源/更新时刻/时效判定 |
| `src/io/command_actions.*` | UI 动作门面：面板不直接依赖 command_sender |
| `src/io/command_service.*` | 指令预检/限频/幂等/回执/审计 |
| `sdk/` | 独立消息 SDK、C ABI、Python 封装 |
| `tools/` | mock、弱网代理、HEVC 发送、协议检查 |
| `tests/run_all.py` | 一键验证入口 |

头文件扩展名约定：项目手写头统一使用 `.hpp`；仅保留三类 `.h` 例外——`gen/messages.pb.h`（protoc 生成）、`sdk/include/rm2027_sdk/rm2027_c.h`（C ABI）、`3rdparty/imgui/include/my_imgui_config.h`（第三方配置）。新增手写头请直接用 `.hpp`，不要混用 `.h`。

## 2. 新增或修改一条协议消息

1. 在 `proto/messages.proto` 修改字段；字段号不得复用，删除字段用 `reserved`。
2. 用与运行库一致的 protoc（当前 35.0.0，lite）重新生成：

   ```sh
   protoc --proto_path=proto --cpp_out=gen proto/messages.proto
   # 确认 gen/messages.pb.h 顶部版本为 7035000，且 gen/ 已更新
   ```

3. 在 `src/protocol/message_metadata.cpp` 增加/修改元数据（方向、频率、触发式、字段摘要、集成状态）。
4. 下行消息：
   - 在 `src/mqtt/mqtt_router.cpp` 按字典序插入，并同步 `std::array<TopicEntry, N>` 的 N；
   - 在 `handlers_*.cpp` 实现 handler，解析失败保留旧快照；
   - 若为触发式事件，考虑接入 `EventDeduplicator`。
5. 上行消息：
   - 在 `src/io/command_sender.hpp` 增加唯一构造/发送函数；
   - 若官方有长度/数量约束，在 `src/protocol/outgoing_validator.cpp` 增加规则并补边界测试。
6. 更新 `tests/test_main.cpp` 的元数据/校验断言，并运行：

   ```sh
   python3 tools/check_protocol.py
   python3 tests/run_all.py --skip-build
   ```

`check_protocol.py` 会拦住：proto 与元数据数量不一致、订阅表与元数据不一致、生成代码落后于 proto、频率自相矛盾。

## 3. 更新 HEVC 固定参数集

适用场景：接收端晚启动、重连后长时间「等待关键帧」，日志出现 `PPS id out of range`。

1. 在流正常启动时抓取含 VPS(32)/SPS(33)/PPS(34) 的 Annex-B 片段；
2. 确认只包含三类参数集 NAL，保存为 `resources/hevc_param_sets_2026.h265`（或任意文件）；
3. 嵌入资源在 `CMakeLists.txt` 的 `add_embedded_resource` 注册；临时使用可直接：

   ```sh
   ./build/linux-release/RoboGo --hevc-param-sets /path/to/param_sets.h265
   ```

4. 分辨率或编码器变化后旧参数集可能不匹配，启动日志会提示；必须重新抓取。

## 4. 替换/重建 FFmpeg

1. 将新头文件放入 `3rdparty/ffmpeg/include`，静态库放入 `3rdparty/ffmpeg/lib/linux_x86_64/`；
2. 若需要 `librm2027_c.so`，静态库必须以 `--enable-pic`/`-fPIC` 构建；
3. 重新配置构建；用以下命令确认能力：

   ```sh
   nm -g 3rdparty/ffmpeg/lib/linux_x86_64/libavcodec.a \
     | grep -oE "ff_(hevc|h264|mjpeg)_(decoder|encoder)|ff_(hevc|h264)_cuvid_decoder|ff_libx265_encoder" \
     | sort -u
   ```

当前随附库（FFmpeg 8.1，2026-12-05 重建）：

- 解码：`hevc`、`h264`、`mjpeg`、`hevc_cuvid`、`h264_cuvid`
- 编码：`libx265`
- 配置：`--enable-pic --enable-gpl --enable-libx265 --enable-cuvid`，其余组件沿用裁剪构建
- 依赖：编译期 `libx265-dev`、`libnuma-dev`、`ffnvcodec` 头文件；运行期 `libx265.so.199`
- 许可证：libx265 为 GPL，FFmpeg 构建为 GPL v2+；替换前确认分发合规

完整重建示例（目录可自选）：

```sh
unset LD_LIBRARY_PATH
./configure --prefix=/tmp/ffmpeg-install --pkg-config-flags=--static \
  --arch=x86_64 --enable-pic --enable-gpl --enable-libx265 --enable-cuvid \
  --disable-programs --disable-doc --disable-everything \
  --enable-decoder=h264,h264_cuvid,hevc,hevc_cuvid,mjpeg \
  --enable-parser=h264,hevc,mjpeg --enable-encoder=libx265 \
  --disable-network --disable-sdl2 --disable-d3d11va --disable-bzlib \
  --disable-iconv --disable-lzma --disable-zlib --disable-mediafoundation \
  --disable-schannel --disable-debug --disable-runtime-cpudetect \
  --disable-alsa --disable-xlib --disable-libxcb --disable-sndio \
  --disable-vulkan --disable-vaapi --disable-vdpau --disable-v4l2_m2m \
  --disable-libdrm --disable-nvenc --disable-nvdec --disable-avdevice \
  --disable-avformat --disable-swresample --disable-avfilter \
  --extra-cflags="-I/tmp/ffnvcodec/include" --extra-ldflags="-L/tmp/ffnvcodec/lib"
make -j"$(nproc)" && make install
```

## 5. 配置与持久化

- 配置文件：`config.toml`（TOML 子集：分节 + `key = "value"`）。查找顺序：运行目录 `./config.toml` 优先，其次 `RoboGo` 可执行文件同目录；启动日志会打印实际生效路径
- 键：`[mqtt] server = "host:port"`、`[radar] wire_format = "nested"|"flat"`
- 写入是「读旧文件 + 更新已知项 + 原子替换」，写回"当前生效的那份"配置；旧版 `~/.config/robogo/config.ini` 仅在 `config.toml` 不存在时一次性兼容读取。

## 6. 排障

| 现象 | 优先检查 |
|---|---|
| 一直「等待登录」 | 是否调用 `set_client_id`；`ROBOGO_DEV_ROBOT_ID` 是否设置 |
| `Connection refused` | mock/裁判系统是否监听；`--mqtt_server` 端口；`ROBOGO_DEV_MQTT_PORT` |
| SUBACK 有 failed | F3 页看具体 topic；mock/真实 broker 是否支持该 topic |
| `granted_qos1=0` | broker 降级；确认是否需要 `--mqtt-qos0` 或检查官方配置 |
| 图传黑屏 | F12 看收包/重组/解码/等待关键帧；抓包档位；参数集；端口 |
| 反复重连 | F3 看重连原因与退避；日志中 `reason=` |
| 界面无关闭按钮 | Wayland 客户端装饰；改用 X11 或 `Ctrl+C` |
| `libunwind bad fde` | libc++ 与静态 FFmpeg 的展开信息，可忽略 |

日志：`logs/<会话>/robogo.log`、`messages.proto`；抓包：`network_capture.bin`（`--capture` 开启时）。

## 7. 回滚

- 代码未提交时：`git diff` 查看改动，按文件 `git checkout -- <file>` 回滚；新增文件直接删除。
- 已提交时：`git revert <commit>`。
- 构建产物：删除 `build/linux-release` 后重新 `python3 build.py --release --no-run`。
- 配置异常：删除可执行文件同目录的 `config.toml`（会回退默认 `192.168.12.1:3333` 与 nested）。

## 8. 扩展测试

| 目标 | 命令 |
|---|---|
| 单元/集成全量 | `python3 tests/run_all.py --with-app --xvfb` |
| 只跑 C++ | `ctest --test-dir build/linux-release --output-on-failure` |
| 只跑 Python | `python3 -m unittest discover -s tests -p "test_*.py" -v` |
| 协议一致性 | `python3 tools/check_protocol.py` |
| 场景回放 | `python3 tools/mock_rm_server.py --scenario examples/scenarios/hud_demo.json` |
| 抓包回放 | `python3 tools/mock_rm_server.py --replay logs/<会话>/network_capture.bin`（只回放 MQTT 下行） |
| 控制看门狗 | 比赛中断链/发布失败 300ms 触发；查 `keyboard_mouse_state_manager.cpp` 的 `kControlWatchdogTimeoutNs` 与日志“控制看门狗触发/已恢复” |
| 盲操覆盖层 | `main_window.cpp` 的 `ShowBlindOverlay`；不要加 `NoBringToFrontOnFocus`（会被 ImGui 压到最底层） |
| 弱网 | `python3 tools/udp_weaknet_proxy.py --help` |
| 发送码流 | `python3 tools/hevc_udp_sender.py --file demo.h265` |
