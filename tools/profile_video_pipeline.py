#!/usr/bin/env python3
"""固定 UDP 回放源的视频性能采样入口。

只负责组织已有 sender/app、指标 JSONL 和可选 perf record，不修改协议或渲染逻辑。
典型用法：
  python3 tools/profile_video_pipeline.py --duration 60 --gpu-timestamps --xvfb
  python3 tools/profile_video_pipeline.py --perf --present-mode fifo
"""
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：命令行解析。
import argparse
# 标准库：JSON 输出。
import json
# 标准库：环境变量与进程信号。
import os
# 标准库：路径操作。
from pathlib import Path
# 标准库：查找 perf。
import shutil
# 标准库：信号常量。
import signal
# 标准库：套接字端口探测。
import socket
# 标准库：启动子进程。
import subprocess
# 标准库：解释器路径与退出码。
import sys
# 标准库：时间控制。
import time

# 仓库根目录（tools 的上级目录）。
ROOT = Path(__file__).resolve().parent.parent


# 让操作系统分配一个当前空闲的回环端口。
def free_port(kind: socket.SocketKind = socket.SOCK_DGRAM) -> int:
    """让操作系统分配一个当前空闲的回环端口。

    Args:
        kind: ``SOCK_DGRAM`` 用于视频 UDP，``SOCK_STREAM`` 用于 mock MQTT。

    Returns:
        绑定后取得的端口号；socket 随即关闭，因此真正使用时仍存在轻微竞争。

    Raises:
        OSError: 创建或绑定临时 socket 失败。
    """
    # 端口 0 表示由内核选择空闲端口；with 保证探测 socket 被关闭。
    with socket.socket(socket.AF_INET, kind) as sock:
        # 绑定回环临时端口获取可用端口。
        sock.bind(("127.0.0.1", 0))
        # 返回内核分配的端口号。
        return sock.getsockname()[1]


# 探测本机 TCP 端口是否已接受连接。
def tcp_port_open(port: int) -> bool:
    """探测本机 TCP 端口是否已接受连接。

    Args:
        port: 待探测的 127.0.0.1 端口。

    Returns:
        连接成功返回 True；连接失败或 0.2 秒超时返回 False。
    """
    # connect_ex 返回错误码而不是抛 ConnectionRefusedError，便于轮询。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        # 设置 0.2 秒连接超时。
        sock.settimeout(0.2)
        # 探测端口是否可连接。
        return sock.connect_ex(("127.0.0.1", port)) == 0


# 先优雅终止，超时后强制杀死进程或进程组。
def stop_process(proc: subprocess.Popen, timeout: float = 8.0,
                 # 进程组模式参数续行。
                 process_group: bool = False) -> int:
    """先优雅终止，超时后强制杀死进程或整个进程组并回收退出码。

    Args:
        proc: 已启动的子进程；进程组模式要求其以新会话作为组长启动。
        timeout: SIGTERM/terminate 后等待退出的秒数。
        process_group: True 时向整个进程组发信号，用于清理 perf 及其 RoboGo 子进程。

    Returns:
        子进程退出码；向已不存在的进程组发信号时返回 ``proc.wait()`` 的结果。

    Raises:
        OSError: 除 ProcessLookupError 外的信号发送错误。
        subprocess.TimeoutExpired: 强制终止后仍无法 wait 时由 ``proc.wait()`` 继续抛出。
    """
    # 非进程组模式下，已退出进程无需重复 terminate。
    if not process_group and proc.poll() is not None:
        # 已退出进程直接返回退出码。
        return proc.returncode
    # 进程组模式：向整组发送 SIGTERM。
    if process_group:
        # 即使 perf 已退出，组内仍可能留有 RoboGo，因此不能先检查 proc.poll 就返回。
        try:
            # 负 pid 表示信号发给 proc.pid 担任组长的整个进程组。
            os.killpg(proc.pid, signal.SIGTERM)
        # 进程组已不存在：回收直接子进程。
        except ProcessLookupError:
            # 进程组已消失，只需回收直接子进程。
            return proc.wait()
    # 非进程组模式：仅终止直接子进程。
    else:
        # 向直接子进程发送 SIGTERM。
        proc.terminate()
    # 等待优雅退出。
    try:
        # 给应用刷新指标、关闭日志和释放 Vulkan 资源的时间。
        return proc.wait(timeout=timeout)
    # 等待超时后强制终止。
    except subprocess.TimeoutExpired:
        # 进程组模式：对整组发送 SIGKILL。
        if process_group:
            # 优雅退出超时：对仍存活的整组发 SIGKILL，避免遗留后台应用。
            try:
                # 强制杀死整个进程组。
                os.killpg(proc.pid, signal.SIGKILL)
            # 进程组已消失则忽略。
            except ProcessLookupError:
                # 忽略端口探测错误。
                pass
        # 非进程组模式：仅杀死直接子进程。
        else:
            # 普通 sender/mock 只杀直接子进程。
            proc.kill()
        # 必须 wait，防止子进程变成僵尸进程。
        return proc.wait()


# 组装 RoboGo 主程序的命令行参数数组。
def build_app_command(args: argparse.Namespace, port: int, mqtt_server: str,
                      # 函数参数续行。
                      metrics_path: Path) -> list[str]:
    """组装 RoboGo 主程序的真实命令行。

    Args:
        args: 已解析的命令行参数，使用 app、呈现模式、环形队列和实验开关。
        port: 本次回放使用的 UDP 目标端口。
        mqtt_server: 本地 mock broker 的 ``tcp://host:port`` 地址。
        metrics_path: JSONL 性能指标输出路径。

    Returns:
        可直接交给 ``subprocess.Popen`` 的参数数组；不在此启动进程。
    """
    # 固定 dev/关闭 capture 等参数，保证不同轮次的采样口径一致。
    command = [args.app, "--dev", "--capture", "off", "--video_port", str(port),
               # 应用参数：MQTT 服务器地址。
               "--mqtt_server", mqtt_server,
               # 参数：呈现模式与视频环容量。
               "--present-mode", args.present_mode, "--video-ring-size", str(args.ring_size),
               # 参数：启用指标 JSONL 与输出路径。
               "--metrics-jsonl", "--metrics-path", str(metrics_path)]
    # 可选参数只有显式开启时才加入，保持默认命令行不变。
    if args.gpu_timestamps:
        # 启用 GPU 时间戳选项。
        command.append("--gpu-timestamps")
    # 可选：启用上传与渲染合并提交。
    if args.merge_upload_render:
        # 启用合并上传渲染选项。
        command.append("--merge-upload-render")
    # 返回组装完成的命令行。
    return command


# 轮询应用日志直到所有就绪标记出现或进程提前退出。
def wait_for_log(path: Path, tokens: list[str], proc: subprocess.Popen,
                 # 函数参数续行。
                 timeout_s: float = 25.0) -> bool:
    """轮询应用日志，直到所有就绪标记出现或进程提前退出。

    Args:
        path: app.log 路径；文件尚未创建时按空内容处理。
        tokens: 必须全部出现的日志子串，用于确认解码、MQTT 和视频纹理就绪。
        proc: 被测应用进程，用于检测提前退出。
        timeout_s: 最长等待秒数。

    Returns:
        所有 token 均出现返回 True；超时或进程先退出返回 False。

    Raises:
        OSError: 日志文件存在但读取失败时向上抛出。
    """
    # monotonic 不受系统时钟回拨影响，适合计算等待截止时间。
    deadline = time.monotonic() + timeout_s
    # 在截止时间前轮询日志。
    while time.monotonic() < deadline:
        # 每轮重新读取追加后的日志；errors="replace" 容忍半条 UTF-8 输出。
        text = path.read_text(errors="replace") if path.exists() else ""
        # 所有标记均已出现即就绪。
        if all(token in text for token in tokens):
            # 返回 True 表示应用就绪。
            return True
        # 进程退出后不可能再打印就绪日志，立即失败并保留 app.log 供排查。
        if proc.poll() is not None:
            # 进程提前退出返回 False。
            return False
        # 等待 0.2 秒后重试。
        time.sleep(0.2)
    # 超时仍未就绪返回 False。
    return False


# 编排采样流程的入口。
def main() -> int:
    """编排 Xvfb、mock MQTT、视频 sender、RoboGo 和可选 perf 的采样过程。

    Returns:
        0 表示启动成功且应用在采样窗口内持续运行；1 表示参数/文件预检后
        启动失败、就绪超时或应用提前退出。perf 缺失只告警，不改变返回语义。

    Note:
        所有已启动的 sender、应用进程组、mock、日志句柄和 Xvfb 都在 finally
        中清理；结果写入 output/run.json，指标与 perf.data 保留在输出目录。
        本函数不负责汇总 JSONL，需另行运行 summarize_metrics.py。
    """
    # 创建参数解析器。
    parser = argparse.ArgumentParser(description=__doc__)
    # 参数：默认回放文件路径。
    parser.add_argument("--file", default=str(ROOT / "tests/data/sdk_video_320x180.h265"),
                        # 参数续行：回放文件说明。
                        help="Annex-B HEVC 回放文件")
    # 参数：采样时长（秒）。
    parser.add_argument("--duration", type=int, default=60, help="采样秒数")
    # 参数：回放帧率。
    parser.add_argument("--fps", type=int, default=60, help="回放发送帧率")
    # 参数：UDP 端口（0 自动选择）。
    parser.add_argument("--port", type=int, default=0, help="UDP 目标端口，0=自动选择")
    # 参数：呈现模式。
    parser.add_argument("--present-mode", default="fifo",
                        # 参数续行：合法呈现模式集合。
                        choices=["fifo", "fifo_relaxed", "mailbox", "immediate"])
    # 参数：视频环容量。
    parser.add_argument("--ring-size", type=int, default=4)
    # 参数：启用 GPU 时间戳。
    parser.add_argument("--gpu-timestamps", action="store_true")
    # 参数：合并上传与渲染提交。
    parser.add_argument("--merge-upload-render", action="store_true",
                        # 参数续行：合并选项说明。
                        help="启用实验性的视频拷贝/主渲染合并提交")
    # 参数：启用 perf 采样。
    parser.add_argument("--perf", action="store_true", help="同时尝试 perf record -g 主线程/全进程")
    # 参数：启用 Xvfb 虚拟显示。
    parser.add_argument("--xvfb", action="store_true", help="自动启动 :99 Xvfb，适用于无桌面环境")
    # 参数：输出目录。
    parser.add_argument("--output", default="/tmp/robogo-profile", help="结果目录")
    # 参数：应用可执行文件路径。
    parser.add_argument("--app", default=str(ROOT / "build/linux-release/RoboGo"))
    # 参数：使用带调试信息构建。
    parser.add_argument("--relwithdebinfo", action="store_true",
                        # 参数续行：RelWithDebInfo 构建说明。
                        help="使用 build/rel-with-debug-info/RoboGo；需先按 CMakePresets 构建")
    # 解析命令行参数。
    args = parser.parse_args()
    # 使用 rel-with-debug-info 构建产物。
    if args.relwithdebinfo:
        # 切换为 RelWithDebInfo 可执行文件路径。
        args.app = str(ROOT / "build/rel-with-debug-info/RoboGo")

    # 预检回放文件存在。
    if not Path(args.file).is_file():
        # 校验回放文件存在。
        parser.error(f"回放文件不存在: {args.file}")
    # 预检采样时长大于 0。
    if args.duration <= 0:
        # 校验采样时长大于 0。
        parser.error("--duration 必须大于 0")
    # 输出目录。
    output = Path(args.output)
    # 创建输出目录。
    output.mkdir(parents=True, exist_ok=True)
    # 未指定端口时自动分配 UDP 端口。
    port = args.port or free_port()
    # 指标输出文件路径。
    metrics_path = output / "metrics.jsonl"
    # 复制环境变量供子进程使用。
    env = os.environ.copy()
    # 移除 LD_LIBRARY_PATH 避免干扰。
    env.pop("LD_LIBRARY_PATH", None)
    # 默认 DISPLAY 为虚拟显示 :99。
    env.setdefault("DISPLAY", ":99")
    # 关闭抓包。
    env["ROBOGO_CAPTURE"] = "off"
    # --dev 自动登录需要机器人 ID；主机/端口也必须与本次随机 mock 端口一致。
    env["ROBOGO_DEV_ROBOT_ID"] = "3"
    # 设置模拟 MQTT 主机为回环地址。
    env["ROBOGO_DEV_MQTT_HOST"] = "127.0.0.1"

    # Xvfb 子进程句柄（按需启动）。
    xvfb: subprocess.Popen | None = None
    # mock MQTT 子进程句柄。
    mock: subprocess.Popen | None = None
    # 视频 sender 子进程句柄。
    sender: subprocess.Popen | None = None
    # 被测应用子进程句柄。
    proc: subprocess.Popen | None = None
    # 应用日志文件句柄。
    app_log = None
    # sender 日志文件句柄。
    sender_log = None
    # 应用退出码初值。
    code = -1
    # 是否成功等到就绪标记。
    startup_ok = False
    # 应用是否在采样窗口内提前退出。
    early_exit = False

    # 按需启动 Xvfb 虚拟显示。
    if args.xvfb:
        # 设置虚拟显示 DISPLAY。
        env["DISPLAY"] = ":99"
        # 设置会话类型为 X11。
        env["XDG_SESSION_TYPE"] = "x11"
        # 清除 Wayland 显示变量。
        env.pop("WAYLAND_DISPLAY", None)
        # 启动 Xvfb 虚拟显示服务器。
        xvfb = subprocess.Popen(["Xvfb", ":99", "-screen", "0", "1280x800x24",
                                 # Xvfb 参数续行：屏幕尺寸与禁用 TCP。
                                 "-nolisten", "tcp"], stdout=subprocess.DEVNULL,
                                # 丢弃 Xvfb 输出。
                                stderr=subprocess.DEVNULL)
        # 等待虚拟显示启动。
        time.sleep(0.5)

    # profiling 不依赖真实裁判系统；启动本地 mock，避免向默认现场地址发起连接。
    mqtt_port = free_port(socket.SOCK_STREAM)
    # 设置模拟 MQTT 端口环境变量。
    env["ROBOGO_DEV_MQTT_PORT"] = str(mqtt_port)
    # 打开 mock 服务器日志文件。
    mock_log = open(output / "mock.log", "wb")
    # 启动 mock MQTT 并等待端口就绪。
    try:
        # 启动本地 mock 裁判系统。
        mock = subprocess.Popen(
            # 启动 mock 服务器子进程。
            [sys.executable, str(ROOT / "tools/mock_rm_server.py"),
             # mock 参数续行：机器人编号与端口。
             "--robot-id", "3", "--port", str(mqtt_port)],
            # 丢弃 stdin、输出重定向到 mock.log。
            cwd=ROOT, env=env, stdin=subprocess.PIPE,
            # 合并 stderr 到 mock.log。
            stdout=mock_log, stderr=subprocess.STDOUT)
        # 最多轮询 5 秒等待端口可连接。
        for _ in range(50):
            # 端口可连接即就绪。
            if tcp_port_open(mqtt_port):
                # 跳出等待循环。
                break
            # mock 提前退出则结束等待。
            if mock.poll() is not None:
                # 跳出等待循环。
                break
            # 等待 0.1 秒后重试。
            time.sleep(0.1)
        # 端口仍未就绪则报错。
        if not tcp_port_open(mqtt_port):
            # mock 端口未就绪时输出错误。
            print("[ERROR] mock MQTT 端口未就绪，详见 mock.log", file=sys.stderr)
            # 端口未就绪返回 1。
            return 1

        mqtt_server = f"tcp://127.0.0.1:{mqtt_port}"
        # 组装应用与 sender 命令行。
        app_cmd = build_app_command(args, port, mqtt_server, metrics_path)
        # perf 数据文件路径。
        perf_path = output / "perf.data"
        # 是否请求 perf 采样。
        perf_requested = args.perf
        # 是否实际使用 perf。
        perf_used = False
        # 尝试定位并包装 perf record。
        if args.perf:
            # 查找 perf 工具。
            perf = shutil.which("perf")
            # 未找到 perf 时告警并跳过。
            if not perf:
                # 缺少 perf 时警告并跳过采样。
                print("[WARN] 未找到 perf，跳过 CPU 采样；应用/GPU 指标仍会生成", file=sys.stderr)
            # 检查 perf_event_paranoid 权限级别。
            else:
                # 读取 perf_event_paranoid 值。
                paranoid = Path("/proc/sys/kernel/perf_event_paranoid")
                # 读取权限等级文本。
                level = paranoid.read_text().strip() if paranoid.exists() else "unknown"
                # 打印权限等级提示。
                print(f"[INFO] perf_event_paranoid={level}；若权限不足将明确失败，不影响应用指标")
                # 将 perf record 包装到应用命令前。
                app_cmd = [perf, "record", "-g", "-o", str(perf_path), "--"] + app_cmd
                # 标记已实际启用 perf。
                perf_used = True

        # 打印运行参数摘要。
        print(f"[INFO] UDP port={port} duration={args.duration}s output={output}")
        # 打开应用日志文件。
        app_log = open(output / "app.log", "wb")
        # 打开发送端日志文件。
        sender_log = open(output / "sender.log", "wb")
        # 启动被测应用（独立会话便于清理进程组）。
        proc = subprocess.Popen(app_cmd, cwd=ROOT, env=env, stdout=app_log,
                                # 应用子进程参数续行：合并错误输出并新建会话。
                                stderr=subprocess.STDOUT, start_new_session=True)
        # 回放先覆盖启动阶段；就绪后再计正式采样窗口，最后统一停止 sender。
        sender_cmd = [sys.executable, str(ROOT / "tools/hevc_udp_sender.py"),
                      # 视频发送端参数续行：回放文件与目标地址。
                      "--file", args.file, "--host", "127.0.0.1", "--port", str(port),
                      # 发送端参数续行：帧率、时长与循环。
                      "--fps", str(args.fps), "--duration", str(args.duration + 30), "--loop"]
        # 启动回放 sender。
        sender = subprocess.Popen(sender_cmd, cwd=ROOT, env=env, stdout=sender_log,
                                  # 发送端子进程参数续行：合并标准错误。
                                  stderr=subprocess.STDOUT)
        # 等待应用日志出现三项就绪标记。
        startup_ok = wait_for_log(
            # 等待日志出现指定就绪标记。
            output / "app.log",
            # 就绪标记列表续行。
            ["视频解码线程已启动", "MQTT SUBACK 结果", "UDP 视频纹理环已创建"], proc)
        # 就绪超时则报错并停止应用。
        if not startup_ok:
            # 等待超时时输出错误。
            print("[ERROR] 应用未在 25 秒内完成 MQTT 订阅并收到视频，详见 app.log",
                  # 输出就绪超时错误。
                  file=sys.stderr)
            # 停止应用进程组并回收退出码。
            code = stop_process(proc, process_group=True)
        # 应用运行状态分支开始。
        else:
            # 等待应用在采样窗口内运行。
            try:
                # 等待应用自然退出（通常超时）。
                code = proc.wait(timeout=args.duration)
                # 提前退出标记。
                early_exit = True
                # 应用提前退出时输出警告。
                print(f"[WARN] 应用在采样时长内提前退出 code={code}", file=sys.stderr)
            # 到达采样时长：停止应用进程组。
            except subprocess.TimeoutExpired:
                # 到采样时长立即结束应用；不把窗口停留时间算进 60 秒回放。
                code = stop_process(proc, process_group=True)
            # 打印应用退出码。
            print(f"[INFO] app exit={code}")
    # 清理全部子进程与日志句柄。
    finally:
        # 停止仍在运行的 sender。
        if sender is not None and sender.poll() is None:
            # 回收 sender。
            stop_process(sender)
        # 停止仍在运行的应用进程组。
        if proc is not None and proc.poll() is None:
            # 回收应用退出码。
            code = stop_process(proc, process_group=True)
        # 停止 mock MQTT。
        if mock is not None and mock.poll() is None:
            # 回收 mock。
            stop_process(mock)
            # 关闭 mock 标准输入。
            if mock.stdin is not None:
                # 关闭管道。
                mock.stdin.close()
        # 关闭 mock 日志。
        mock_log.close()
        # 关闭应用日志。
        if app_log is not None:
            # 完成关闭。
            app_log.close()
        # 关闭 sender 日志。
        if sender_log is not None:
            # 完成关闭。
            sender_log.close()
        # 停止 Xvfb。
        if xvfb is not None and xvfb.poll() is None:
            # 回收 Xvfb。
            stop_process(xvfb)

    # perf 数据文件路径。
    perf_path = output / "perf.data"
    # 组装运行摘要。
    summary = {
        # 输入与参数摘要。
        "file": args.file,
        # 采样时长。
        "duration_s": args.duration,
        # 回放帧率。
        "fps": args.fps,
        # 呈现模式。
        "present_mode": args.present_mode,
        # 纹理环容量。
        "ring_size": args.ring_size,
        # 是否启用 GPU 时间戳。
        "gpu_timestamps": args.gpu_timestamps,
        # 是否合并上传与渲染。
        "merge_upload_render": args.merge_upload_render,
        # 是否成功启动。
        "startup_ok": startup_ok,
        # 是否提前退出。
        "early_exit": early_exit,
        # 应用退出码。
        "app_exit_code": code,
        # 指标输出路径。
        "metrics": str(metrics_path),
        # 是否请求 perf。
        "perf_requested": perf_requested,
        # 是否实际使用 perf。
        "perf_used": perf_used,
        # perf.data 路径（存在时）。
        "perf_data": str(perf_path) if perf_path.exists() else None,
        # 应用日志路径。
        "app_log": str(output / "app.log"),
        # sender 日志路径。
        "sender_log": str(output / "sender.log"),
        # 采样时间戳。
        "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"),
    # 摘要字典结束。
    }
    # 写入运行摘要 JSON 文件。
    (output / "run.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n",
                                     # 续行：指定 UTF-8 编码。
                                     encoding="utf-8")
    # 输出 JSON 摘要。
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    # 启动成功且未提前退出返回 0。
    return 0 if startup_ok and not early_exit else 1


# 直接运行脚本入口。
if __name__ == "__main__":
    # 以返回码结束进程。
    raise SystemExit(main())
