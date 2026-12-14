#!/usr/bin/env python3
"""RoboGo 一键验证入口。

按顺序执行可在本机自动验证的项目，输出逐项结果和 JSON 汇总：
  1. 协议一致性（proto / 元数据 / 订阅表 / 生成代码）
  2. 构建（可跳过）
  3. CTest（单元测试）
  4. mock 协议自检（--selftest）
  5. Python 工具测试（场景校验 / 弱网代理 / broker 审计）
  6. 启动冒烟（可选：需要 DISPLAY 或 --xvfb，验证 MQTT QoS1 订阅与 SUBACK）

退出码：0 = 所有已执行项通过；1 = 有失败。
被跳过项会显示原因，且不计入“分母”，报告中单列。

用法：
    python3 tests/run_all.py
    python3 tests/run_all.py --skip-build --with-app --xvfb
    python3 tests/run_all.py --json /tmp/result.json
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "linux-release"
RESULTS_DIR = ROOT / "tests" / "results"


@dataclass
class StepResult:
    name: str
    # passed / failed / skipped
    status: str
    duration_s: float
    detail: str = ""
    log: str = ""


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_until(predicate, timeout_s: float, interval_s: float = 0.05) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(interval_s)
    return False


def port_open(port: int, host: str = "127.0.0.1") -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.settimeout(0.2)
        return sock.connect_ex((host, port)) == 0


def run_step(name: str, cmd: list[str], log_path: Path, env: dict | None = None,
             timeout_s: float = 900.0) -> StepResult:
    started = time.monotonic()
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("w", encoding="utf-8", errors="replace") as log:
        try:
            proc = subprocess.run(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=timeout_s, env=env)
            code = proc.returncode
        except subprocess.TimeoutExpired:
            code = 124
        except FileNotFoundError as exc:
            return StepResult(name, "skipped", time.monotonic() - started,
                              detail=f"命令不存在: {exc}", log=str(log_path))
    elapsed = time.monotonic() - started
    return StepResult(name, "passed" if code == 0 else "failed", elapsed,
                      detail=f"exit={code}", log=str(log_path))


def step_protocol() -> StepResult:
    return run_step("协议一致性", [sys.executable, "tools/check_protocol.py"],
                    RESULTS_DIR / "protocol_check.log", timeout_s=60)


def step_build() -> StepResult:
    cmake = shutil.which("cmake")
    if not cmake:
        return StepResult("构建", "skipped", 0.0, "未找到 cmake")
    return run_step("构建", ["cmake", "--build", "--preset", "linux-release", "-j", "8"],
                    RESULTS_DIR / "build.log", timeout_s=1800)


def step_ctest() -> StepResult:
    if not BUILD_DIR.exists():
        return StepResult("CTest", "skipped", 0.0, "构建目录不存在")
    return run_step("CTest", ["ctest", "--test-dir", str(BUILD_DIR), "--output-on-failure"],
                    RESULTS_DIR / "ctest.log", timeout_s=600)


def step_mock_selftest() -> StepResult:
    return run_step("mock 协议自检", [sys.executable, "tools/mock_rm_server.py", "--selftest"],
                    RESULTS_DIR / "mock_selftest.log", timeout_s=180)


def step_python_tools() -> StepResult:
    return run_step("Python 工具测试",
                    [sys.executable, "-m", "unittest", "discover", "-s", "tests",
                     "-p", "test_*.py", "-v"],
                    RESULTS_DIR / "python_tools.log", timeout_s=300)


def capture_ui_screenshot(env: dict, out_path: Path, timeout_s: float = 8.0) -> tuple[str, str]:
    """截图并校验窗口已渲染内容。

    返回 (status, detail)，status 为 passed / failed / skipped。
    缺少 xdotool、scrot 或 Pillow 时返回 skipped，不影响启动冒烟结论。
    """
    xdotool = shutil.which("xdotool")
    scrot = shutil.which("scrot")
    if not xdotool or not scrot:
        return "skipped", "缺少 xdotool 或 scrot，未执行 UI 截图校验"
    try:
        # 延迟导入，缺 Pillow 时按跳过处理
        from PIL import Image, ImageStat
    except ImportError:
        return "skipped", "缺少 Pillow，未执行 UI 截图校验"

    try:
        found = subprocess.run([xdotool, "search", "--onlyvisible", "--name", "RoboGo"],
                               env=env, capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return "skipped", f"xdotool 执行失败: {exc}"
    if not [line for line in found.stdout.splitlines() if line.strip()]:
        return "failed", "未找到 RoboGo 窗口"

    out_path.parent.mkdir(parents=True, exist_ok=True)
    deadline = time.monotonic() + timeout_s
    last_detail = "截图未完成"
    while time.monotonic() < deadline:
        try:
            shot = subprocess.run([scrot, "--overwrite", "--silent", str(out_path)],
                                  env=env, capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as exc:
            return "skipped", f"scrot 执行失败: {exc}"
        if shot.returncode != 0:
            return "skipped", f"scrot 退出码 {shot.returncode}: {shot.stderr.strip()}"
        if not out_path.exists():
            last_detail = "截图文件未生成"
            time.sleep(0.5)
            continue

        with Image.open(out_path) as image:
            rgb = image.convert("RGB")
            gray = rgb.convert("L")
            mean = ImageStat.Stat(gray).mean[0]
            _, peak = gray.getextrema()
            colors = rgb.resize((160, 100)).getcolors(maxcolors=1_000_000)
        color_count = len(colors) if colors else 0
        # 判定标准：画面平均亮度非全黑、存在高亮像素、调色板不是纯色块。
        if mean >= 3.0 and peak >= 80 and color_count >= 16:
            return "passed", f"UI 截图通过 mean={mean:.1f} peak={peak} colors={color_count}"
        last_detail = f"画面疑似未渲染（mean={mean:.1f} peak={peak} colors={color_count}）"
        time.sleep(0.5)
    return "failed", last_detail


def step_app_smoke(use_xvfb: bool) -> StepResult:
    binary = BUILD_DIR / "RoboGo"
    if not binary.exists():
        return StepResult("启动冒烟", "skipped", 0.0, "RoboGo 可执行文件不存在")

    env = os.environ.copy()
    env["ROBOGO_DEV_ROBOT_ID"] = "3"
    env["ROBOGO_CAPTURE"] = "off"
    xvfb = None
    display = env.get("DISPLAY", "")
    if use_xvfb:
        xvfb_bin = shutil.which("Xvfb")
        if not xvfb_bin:
            return StepResult("启动冒烟", "skipped", 0.0, "未找到 Xvfb")
        display = ":97"
        xvfb = subprocess.Popen([xvfb_bin, display, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.5)
        env["DISPLAY"] = display
        env["XDG_SESSION_TYPE"] = "x11"
        env.pop("WAYLAND_DISPLAY", None)
    elif not display:
        return StepResult("启动冒烟", "skipped", 0.0, "无 DISPLAY，未指定 --xvfb")

    mock_port = free_port()
    mock_log = RESULTS_DIR / "smoke_mock.log"
    app_log = RESULTS_DIR / "smoke_app.log"
    mock_proc = None
    app_proc = None
    started = time.monotonic()
    try:
        RESULTS_DIR.mkdir(parents=True, exist_ok=True)
        with (ROOT / "tools" / "mock_rm_server.py").open("rb") as src, mock_log.open("wb") as dst:
            # mock 依赖 stdin 交互；用管道保持存活即可。
            mock_proc = subprocess.Popen([sys.executable, "tools/mock_rm_server.py",
                                          "--robot-id", "3", "--port", str(mock_port)],
                                         cwd=ROOT, stdin=subprocess.PIPE, stdout=dst,
                                         stderr=subprocess.STDOUT)
            # 仅用于确保文件存在
            _ = src
        if not wait_until(lambda: port_open(mock_port), 10.0):
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              "mock broker 未在 10s 内监听", str(mock_log))

        with app_log.open("wb") as out:
            env["ROBOGO_DEV_MQTT_HOST"] = "127.0.0.1"
            env["ROBOGO_DEV_MQTT_PORT"] = str(mock_port)
            app_proc = subprocess.Popen(
                [str(binary), "--dev", "--video-test", "--capture", "off",
                 "--mqtt_server", f"tcp://127.0.0.1:{mock_port}"],
                cwd=ROOT, stdout=out, stderr=subprocess.STDOUT, env=env)

        def subscribed() -> bool:
            if not app_log.exists():
                return False
            text = app_log.read_text(encoding="utf-8", errors="replace")
            return "MQTT SUBACK 结果" in text

        if not wait_until(subscribed, 20.0, interval_s=0.1):
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              "20s 内未看到 SUBACK", str(app_log))
        text = app_log.read_text(encoding="utf-8", errors="replace")
        if "failed=0" not in text:
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              "SUBACK 存在失败 topic", str(app_log))

        def video_ring_ready() -> bool:
            if not app_log.exists():
                return False
            current = app_log.read_text(encoding="utf-8", errors="replace")
            return "UDP 视频纹理环已创建" in current

        if not wait_until(video_ring_ready, 10.0, interval_s=0.1):
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              "10s 内未创建 UDP 视频纹理环", str(app_log))
        ui_status, ui_detail = capture_ui_screenshot(env, RESULTS_DIR / "smoke_ui.png")
        status = "failed" if ui_status == "failed" else "passed"
        return StepResult("启动冒烟", status, time.monotonic() - started,
                          f"已连接并收到全部订阅确认；{ui_detail}", str(app_log))
    finally:
        for proc in (app_proc, mock_proc):
            if proc and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
        if xvfb and xvfb.poll() is None:
            xvfb.terminate()
            try:
                xvfb.wait(timeout=5)
            except subprocess.TimeoutExpired:
                xvfb.kill()


def main() -> int:
    parser = argparse.ArgumentParser(description="RoboGo 一键验证")
    parser.add_argument("--skip-build", action="store_true", help="跳过构建")
    parser.add_argument("--with-app", action="store_true", help="执行启动冒烟（需要图形环境）")
    parser.add_argument("--xvfb", action="store_true", help="启动冒烟时自动拉起 Xvfb")
    parser.add_argument("--json", default=str(RESULTS_DIR / "latest.json"), help="JSON 结果路径")
    parser.add_argument("--fail-on-skip", action="store_true",
                        help="门禁模式：任一步骤被跳过也返回非 0（本地/CI 强制全量执行）")
    args = parser.parse_args()

    RESULTS_DIR.mkdir(parents=True, exist_ok=True)
    steps: list[StepResult] = [step_protocol()]
    if not args.skip_build:
        steps.append(step_build())
    steps.append(step_ctest())
    steps.append(step_mock_selftest())
    steps.append(step_python_tools())
    if args.with_app:
        steps.append(step_app_smoke(args.xvfb))

    passed = sum(1 for s in steps if s.status == "passed")
    failed = sum(1 for s in steps if s.status == "failed")
    skipped = sum(1 for s in steps if s.status == "skipped")
    executable = passed + failed

    print("\n===== RoboGo 验证汇总 =====")
    for s in steps:
        mark = {"passed": "PASS", "failed": "FAIL", "skipped": "SKIP"}[s.status]
        line = f"[{mark}] {s.name}  {s.duration_s:.2f}s"
        if s.detail:
            line += f"  ({s.detail})"
        print(line)
        if s.status != "passed" and s.log:
            print(f"       日志: {s.log}")
    print(f"通过 {passed} / 执行 {executable}，失败 {failed}，跳过 {skipped}")
    if args.fail_on_skip and skipped:
        print("门禁模式：跳过项按失败计。")

    summary = {
        "generated_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "root": str(ROOT),
        "passed": passed,
        "failed": failed,
        "skipped": skipped,
        "executed": executable,
        "pass_rate": (passed / executable) if executable else None,
        "fail_on_skip": args.fail_on_skip,
        "steps": [asdict(s) for s in steps],
    }
    out = Path(args.json)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"JSON: {out}")
    if failed:
        return 1
    return 1 if (args.fail_on_skip and skipped) else 0


if __name__ == "__main__":
    sys.exit(main())
