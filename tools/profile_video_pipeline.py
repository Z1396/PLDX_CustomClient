#!/usr/bin/env python3
"""固定 UDP 回放源的视频性能采样入口。

只负责组织已有 sender/app、指标 JSONL 和可选 perf record，不修改协议或渲染逻辑。
典型用法：
  python3 tools/profile_video_pipeline.py --duration 60 --gpu-timestamps --xvfb
  python3 tools/profile_video_pipeline.py --perf --present-mode fifo
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent


def free_port(kind: socket.SocketKind = socket.SOCK_DGRAM) -> int:
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def tcp_port_open(port: int) -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.settimeout(0.2)
        return sock.connect_ex(("127.0.0.1", port)) == 0


def stop_process(proc: subprocess.Popen, timeout: float = 8.0,
                 process_group: bool = False) -> int:
    """结束被测进程；perf 场景可按进程组清理它留下的 RoboGo 子进程。"""
    if not process_group and proc.poll() is not None:
        return proc.returncode
    if process_group:
        # 即使 perf 已退出，组内仍可能留有 RoboGo，因此不能先检查 proc.poll 就返回。
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            return proc.wait()
    else:
        proc.terminate()
    try:
        return proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        if process_group:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        else:
            proc.kill()
        return proc.wait()


def build_app_command(args: argparse.Namespace, port: int, mqtt_server: str,
                      metrics_path: Path) -> list[str]:
    """集中维护真实启动参数，避免脚本与 LaunchOptions 的拼写漂移。"""
    command = [args.app, "--dev", "--capture", "off", "--video_port", str(port),
               "--mqtt_server", mqtt_server,
               "--present-mode", args.present_mode, "--video-ring-size", str(args.ring_size),
               "--metrics-jsonl", "--metrics-path", str(metrics_path)]
    if args.gpu_timestamps:
        command.append("--gpu-timestamps")
    if args.merge_upload_render:
        command.append("--merge-upload-render")
    return command


def wait_for_log(path: Path, tokens: list[str], proc: subprocess.Popen,
                 timeout_s: float = 25.0) -> bool:
    """等待解码器与 MQTT 订阅就绪，防止把启动失败的空转写成性能样本。"""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        text = path.read_text(errors="replace") if path.exists() else ""
        if all(token in text for token in tokens):
            return True
        if proc.poll() is not None:
            return False
        time.sleep(0.2)
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--file", default=str(ROOT / "tests/data/sdk_video_320x180.h265"),
                        help="Annex-B HEVC 回放文件")
    parser.add_argument("--duration", type=int, default=60, help="采样秒数")
    parser.add_argument("--fps", type=int, default=60, help="回放发送帧率")
    parser.add_argument("--port", type=int, default=0, help="UDP 目标端口，0=自动选择")
    parser.add_argument("--present-mode", default="fifo",
                        choices=["fifo", "fifo_relaxed", "mailbox", "immediate"])
    parser.add_argument("--ring-size", type=int, default=4)
    parser.add_argument("--gpu-timestamps", action="store_true")
    parser.add_argument("--merge-upload-render", action="store_true",
                        help="启用实验性的视频拷贝/主渲染合并提交")
    parser.add_argument("--perf", action="store_true", help="同时尝试 perf record -g 主线程/全进程")
    parser.add_argument("--xvfb", action="store_true", help="自动启动 :99 Xvfb，适用于无桌面环境")
    parser.add_argument("--output", default="/tmp/robogo-profile", help="结果目录")
    parser.add_argument("--app", default=str(ROOT / "build/linux-release/RoboGo"))
    parser.add_argument("--relwithdebinfo", action="store_true",
                        help="使用 build/rel-with-debug-info/RoboGo；需先按 CMakePresets 构建")
    args = parser.parse_args()
    if args.relwithdebinfo:
        args.app = str(ROOT / "build/rel-with-debug-info/RoboGo")

    if not Path(args.file).is_file():
        parser.error(f"回放文件不存在: {args.file}")
    if args.duration <= 0:
        parser.error("--duration 必须大于 0")
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    port = args.port or free_port()
    metrics_path = output / "metrics.jsonl"
    env = os.environ.copy()
    env.pop("LD_LIBRARY_PATH", None)
    env.setdefault("DISPLAY", ":99")
    env["ROBOGO_CAPTURE"] = "off"
    # --dev 自动登录需要机器人 ID；主机/端口也必须与本次随机 mock 端口一致。
    env["ROBOGO_DEV_ROBOT_ID"] = "3"
    env["ROBOGO_DEV_MQTT_HOST"] = "127.0.0.1"

    xvfb: subprocess.Popen | None = None
    mock: subprocess.Popen | None = None
    sender: subprocess.Popen | None = None
    proc: subprocess.Popen | None = None
    app_log = None
    sender_log = None
    code = -1
    startup_ok = False
    early_exit = False

    if args.xvfb:
        env["DISPLAY"] = ":99"
        env["XDG_SESSION_TYPE"] = "x11"
        env.pop("WAYLAND_DISPLAY", None)
        xvfb = subprocess.Popen(["Xvfb", ":99", "-screen", "0", "1280x800x24",
                                 "-nolisten", "tcp"], stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        time.sleep(0.5)

    # profiling 不依赖真实裁判系统；启动本地 mock，避免向默认现场地址发起连接。
    mqtt_port = free_port(socket.SOCK_STREAM)
    env["ROBOGO_DEV_MQTT_PORT"] = str(mqtt_port)
    mock_log = open(output / "mock.log", "wb")
    try:
        mock = subprocess.Popen(
            [sys.executable, str(ROOT / "tools/mock_rm_server.py"),
             "--robot-id", "3", "--port", str(mqtt_port)],
            cwd=ROOT, env=env, stdin=subprocess.PIPE,
            stdout=mock_log, stderr=subprocess.STDOUT)
        for _ in range(50):
            if tcp_port_open(mqtt_port):
                break
            if mock.poll() is not None:
                break
            time.sleep(0.1)
        if not tcp_port_open(mqtt_port):
            print("[ERROR] mock MQTT 端口未就绪，详见 mock.log", file=sys.stderr)
            return 1

        mqtt_server = f"tcp://127.0.0.1:{mqtt_port}"
        app_cmd = build_app_command(args, port, mqtt_server, metrics_path)
        perf_path = output / "perf.data"
        perf_requested = args.perf
        perf_used = False
        if args.perf:
            perf = shutil.which("perf")
            if not perf:
                print("[WARN] 未找到 perf，跳过 CPU 采样；应用/GPU 指标仍会生成", file=sys.stderr)
            else:
                paranoid = Path("/proc/sys/kernel/perf_event_paranoid")
                level = paranoid.read_text().strip() if paranoid.exists() else "unknown"
                print(f"[INFO] perf_event_paranoid={level}；若权限不足将明确失败，不影响应用指标")
                app_cmd = [perf, "record", "-g", "-o", str(perf_path), "--"] + app_cmd
                perf_used = True

        print(f"[INFO] UDP port={port} duration={args.duration}s output={output}")
        app_log = open(output / "app.log", "wb")
        sender_log = open(output / "sender.log", "wb")
        proc = subprocess.Popen(app_cmd, cwd=ROOT, env=env, stdout=app_log,
                                stderr=subprocess.STDOUT, start_new_session=True)
        # 回放先覆盖启动阶段；就绪后再计正式采样窗口，最后统一停止 sender。
        sender_cmd = [sys.executable, str(ROOT / "tools/hevc_udp_sender.py"),
                      "--file", args.file, "--host", "127.0.0.1", "--port", str(port),
                      "--fps", str(args.fps), "--duration", str(args.duration + 30), "--loop"]
        sender = subprocess.Popen(sender_cmd, cwd=ROOT, env=env, stdout=sender_log,
                                  stderr=subprocess.STDOUT)
        startup_ok = wait_for_log(
            output / "app.log",
            ["视频解码线程已启动", "MQTT SUBACK 结果", "UDP 视频纹理环已创建"], proc)
        if not startup_ok:
            print("[ERROR] 应用未在 25 秒内完成 MQTT 订阅并收到视频，详见 app.log",
                  file=sys.stderr)
            code = stop_process(proc, process_group=True)
        else:
            try:
                code = proc.wait(timeout=args.duration)
                early_exit = True
                print(f"[WARN] 应用在采样时长内提前退出 code={code}", file=sys.stderr)
            except subprocess.TimeoutExpired:
                # 到采样时长立即结束应用；不把窗口停留时间算进 60 秒回放。
                code = stop_process(proc, process_group=True)
            print(f"[INFO] app exit={code}")
    finally:
        if sender is not None and sender.poll() is None:
            stop_process(sender)
        if proc is not None and proc.poll() is None:
            code = stop_process(proc, process_group=True)
        if mock is not None and mock.poll() is None:
            stop_process(mock)
            if mock.stdin is not None:
                mock.stdin.close()
        mock_log.close()
        if app_log is not None:
            app_log.close()
        if sender_log is not None:
            sender_log.close()
        if xvfb is not None and xvfb.poll() is None:
            stop_process(xvfb)

    perf_path = output / "perf.data"
    summary = {
        "file": args.file,
        "duration_s": args.duration,
        "fps": args.fps,
        "present_mode": args.present_mode,
        "ring_size": args.ring_size,
        "gpu_timestamps": args.gpu_timestamps,
        "merge_upload_render": args.merge_upload_render,
        "startup_ok": startup_ok,
        "early_exit": early_exit,
        "app_exit_code": code,
        "metrics": str(metrics_path),
        "perf_requested": perf_requested,
        "perf_used": perf_used,
        "perf_data": str(perf_path) if perf_path.exists() else None,
        "app_log": str(output / "app.log"),
        "sender_log": str(output / "sender.log"),
        "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    (output / "run.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n",
                                     encoding="utf-8")
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0 if startup_ok and not early_exit else 1


if __name__ == "__main__":
    raise SystemExit(main())
