#!/usr/bin/env python3
"""RoboGo Linux 一键配置、构建与运行入口。

脚本负责选择满足 C++23 ``std::expected`` 要求的编译器、检查常见开发头文件、
通过 CMakePresets.json 配置 Release/Debug、调用 Ninja 构建 RoboGo，并可选地
把 ``--`` 后的参数传给主程序。它不负责安装系统包，也不执行测试或部署。

退出约定：构建/依赖检查失败时调用 ``sys.exit(1)``；主程序正常结束后以其
返回码退出；Ctrl+C 中断主程序时返回 130。
"""
# =============================================================================
# RoboGo Linux 一键构建 & 运行脚本 (Python 版)
#
#   Linux : clang(>=16) / gcc(>=12) + Ninja + 系统 Vulkan SDK / GLFW
#             - Ubuntu 24.04 自带 gcc-13 即可；22.04 需另装 g++-12 或更新
#             - 门槛来自 C++23 std::expected（application.cpp / number_parser.h / resources.h），
#               gcc-11 的 libstdc++ 没有 <expected>，会在编译期报缺头文件
#             - Vulkan 走 find_package(Vulkan REQUIRED)，缺 libvulkan-dev 会在 configure 阶段报错
#             - 首次配置环境先跑 tools/setup_ubuntu.sh（装编译器/Vulkan/GLFW/X11 开发包）
#             - 图传解码：随附 FFmpeg 静态库仅含 hevc_cuvid + 软解，
#               无 N 卡的机器注意软解 CPU 占用（详见 src/video/video_decoder.cpp 注释）
#
# 用法： python3 build.py [选项] [-- 程序参数]
#   python3 build.py                  # Release 编译并自动运行
#   python3 build.py --debug          # Debug 编译
#   python3 build.py --release --no-run   # 只编译不运行
#   python3 build.py -- --some-arg    # 编译后运行并传参
# =============================================================================

import os
# 标准库：系统与进程退出码。
import sys
# 标准库：正则表达式。
import re
# 标准库：查找可执行文件。
import shutil
# 标准库：启动子进程。
import subprocess
# 标准库：查询 CPU 核数。
import multiprocessing

# -------------------------- 颜色日志 --------------------------
USE_COLOR = sys.stdout.isatty()

# 在终端支持颜色时给文本包上 ANSI 颜色控制码。
def _c(code, s):
    """在终端支持颜色时给文本包上 ANSI 颜色控制码。

    Args:
        code: ANSI 颜色码，例如 34 表示蓝色。
        s: 原始文本。

    Returns:
        带颜色和重置序列的字符串；非 TTY（如日志重定向）直接返回原文。
    """
    # 支持颜色时输出带重置序列的彩色文本，否则原样返回。
    return f"\033[{code}m{s}\033[0m" if USE_COLOR else s

# 打印带状态符号的一行日志。
def status(symbol, code, msg):
    """打印带状态符号的一行日志。

    Args:
        symbol: ``[i]``、``[o]`` 等状态标记。
        code: 状态颜色对应的 ANSI 码。
        msg: 日志正文。
    """
    # 输出状态符号与日志正文。
    print(f"{_c(code, symbol)} {msg}")

# 打印蓝色信息日志。
def info(msg):
    """打印蓝色信息日志；参数 msg 为日志正文。"""
    # 状态输出：信息前缀。
    status("[i]", 34, msg)
# 打印绿色成功日志。
def ok(msg):
    """打印绿色成功日志；参数 msg 为日志正文。"""
    # 状态输出：成功前缀。
    status("[o]", 32, msg)
# 打印黄色警告日志。
def warn(msg):
    """打印黄色警告日志；参数 msg 为警告正文。"""
    # 状态输出：警告前缀。
    status("[!]", 33, msg)
# 打印红色错误并以状态码 1 终止脚本。
def die(msg):
    """打印红色错误并以状态码 1 终止构建脚本。

    Args:
        msg: 失败原因或修复建议。

    Raises:
        SystemExit: 总是以 1 退出，不返回调用方。
    """
    # 状态输出：错误前缀。
    status("[x]", 31, msg)
    # 以退出码 1 结束脚本。
    sys.exit(1)

# -------------------------- 默认配置 --------------------------
BUILD_TYPE = "Release"
# ASan 开关默认关闭。
ENABLE_ASAN = False
# TSan 开关默认关闭。
ENABLE_TSAN = False
# 构建后默认自动运行。
RUN_AFTER_BUILD = True
# 默认不开启详细构建日志。
VERBOSE = False
# 默认构建目标。
BUILD_TARGET = "RoboGo"
# 传给主程序的运行参数列表。
RUN_ARGS = []

# 运行时探测变量
ARCH = ""
# 并行构建使用的 CPU 核数（运行时探测）。
BUILD_JOBS = 0
# 当前构建目录。
BUILD_DIR = ""
# 传给 CMake 的附加参数。
CMAKE_EXTRA_ARGS = []

# -------------------------- 工具函数 --------------------------
def which(cmd):
    """在 PATH 中查找可执行文件。

    Args:
        cmd: 命令名或路径。

    Returns:
        可执行文件路径；未找到时返回 None。
    """
    # 委托 shutil.which 查找可执行文件路径。
    return shutil.which(cmd)

# 把常见架构名归一化为脚本使用的标签。
def detect_arch():
    """把 ``platform.machine()`` 的常见返回值归一化为脚本使用的架构名。

    Returns:
        ``x86_64``、``arm64``；无法识别时返回 ``unknown``。
    """
    # 读取平台架构名并统一小写。
    m = platform_machine().lower()
    # x86_64/AMD64 是同一架构在不同系统下的命名。
    if m in ("x86_64", "amd64", "x86-64"):
        # 返回 x86_64 架构名。
        return "x86_64"
    # 32 位 arm 也归入 arm64 标签，仅用于日志展示。
    if m in ("aarch64", "arm64", "arm"):
        # 返回 arm64 架构名。
        return "arm64"
    # 未知架构返回 unknown。
    return "unknown"

# 包装 platform.machine() 以保持平台导入局部化。
def platform_machine():
    """返回当前机器架构字符串；单独包装便于保持平台导入局部化。"""
    # 延迟导入标准库 platform。
    import platform as _p
    # 返回当前机器架构字符串。
    return _p.machine()

# 返回用于并行构建的逻辑核数。
def num_cpus():
    """返回用于并行构建的 CPU 逻辑核数。

    Returns:
        至少为 1 的核数；系统无法查询时保守回退为 4。
    """
    # 查询逻辑核数，异常时回退。
    try:
        # max(1, ...) 防止 cpu_count() 返回 0 导致构建工具参数异常。
        return max(1, multiprocessing.cpu_count())
    # 查询失败时进入兜底分支。
    except Exception:
        # 查询失败不应阻断构建，使用固定的保守并行度。
        return 4

# 运行只读查询命令并返回 stdout 第一行。
def run_get_first(cmd):
    """运行只读查询命令并取 stdout 的第一行。

    Args:
        cmd: 可执行命令及其参数列表。

    Returns:
        第一行文本；命令不存在、执行失败、无 stdout 或读取异常时返回空字符串。
        stderr 被丢弃，避免编译器探测污染构建日志。
    """
    # 执行查询命令并捕获 stdout。
    try:
        # 丢弃 stderr，避免探测信息污染日志。
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        # 有输出时取第一行。
        if r.stdout:
            # 返回第一行文本。
            return r.stdout.splitlines()[0]
    # 命令不存在或执行失败时返回空串。
    except Exception:
        # 探测函数用空字符串表示“不可用”，由调用方继续尝试其他编译器。
        pass
    # 未找到编译器时返回空字符串。
    return ""

# 查询 Clang 主版本号。
def clang_major(path):
    """查询 Clang 主版本号。

    Args:
        path: clang 可执行文件路径。

    Returns:
        主版本整数；无法从版本输出匹配时返回 0。
    """
    # 查询 clang++ 版本输出。
    v = run_get_first([path, "--version"])
    # 正则提取 clang 主版本号。
    m = re.search(r"clang version (\d+)", v)
    # 无法匹配版本号时返回 0。
    return int(m.group(1)) if m else 0

# 查询 GCC 主版本号。
def gcc_major(path):
    """查询 GCC 主版本号。

    Args:
        path: g++ 可执行文件路径。

    Returns:
        从 ``x.y.z`` 形式版本中提取的主版本；无法识别时返回 0。
    """
    # 查询 g++ 版本输出。
    v = run_get_first([path, "--version"])
    # 正则提取编译器版本号。
    m = re.search(r"(\d+)\.\d+\.\d+", v)
    # 无法识别版本号时返回 0。
    return int(m.group(1)) if m else 0

# 实测 C++23 std::expected 是否可用。
def supports_expected(cxx, extra_flags=()):
    """用临时编译任务实测 C++23 ``std::expected`` 是否可用。

    Args:
        cxx: 待检测的 C++ 编译器路径。
        extra_flags: 附加编译参数，例如 ``("-stdlib=libc++",)``。

    Returns:
        编译（仅 ``-fsyntax-only``）成功返回 True；编译器、标准库或临时文件
        任一步骤失败、超时或异常均返回 False。

    Note:
        临时源文件在 finally 中删除；不修改仓库文件，也不生成可执行程序。
    """
    # 版本号达标不代表 std::expected 可用：clang 18 + libstdc++ 13 的组合里
    # libstdc++ 的 <expected> 以 __cpp_concepts >= 202002L 为门槛，而 clang 至今只报 201907，
    # 结果就是"clang 18 满足 16+"却在编译期缺 std::expected。这里直接实测一次。
    src = "#include <expected>\n" \
          "int main() { std::expected<int, int> value = 0; return *value; }\n"
    # 尝试创建临时源文件并编译检测。
    try:
        # 延迟导入临时文件模块。
        import tempfile
        # 创建临时 .cc 文件写入测试源码。
        with tempfile.NamedTemporaryFile("w", suffix=".cc", delete=False) as f:
            # 写入检测用源码。
            f.write(src)
            # 记录临时文件路径。
            path = f.name
        # 仅做语法检查，不生成目标文件。
        try:
            # 以 -fsyntax-only 检查 C++23 支持。
            r = subprocess.run([cxx, "-std=c++23", *extra_flags, "-fsyntax-only", path],
                               # 丢弃诊断输出并设置 30 秒超时。
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
            # 返回码为 0 表示 std::expected 可用。
            return r.returncode == 0
        # 无论成功失败都清理临时文件。
        finally:
            # 删除临时源文件。
            os.unlink(path)
    # 任何异常均视为不可用。
    except Exception:
        # 返回 False 表示不可用。
        return False

# 打印并执行构建命令，失败时终止脚本。
def run_cmd(cmd):
    """打印并执行构建命令，非零退出码时终止脚本。

    Args:
        cmd: 命令及参数列表，各元素需可被 ``subprocess.run`` 接受。

    Raises:
        SystemExit: 子命令返回非零时通过 die() 以 1 退出。
        OSError: 命令无法启动（如可执行文件不存在）时由 subprocess 抛出。
    """
    # 打印即将执行的命令。
    info("运行: " + " ".join(cmd))
    # 不捕获子进程 stdout/stderr，让编译器诊断直接显示在当前终端。
    r = subprocess.run(cmd)
    # 子命令返回非零时终止脚本。
    if r.returncode != 0:
        # 命令非零退出时终止脚本。
        die(f"命令失败 (exit={r.returncode}): {' '.join(cmd)}")

# 检查 CMake 与 Ninja 是否可用。
def ensure_tools():
    """检查 CMake 与 Ninja 是否在 PATH 中。

    Raises:
        SystemExit: 任一工具缺失时通过 die() 输出安装提示并退出。
    """
    # 检查 cmake 是否可用。
    if not which("cmake"):
        # 缺少 cmake 时终止。
        die("未找到 cmake，请安装并加入 PATH。")
    # 检查 ninja 是否可用。
    if not which("ninja"):
        # 缺少 ninja 时终止。
        die("未找到 ninja，请安装并加入 PATH。")

# -------------------------- 平台配置 --------------------------
def configure_linux():
    """选择 Linux C/C++ 编译器、设置并行度并做常见依赖头文件预检。

    成功时更新全局 ``CMAKE_EXTRA_ARGS``（编译器及可选 libc++ 参数）和
    ``BUILD_JOBS``；缺少必需编译器时调用 die()。依赖头文件缺失只警告，
    最终配置/编译结果仍由 CMake 与编译器判定。

    Raises:
        SystemExit: 没有满足要求的编译器时退出；其他文件检查异常不主动吞掉。
    """
    # 修改全局并行构建核数。
    global BUILD_JOBS
    # 打印 Linux 配置提示。
    info("Configuring for Linux...")
    # 待探测的 C++ 编译器路径。
    cxx = ""
    # 待探测的 C 编译器路径。
    cc = ""
    # 额外的 C++ 编译器标志（如 libc++）。
    clang_cxx_flags = []
    # 依次尝试新版 clang++。
    for c in ("clang++-22", "clang++-21", "clang++-20", "clang++-19", "clang++-18", "clang++"):
        # 优先探测版本达标的 clang++。
        if which(c) and clang_major(c) >= 16:
            # 先按默认标准库实测；不行再试 libc++（Ubuntu 上 clang 默认配 libstdc++，
            # 它的 __cpp_concepts 达不到 <expected> 的门槛，装 libc++-18-dev 后即可编译）。
            if supports_expected(c):
                # 选定默认标准库可用的 clang++。
                cxx = which(c)
                # 不再尝试更低版本 clang。
                break
            # 检查 libc++ 支持。
            if supports_expected(c, ("-stdlib=libc++",)):
                # 使用 libc++ 时选定 clang++。
                cxx = which(c)
                # 记录使用 libc++ 的编译选项。
                clang_cxx_flags = ["-stdlib=libc++"]
                # 记录 libc++ 标志并结束探测。
                break
    # 没有可用 clang 时回退到 g++。
    if not cxx:
        # 依次尝试新版 g++。
        for c in ("g++-14", "g++-13", "g++-12", "g++"):
            # 存在该 g++ 时检查版本。
            if which(c):
                # 要求 gcc >= 12 才有 C++23 std::expected。
                if gcc_major(c) >= 12:
                    # 选定满足版本的 g++。
                    cxx = which(c)
                    # 结束 g++ 探测。
                    break
    # 无满足要求的编译器时给出安装提示并退出。
    if not cxx:
        # 无可用编译器时终止并给出安装指引。
        die("Linux 上未找到 clang(>=16) 或 gcc(>=12)。\n"
            # 安装指引续行：expected 头依赖说明。
            "    项目使用 C++23 std::expected，gcc-11 及更早版本缺少 <expected> 头。\n"
            # 安装指引续行：Ubuntu 24.04 安装命令。
            "    Ubuntu 24.04: sudo apt install g++     （默认 gcc-13）\n"
            # 安装指引续行：Ubuntu 22.04 安装命令。
            "    Ubuntu 22.04: sudo apt install g++-12  或升级发行版")
    # 由 C++ 编译器名推导 C 编译器：g++-13 -> gcc-13、clang++-18 -> clang-18。
    # 不能直接把 g++ 传给 CMAKE_C_COMPILER，否则 CMake 会报 "C compiler is a C++ compiler"。
    cxx_base = os.path.basename(cxx)
    # 使用 clang++ 时推导对应 clang。
    if "clang++" in cxx_base:
        # 推导 clang 路径或置空。
        cc = which(cxx_base.replace("clang++", "clang")) or ""
    # 使用 g++ 时推导对应 gcc。
    elif "g++" in cxx_base:
        # 推导 gcc 路径或置空。
        cc = which(cxx_base.replace("g++", "gcc")) or ""
    # 其他命名按空处理，交由后续兜底。
    else:
        # clang 缺失时置空 C 编译器。
        cc = ""
    # 未能推导出 C 编译器时使用 gcc 或 C++ 编译器。
    if not cc:
        # 回退使用系统 gcc 或与 C++ 同路径。
        cc = which("gcc") or cxx
    # 将编译器路径写入 CMake 参数。
    CMAKE_EXTRA_ARGS.extend(["-DCMAKE_C_COMPILER=" + cc, "-DCMAKE_CXX_COMPILER=" + cxx])
    # 如果 clang 需要 libc++ 则追加 CXX_FLAGS。
    if clang_cxx_flags:
        # 只影响 C++；CMake 的 CXX 目标在编译与链接时都会带上该标志
        CMAKE_EXTRA_ARGS.append("-DCMAKE_CXX_FLAGS=" + " ".join(clang_cxx_flags))
    # 记录并行构建核数。
    BUILD_JOBS = num_cpus()
    # 打印 Linux 工具链就绪信息。
    ok("Linux ready (" + os.path.basename(cxx) + (" + libc++" if clang_cxx_flags else "") + ")")

    # 轻量依赖预检：只提示不自动安装，避免在脚本里乱动系统包。
    # 真正的硬校验仍由 CMake 完成（find_package(Vulkan REQUIRED) / glfw 头文件）。
    missing = []
    # 检查 Vulkan 开发头是否存在。
    if not os.path.isfile("/usr/include/vulkan/vulkan.h"):
        # 缺失依赖：libvulkan-dev。
        missing.append("libvulkan-dev")
    # 检查 libyuv 头是否存在。
    if not os.path.isfile("/usr/include/libyuv.h"):
        # 视频 YUV->RGBA 转换依赖 libyuv 的 SIMD 实现；缺失时 CMake 会直接报错。
        missing.append("libyuv-dev")
    # 检查 GLFW 头是否存在。
    if not os.path.isfile("/usr/include/GLFW/glfw3.h"):
        # GLFW 由 FetchContent 从 3rdparty_downloads/glfw 编译，不需要系统 glfw 开发包，
        # 但 X11/Wayland 的头文件必须在，否则 glfw 自身编译会失败。
        info("GLFW 由项目内 3rdparty_downloads/glfw 编译，不依赖系统 libglfw-dev。")
    # 检查 X11 头文件与对应包。
    for header, pkg in (("/usr/include/X11/Xlib.h", "libx11-dev"),
                        # 检查 Xrandr 头文件与对应包。
                        ("/usr/include/X11/extensions/Xrandr.h", "libxrandr-dev"),
                        # 检查 Xinerama 头文件与对应包。
                        ("/usr/include/X11/extensions/Xinerama.h", "libxinerama-dev"),
                        # 检查 XInput2 头文件与对应包。
                        ("/usr/include/X11/extensions/XInput2.h", "libxi-dev"),
                        # 检查 xkbcommon 头文件与对应包。
                        ("/usr/include/xkbcommon/xkbcommon.h", "libxkbcommon-dev")):
        # 逐个检查常见开发头文件是否存在于系统路径。
        if not os.path.isfile(header):
            # 缺失时记录对应开发包名。
            missing.append(pkg)
    # 汇总报告可能缺失的开发包。
    if missing:
        # 打印缺失开发包警告。
        warn("检测到可能缺失的开发包: " + " ".join(sorted(set(missing))))
        # 提示可用一键安装脚本或手动安装。
        warn("可执行 tools/setup_ubuntu.sh 一键安装，或手动：")
        # 打印 apt 安装命令。
        warn("    sudo apt install -y " + " ".join(sorted(set(missing))))
    # 检查 vulkaninfo 是否存在。
    if not which("vulkaninfo"):
        # 缺失 vulkaninfo 时给出警告。
        warn("未找到 vulkaninfo（vulkan-tools），建议安装以确认实际使用的是哪块 GPU，而非软渲染。")

# -------------------------- CMake 流程 --------------------------
def configure_cmake():
    """按当前构建类型选择并执行 CMake preset。

    成功后更新全局 ``BUILD_DIR`` 为 ``build/linux-debug`` 或
    ``build/linux-release``。配置失败由 run_cmd() 终止脚本。
    """
    # 修改全局构建目录变量。
    global BUILD_DIR
    # 走 preset，保证「python3 build.py」与「cmake --preset linux-release」
    # 产物落在同一目录，不会编出两份互不相认的缓存。
    preset = "linux-debug" if BUILD_TYPE == "Debug" else "linux-release"
    # 打印当前使用的 preset。
    info(f"Configuring (preset={preset}) ...")
    # 根据预设计算构建目录。
    BUILD_DIR = "build/" + preset
    # 执行 cmake 配置预设。
    run_cmd(["cmake", "--preset", preset] + CMAKE_EXTRA_ARGS)

# 通过当前 preset 构建指定目标。
def build_target():
    """通过同一 preset 构建 ``BUILD_TARGET`` 指定的目标（默认 RoboGo）。

    ``VERBOSE`` 为真时向构建命令追加 ``--verbose``；失败由 run_cmd() 退出。
    本函数不运行 CTest，也不构建全部测试目标。
    """
    # 构建命令附加参数列表。
    args = []
    # 详细模式追加 --verbose。
    if VERBOSE:
        # 详细构建时追加 --verbose。
        args.append("--verbose")
    # 根据构建类型选择预设名。
    preset = "linux-debug" if BUILD_TYPE == "Debug" else "linux-release"
    # 打印正在构建的目标与类型。
    info(f"Building {BUILD_TARGET} ({BUILD_TYPE}) via preset {preset} ...")
    # 执行 cmake 构建指定目标。
    run_cmd(["cmake", "--build", "--preset", preset, "--target", BUILD_TARGET] + args)
    # 打印构建完成。
    ok("Build complete!")

# 按需启动刚构建的 RoboGo。
def run_target():
    """按需启动刚构建的 RoboGo，并以其退出码结束构建脚本。

    若 ``RUN_AFTER_BUILD`` 为 False 则直接返回；可执行文件缺失时 die()。
    Ctrl+C 时安静退出并返回状态码 130，避免打印 Python 栈回溯。

    Raises:
        SystemExit: 始终在运行分支结束时以子进程返回码或 130 退出。
        OSError: 程序无法启动（例如缺少动态加载器）时由 subprocess 抛出。
    """
    # 选择不自动运行时直接返回。
    if not RUN_AFTER_BUILD:
        # 返回调用方继续后续流程。
        return
    # 定位生成的 RoboGo 可执行文件。
    exe_path = os.path.join(BUILD_DIR, "RoboGo")
    # 可执行文件不存在时报错退出。
    if not os.path.isfile(exe_path):
        # 缺失产物直接终止脚本。
        die(f"编译产物未找到: {exe_path}")
    # 打印启动提示。
    info("启动 RoboGo ...")
    # 有附加参数时打印提示。
    if RUN_ARGS:
        # 打印应用运行参数。
        info("程序参数: " + " ".join(RUN_ARGS))
    # 启动子进程运行主程序。
    try:
        # 透传脚本收集的运行参数。
        r = subprocess.run([exe_path] + RUN_ARGS)
    # Ctrl+C 中断主程序时安静退出。
    except KeyboardInterrupt:
        # Ctrl+C 已发送给子进程；直接安静退出，不打印 Python 栈回溯。
        sys.exit(130)
    # 以主程序退出码结束脚本。
    sys.exit(r.returncode)

# -------------------------- 参数解析 --------------------------
def parse_args(argv):
    """解析 build.py 自身选项并收集传给 RoboGo 的参数。

    Args:
        argv: 不含脚本名的命令行参数列表。

    Note:
        ``--release``、``--debug``、``--asan``、``--tsan``、``--no-run`` 和
        ``--verbose`` 由脚本消费；遇到 ``--`` 后其余全部存入 ``RUN_ARGS``。
        未识别的选项也追加到 ``RUN_ARGS``，以保持原有“脚本参数透传”行为。
        解析结果直接写入对应模块级全局变量，不返回新对象。
    """
    # 声明需要修改的模块级全局变量。
    global BUILD_TYPE, ENABLE_ASAN, ENABLE_TSAN, RUN_AFTER_BUILD, VERBOSE, RUN_ARGS
    # 参数游标从 0 开始。
    i = 0
    # 参数总数。
    n = len(argv)
    # 遍历全部参数。
    while i < n:
        # 取当前参数文本。
        a = argv[i]
        # 解析参数：Release 构建类型。
        if a == "--release":
            # 设置构建类型为 Release。
            BUILD_TYPE = "Release"
        # 解析参数：Debug 构建类型。
        elif a == "--debug":
            # 设置构建类型为 Debug。
            BUILD_TYPE = "Debug"
        # 解析参数：启用 ASan。
        elif a == "--asan":
            # 开启 ASan。
            ENABLE_ASAN = True
        # 解析参数：启用 TSan。
        elif a == "--tsan":
            # 开启 TSan。
            ENABLE_TSAN = True
        # 解析参数：只构建不运行。
        elif a == "--no-run":
            # 构建后不自动运行。
            RUN_AFTER_BUILD = False
        # 解析参数：详细输出。
        elif a == "--verbose":
            # 开启详细构建日志。
            VERBOSE = True
        # 解析参数：分隔符。
        elif a == "--":
            # -- 之后的所有参数透传给主程序。
            RUN_ARGS = argv[i + 1:]
            # 结束参数解析。
            break
        # 未识别的参数也透传给主程序。
        else:
            # 追加到运行参数列表。
            RUN_ARGS.append(a)
        # 游标前进一步。
        i += 1

# -------------------------- 主入口 --------------------------
def main():
    """执行参数解析、环境检查、CMake 配置、构建和可选运行的完整流程。

    Raises:
        SystemExit: 目录/平台/工具不满足、ASan 与 TSan 冲突或构建失败时退出；
            开启运行后由 run_target() 以应用退出码结束。
    """
    # 声明需要修改的全局变量。
    global ARCH, CMAKE_EXTRA_ARGS
    # 解析脚本自身命令行参数。
    parse_args(sys.argv[1:])

    # 空行美化输出。
    print()
    # 打印脚本标题。
    status("🤖", 34, "RoboGo Build & Run")
    # 空行美化输出。
    print()

    # 确认在项目根目录运行。
    if not (os.path.isfile("CMakeLists.txt") and os.path.isfile("CMakePresets.json")):
        # 缺少项目文件时终止。
        die("请在项目根目录（含 CMakeLists.txt / CMakePresets.json）运行本脚本。")

    # 探测并归一化当前 CPU 架构。
    ARCH = detect_arch()
    # 非 Linux 平台时终止/提示。
    if not sys.platform.startswith("linux"):
        # 非 Linux 平台直接报错退出。
        die(f"本脚本仅支持 Linux，当前系统: {sys.platform}")
    # 确认 CMake 与 Ninja 工具存在。
    ensure_tools()

    # ASan 与 TSan 不能同时启用。
    if ENABLE_ASAN and ENABLE_TSAN:
        # ASan 与 TSan 冲突时终止。
        die("ASan 与 TSan 不能同时开启。")

    # 打印平台信息。
    info(f"Platform: linux ({ARCH})")
    # 打印构建类型。
    info(f"Build type: {BUILD_TYPE}")
    # 打印构建后是否自动运行。
    info(f"Run after build: {RUN_AFTER_BUILD}")

    # 配置 Linux 编译器与依赖预检。
    configure_linux()

    # 开启 ASan 时追加编译与链接参数。
    if ENABLE_ASAN:
        # 提示 ASan 为实验性。
        warn("ASan 为实验性：依赖库需以 ASan 重新编译，否则可能链接/运行时报错。")
        # 追加 ASan 编译与链接标志。
        CMAKE_EXTRA_ARGS.extend([
            # 追加 ASan 编译选项。
            "-DCMAKE_CXX_FLAGS=-fsanitize=address -fno-omit-frame-pointer",
            # 追加 ASan 链接选项。
            "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address",
        # ASan 标志列表结束。
        ])
        # 设置 ASan 运行选项。
        os.environ["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=0"
    # 开启 TSan 时追加编译与链接参数。
    if ENABLE_TSAN:
        # 提示 TSan 为实验性。
        warn("TSan 为实验性。")
        # 追加 TSan 编译与链接标志。
        CMAKE_EXTRA_ARGS.extend([
            # 追加 TSan 编译选项。
            "-DCMAKE_CXX_FLAGS=-fsanitize=thread",
            # 追加 TSan 链接选项。
            "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread",
        # TSan 标志列表结束。
        ])

    # 设置 CMake 并行构建级别。
    os.environ["CMAKE_BUILD_PARALLEL_LEVEL"] = str(BUILD_JOBS)

    # 执行 CMake 配置。
    configure_cmake()
    # 构建目标。
    build_target()
    # 按需运行主程序。
    run_target()

# 直接运行脚本入口。
if __name__ == "__main__":
    # 直接运行脚本时进入主入口。
    main()
