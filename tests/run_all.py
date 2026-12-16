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
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：命令行解析。
import argparse
# 标准库：JSON 汇总输出。
import json
# 标准库：环境变量。
import os
# 标准库：查找 cmake/xvfb。
import shutil
# 标准库：端口探测。
import socket
# 标准库：启动子进程。
import subprocess
# 标准库：解释器路径与退出码。
import sys
# 标准库：等待与时间。
import time
# 标准库：数据类与字段。
from dataclasses import asdict, dataclass, field
# 标准库：路径操作。
from pathlib import Path

# 仓库根目录。
ROOT = Path(__file__).resolve().parent.parent
# Linux Release 构建目录。
BUILD_DIR = ROOT / "build" / "linux-release"
# 验证结果与日志目录。
RESULTS_DIR = ROOT / "tests" / "results"


# 单个验证步骤的结果记录。
@dataclass
# 步骤结果数据类。
class StepResult:
    # 步骤显示名称。
    name: str
    # passed / failed / skipped
    status: str
    # 执行耗时秒数。
    duration_s: float
    # 步骤结果字段：附加详情。
    detail: str = ""
    # 步骤结果字段：日志文件路径。
    log: str = ""


# 分配空闲 TCP 回环端口。
def free_port() -> int:
    # 临时套接字绑定端口 0 由内核选择。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        # 绑定回环临时端口以探测可用端口。
        sock.bind(("127.0.0.1", 0))
        # 取端口后立即关闭套接字。
        return sock.getsockname()[1]


# 轮询谓词直到成立或超时。
def wait_until(predicate, timeout_s: float, interval_s: float = 0.05) -> bool:
    # 计算截止时间。
    deadline = time.monotonic() + timeout_s
    # 在截止时间前循环检查。
    while time.monotonic() < deadline:
        # 谓词成立返回 True。
        if predicate():
            # 返回 True 表示等待成功。
            return True
        # 按固定间隔重试。
        time.sleep(interval_s)
    # 超时返回 False。
    return False


# 判断目标端口是否可连接。
def port_open(port: int, host: str = "127.0.0.1") -> bool:
    # 临时 TCP 套接字。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        # 设置 0.2 秒连接超时。
        sock.settimeout(0.2)
        # 连接成功（错误码 0）视为端口开放。
        return sock.connect_ex((host, port)) == 0


# 运行外部命令步骤并把输出写入日志文件。
def run_step(name: str, cmd: list[str], log_path: Path, env: dict | None = None,
             # 记录开始时间。
             timeout_s: float = 900.0) -> StepResult:
    # 确保日志目录存在。
    started = time.monotonic()
    # 创建输出目录。
    log_path.parent.mkdir(parents=True, exist_ok=True)
    # 以文本写入模式打开日志文件。
    with log_path.open("w", encoding="utf-8", errors="replace") as log:
        # 以覆盖方式打开日志文件。
        try:
            # 启动外部命令并合并 stderr。
            proc = subprocess.run(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  # 命令成功返回码为 0。
                                  timeout=timeout_s, env=env)
            # 保存返回码。
            code = proc.returncode
        # 超时按退出码 124 处理。
        except subprocess.TimeoutExpired:
            # 超时统一记作 124。
            code = 124
        # 命令不存在时视为跳过。
        except FileNotFoundError as exc:
            # 命令不存在时返回跳过结果。
            return StepResult(name, "skipped", time.monotonic() - started,
                              # 跳过详情：命令缺失与日志路径。
                              detail=f"命令不存在: {exc}", log=str(log_path))
    # 计算步骤耗时。
    elapsed = time.monotonic() - started
    # 运行结束返回通过/失败结果。
    return StepResult(name, "passed" if code == 0 else "failed", elapsed,
                      # 详情记录退出码与日志路径。
                      detail=f"exit={code}", log=str(log_path))


# 步骤：协议一致性检查。
def step_protocol() -> StepResult:
    # 运行协议一致性检查步骤。
    return run_step("协议一致性", [sys.executable, "tools/check_protocol.py"],
                    # 指定日志路径与 60 秒超时。
                    RESULTS_DIR / "protocol_check.log", timeout_s=60)


# 步骤：CMake 构建。
def step_build() -> StepResult:
    # 查找 cmake 可执行文件。
    cmake = shutil.which("cmake")
    # 缺少 cmake 时跳过构建步骤。
    if not cmake:
        # 缺少 cmake 时跳过构建步骤。
        return StepResult("构建", "skipped", 0.0, "未找到 cmake")
    # 运行 cmake release 预设构建。
    return run_step("构建", ["cmake", "--build", "--preset", "linux-release", "-j", "8"],
                    # 指定构建日志与超时时间。
                    RESULTS_DIR / "build.log", timeout_s=1800)


# 步骤：运行 CTest。
def step_ctest() -> StepResult:
    # 构建目录不存在时跳过。
    if not BUILD_DIR.exists():
        # 构建目录不存在时跳过 CTest。
        return StepResult("CTest", "skipped", 0.0, "构建目录不存在")
    # 运行 CTest 并输出失败详情。
    return run_step("CTest", ["ctest", "--test-dir", str(BUILD_DIR), "--output-on-failure"],
                    # 指定 ctest 日志与超时时间。
                    RESULTS_DIR / "ctest.log", timeout_s=600)


# 步骤：mock 服务自检。
def step_mock_selftest() -> StepResult:
    # 运行 mock 服务器协议自检。
    return run_step("mock 协议自检", [sys.executable, "tools/mock_rm_server.py", "--selftest"],
                    # 指定自检日志与超时时间。
                    RESULTS_DIR / "mock_selftest.log", timeout_s=180)


# 步骤：Python 工具测试。
def step_python_tools() -> StepResult:
    # 运行 Python 工具测试步骤。
    return run_step("Python 工具测试",
                    # 以 unittest discover 发现 tests 下用例。
                    [sys.executable, "-m", "unittest", "discover", "-s", "tests",
                     # 匹配 test_*.py 并开启详细输出。
                     "-p", "test_*.py", "-v"],
                    # 指定 Python 测试日志与超时时间。
                    RESULTS_DIR / "python_tools.log", timeout_s=300)


# 截图并校验窗口已渲染内容。
def capture_ui_screenshot(env: dict, out_path: Path, timeout_s: float = 8.0) -> tuple[str, str]:
    """截图并校验窗口已渲染内容。

    返回 (status, detail)，status 为 passed / failed / skipped。
    缺少 xdotool、scrot 或 Pillow 时返回 skipped，不影响启动冒烟结论。
    """
    # 查找 xdotool 与 scrot 截图工具。
    xdotool = shutil.which("xdotool")
    # 查找 scrot 截图工具。
    scrot = shutil.which("scrot")
    # 缺少截图/定位工具时跳过。
    if not xdotool or not scrot:
        # 缺少截图工具时返回跳过。
        return "skipped", "缺少 xdotool 或 scrot，未执行 UI 截图校验"
    # 延迟导入图片库。
    try:
        # 延迟导入，缺 Pillow 时按跳过处理
        from PIL import Image, ImageStat
    # 缺少 Pillow 时跳过。
    except ImportError:
        # 缺少 Pillow 时返回跳过。
        return "skipped", "缺少 Pillow，未执行 UI 截图校验"

    # 查找 RoboGo 可见窗口。
    try:
        # 搜索可见的 RoboGo 窗口。
        found = subprocess.run([xdotool, "search", "--onlyvisible", "--name", "RoboGo"],
                               # 捕获执行异常。
                               env=env, capture_output=True, text=True, timeout=10)
    # 执行失败或超时按跳过处理。
    except (OSError, subprocess.TimeoutExpired) as exc:
        # xdotool 执行异常时返回跳过。
        return "skipped", f"xdotool 执行失败: {exc}"
    # 没有可见窗口时判失败。
    if not [line for line in found.stdout.splitlines() if line.strip()]:
        # 未找到窗口返回失败。
        return "failed", "未找到 RoboGo 窗口"

    # 创建截图输出目录。
    out_path.parent.mkdir(parents=True, exist_ok=True)
    # 计算截图截止时间。
    deadline = time.monotonic() + timeout_s
    # 记录最近一次截图状态详情。
    last_detail = "截图未完成"
    # 在截止时间内重试截图。
    while time.monotonic() < deadline:
        # 调用 scrot 截取整个屏幕。
        try:
            # 调用 scrot 截取屏幕到目标路径。
            shot = subprocess.run([scrot, "--overwrite", "--silent", str(out_path)],
                                  # 捕获执行异常。
                                  env=env, capture_output=True, text=True, timeout=10)
        # scrot 失败按跳过处理。
        except (OSError, subprocess.TimeoutExpired) as exc:
            # scrot 执行异常时返回跳过。
            return "skipped", f"scrot 执行失败: {exc}"
        # 非 0 退出码同样跳过。
        if shot.returncode != 0:
            # scrot 退出码非零时返回跳过。
            return "skipped", f"scrot 退出码 {shot.returncode}: {shot.stderr.strip()}"
        # 截图文件不存在时重试。
        if not out_path.exists():
            # 截图文件未生成时记录详情。
            last_detail = "截图文件未生成"
            # 稍后重试截图。
            time.sleep(0.5)
            # 继续下一轮。
            continue

        # 打开截图并计算亮度/颜色统计。
        with Image.open(out_path) as image:
            # 转换为 RGB 图像分析。
            rgb = image.convert("RGB")
            # 转换为灰度图计算亮度。
            gray = rgb.convert("L")
            # 灰度图平均亮度。
            mean = ImageStat.Stat(gray).mean[0]
            # 灰度极端值（最小/最大）。
            _, peak = gray.getextrema()
            # 缩放采样统计颜色种类数。
            colors = rgb.resize((160, 100)).getcolors(maxcolors=1_000_000)
        # 颜色统计为空时按 0 处理。
        color_count = len(colors) if colors else 0
        # 判定标准：画面平均亮度非全黑、存在高亮像素、调色板不是纯色块。
        if mean >= 3.0 and peak >= 80 and color_count >= 16:
            # 截图通过：输出均值、峰值与颜色数。
            return "passed", f"UI 截图通过 mean={mean:.1f} peak={peak} colors={color_count}"
        # 画面疑似未渲染时记录详情。
        last_detail = f"画面疑似未渲染（mean={mean:.1f} peak={peak} colors={color_count}）"
        # 未通过则记录原因稍后重试。
        time.sleep(0.5)
    # 返回 UI 截图校验失败。
    return "failed", last_detail


# 步骤：启动 RoboGo 做冒烟测试。
def step_app_smoke(use_xvfb: bool) -> StepResult:
    # RoboGo 可执行文件路径。
    binary = BUILD_DIR / "RoboGo"
    # 可执行文件不存在时跳过。
    if not binary.exists():
        # 可执行文件不存在则跳过冒烟。
        return StepResult("启动冒烟", "skipped", 0.0, "RoboGo 可执行文件不存在")

    # 复制当前环境变量。
    env = os.environ.copy()
    # 设置开发用机器人编号环境变量。
    env["ROBOGO_DEV_ROBOT_ID"] = "3"
    # 关闭抓包以减少运行开销。
    env["ROBOGO_CAPTURE"] = "off"
    # Xvfb 子进程句柄。
    xvfb = None
    # 读取当前 DISPLAY 环境变量。
    display = env.get("DISPLAY", "")
    # 请求自动拉起 Xvfb。
    if use_xvfb:
        # 查找 Xvfb 可执行文件。
        xvfb_bin = shutil.which("Xvfb")
        # 未找到 Xvfb 时跳过。
        if not xvfb_bin:
            # 缺少 Xvfb 时跳过冒烟。
            return StepResult("启动冒烟", "skipped", 0.0, "未找到 Xvfb")
        # 使用固定虚拟显示编号 :97。
        display = ":97"
        # 启动 Xvfb 虚拟显示服务器。
        xvfb = subprocess.Popen([xvfb_bin, display, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                                # 启动虚拟显示并丢弃输出。
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # 等待虚拟显示启动。
        time.sleep(0.5)
        # 设置 DISPLAY 指向虚拟显示。
        env["DISPLAY"] = display
        # 设置会话类型为 X11。
        env["XDG_SESSION_TYPE"] = "x11"
        # 清除 Wayland 显示变量。
        env.pop("WAYLAND_DISPLAY", None)
    # 无 DISPLAY 且未指定 --xvfb 时跳过。
    elif not display:
        # 无显示环境且未指定 xvfb 时跳过。
        return StepResult("启动冒烟", "skipped", 0.0, "无 DISPLAY，未指定 --xvfb")

    # 分配 mock broker 端口。
    mock_port = free_port()
    # 冒烟测试 mock 日志路径。
    mock_log = RESULTS_DIR / "smoke_mock.log"
    # 冒烟测试应用日志路径。
    app_log = RESULTS_DIR / "smoke_app.log"
    # mock 子进程句柄。
    mock_proc = None
    # 应用子进程句柄。
    app_proc = None
    # 记录开始时间。
    started = time.monotonic()
    # 异常退出时统一清理子进程。
    try:
        # 确保结果目录存在。
        RESULTS_DIR.mkdir(parents=True, exist_ok=True)
        # 复制 mock 脚本内容到日志文件并打开写入流。
        with (ROOT / "tools" / "mock_rm_server.py").open("rb") as src, mock_log.open("wb") as dst:
            # mock 依赖 stdin 交互；用管道保持存活即可。
            mock_proc = subprocess.Popen([sys.executable, "tools/mock_rm_server.py",
                                          # 启动 mock broker 并指定端口与机器人编号。
                                          "--robot-id", "3", "--port", str(mock_port)],
                                         # 用管道保持 mock 存活。
                                         cwd=ROOT, stdin=subprocess.PIPE, stdout=dst,
                                         # 合并 stderr 到 mock 日志。
                                         stderr=subprocess.STDOUT)
            # 仅用于确保文件存在
            _ = src
        # 等待 mock 端口在 10 秒内监听。
        if not wait_until(lambda: port_open(mock_port), 10.0):
            # mock broker 未就绪时返回失败。
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              # 失败详情：10 秒内未监听。
                              "mock broker 未在 10s 内监听", str(mock_log))

        # 打开应用日志写入流。
        with app_log.open("wb") as out:
            # 设置应用连接的 mock MQTT 主机。
            env["ROBOGO_DEV_MQTT_HOST"] = "127.0.0.1"
            # 设置应用连接的 mock MQTT 端口。
            env["ROBOGO_DEV_MQTT_PORT"] = str(mock_port)
            # 启动应用执行启动冒烟。
            app_proc = subprocess.Popen(
                # 构造应用启动命令参数。
                [str(binary), "--dev", "--video-test", "--capture", "off",
                 "--mqtt_server", f"tcp://127.0.0.1:{mock_port}"],
                # 透传环境变量。
                cwd=ROOT, stdout=out, stderr=subprocess.STDOUT, env=env)

        # 判断应用是否已收到 SUBACK。
        def subscribed() -> bool:
            # 日志尚未生成时返回 False。
            if not app_log.exists():
                # 读取应用日志。
                return False
            # 读取应用日志内容。
            text = app_log.read_text(encoding="utf-8", errors="replace")
            # 检查是否出现 SUBACK 结果标记。
            return "MQTT SUBACK 结果" in text

        # 等待 SUBACK 日志出现。
        if not wait_until(subscribed, 20.0, interval_s=0.1):
            # SUBACK 未出现时返回失败。
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              # 失败详情：20 秒内未看到 SUBACK。
                              "20s 内未看到 SUBACK", str(app_log))
        # 再次读取应用日志。
        text = app_log.read_text(encoding="utf-8", errors="replace")
        # 检查 SUBACK 是否存在失败项。
        if "failed=0" not in text:
            # 存在失败 topic 时返回失败。
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              # 失败详情：SUBACK 存在失败。
                              "SUBACK 存在失败 topic", str(app_log))

        # 判断 UDP 视频纹理环是否创建。
        def video_ring_ready() -> bool:
            # 日志不存在返回 False。
            if not app_log.exists():
                # 读取最新日志内容。
                return False
            # 读取应用日志判断纹理环创建。
            current = app_log.read_text(encoding="utf-8", errors="replace")
            # 检查 UDP 视频纹理环创建标记。
            return "UDP 视频纹理环已创建" in current

        # 等待视频纹理环就绪。
        if not wait_until(video_ring_ready, 10.0, interval_s=0.1):
            # 纹理环未创建时返回失败。
            return StepResult("启动冒烟", "failed", time.monotonic() - started,
                              # 失败详情：10 秒内未创建纹理环。
                              "10s 内未创建 UDP 视频纹理环", str(app_log))
        # 执行 UI 截图校验。
        ui_status, ui_detail = capture_ui_screenshot(env, RESULTS_DIR / "smoke_ui.png")
        # 截图失败则整体失败，否则通过。
        status = "failed" if ui_status == "failed" else "passed"
        # 返回启动冒烟结果。
        return StepResult("启动冒烟", status, time.monotonic() - started,
                          # 汇总连接、订阅确认与 UI 详情。
                          f"已连接并收到全部订阅确认；{ui_detail}", str(app_log))
    # 无论成功失败都在 finally 清理。
    finally:
        # 依次终止应用与 mock 进程。
        for proc in (app_proc, mock_proc):
            # 仅处理仍在运行的进程。
            if proc and proc.poll() is None:
                # 先发 SIGTERM 优雅退出。
                proc.terminate()
                # 等待退出。
                try:
                    # 最多等待 5 秒。
                    proc.wait(timeout=5)
                # 超时强制杀死。
                except subprocess.TimeoutExpired:
                    # 超时后 kill。
                    proc.kill()
        # 清理 Xvfb。
        if xvfb and xvfb.poll() is None:
            # 终止 Xvfb。
            xvfb.terminate()
            # 等待退出。
            try:
                # 最多等待 5 秒。
                xvfb.wait(timeout=5)
            # 超时强制杀死。
            except subprocess.TimeoutExpired:
                # 超时后 kill。
                xvfb.kill()


# 解析命令行并顺序执行全部验证步骤。
def main() -> int:
    # 创建命令行解析器。
    parser = argparse.ArgumentParser(description="RoboGo 一键验证")
    # 选项：跳过构建。
    parser.add_argument("--skip-build", action="store_true", help="跳过构建")
    # 选项：执行启动冒烟。
    parser.add_argument("--with-app", action="store_true", help="执行启动冒烟（需要图形环境）")
    # 选项：自动拉起 Xvfb。
    parser.add_argument("--xvfb", action="store_true", help="启动冒烟时自动拉起 Xvfb")
    # 选项：JSON 结果输出路径。
    parser.add_argument("--json", default=str(RESULTS_DIR / "latest.json"), help="JSON 结果路径")
    # 选项：门禁模式（跳过即失败）。
    parser.add_argument("--fail-on-skip", action="store_true",
                        # 门禁模式帮助说明续行。
                        help="门禁模式：任一步骤被跳过也返回非 0（本地/CI 强制全量执行）")
    # 解析命令行参数。
    args = parser.parse_args()

    # 准备结果目录。
    RESULTS_DIR.mkdir(parents=True, exist_ok=True)
    # 第一步始终运行协议一致性检查。
    steps: list[StepResult] = [step_protocol()]
    # 未跳过时执行构建步骤。
    if not args.skip_build:
        # 追加构建结果。
        steps.append(step_build())
    # 执行 CTest。
    steps.append(step_ctest())
    # 执行 mock 协议自检。
    steps.append(step_mock_selftest())
    # 执行 Python 工具测试。
    steps.append(step_python_tools())
    # 显式请求时执行启动冒烟。
    if args.with_app:
        # 追加冒烟结果。
        steps.append(step_app_smoke(args.xvfb))

    # 统计通过步骤数。
    passed = sum(1 for s in steps if s.status == "passed")
    # 统计失败步骤数。
    failed = sum(1 for s in steps if s.status == "failed")
    # 统计跳过步骤数。
    skipped = sum(1 for s in steps if s.status == "skipped")
    # 可执行步骤数（通过 + 失败）。
    executable = passed + failed

    # 打印汇总标题。
    print("\n===== RoboGo 验证汇总 =====")
    # 逐步骤打印结果行。
    for s in steps:
        # 将状态映射为缩写标记。
        mark = {"passed": "PASS", "failed": "FAIL", "skipped": "SKIP"}[s.status]
        # 构造单步骤汇总行。
        line = f"[{mark}] {s.name}  {s.duration_s:.2f}s"
        # 有详情时附加输出。
        if s.detail:
            # 附加详情文本。
            line += f"  ({s.detail})"
        # 输出各步骤结果行。
        print(line)
        # 非通过且有日志时打印日志路径。
        if s.status != "passed" and s.log:
            # 打印该步骤日志路径。
            print(f"       日志: {s.log}")
    # 打印通过/执行/失败/跳过计数。
    print(f"通过 {passed} / 执行 {executable}，失败 {failed}，跳过 {skipped}")
    # 门禁模式下跳过项按失败处理。
    if args.fail_on_skip and skipped:
        # 门禁模式提示。
        print("门禁模式：跳过项按失败计。")

    # 组装 JSON 汇总字典。
    summary = {
        # 汇总字段：生成时间。
        "generated_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        # 汇总字段：项目根目录。
        "root": str(ROOT),
        # 汇总字段：通过数。
        "passed": passed,
        # 汇总字段：失败数。
        "failed": failed,
        # 汇总字段：跳过数。
        "skipped": skipped,
        # 汇总字段：实际执行数。
        "executed": executable,
        # 汇总字段：通过率。
        "pass_rate": (passed / executable) if executable else None,
        # 汇总字段：门禁开关。
        "fail_on_skip": args.fail_on_skip,
        # 汇总字段：各步骤结果。
        "steps": [asdict(s) for s in steps],
    # 汇总字典结束。
    }
    # 解析输出 JSON 路径。
    out = Path(args.json)
    # 确保输出目录存在。
    out.parent.mkdir(parents=True, exist_ok=True)
    # 写入 JSON 汇总文件。
    out.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    # 打印汇总文件路径。
    print(f"JSON: {out}")
    # 有失败步骤时返回 1。
    if failed:
        # 门禁模式存在跳过也返回 1。
        return 1
    # 全部通过返回 0。
    return 1 if (args.fail_on_skip and skipped) else 0


# 直接运行脚本入口。
if __name__ == "__main__":
    # 以退出码结束进程。
    sys.exit(main())
