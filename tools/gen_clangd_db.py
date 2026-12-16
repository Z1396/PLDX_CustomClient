#!/usr/bin/env python3
"""为 clangd 生成裁剪版 compile_commands.json。

CMake 导出的数据库包含所有目标：
- 同一个 src/*.cpp 会被 RoboGo、SDK 静态库、SDK 共享库、测试重复编译多次；
- 还包括 protobuf/abseil/boost/imgui 等第三方 TU。
clangd 默认把每条记录都拿去建索引，导致索引很久建不完、跨文件跳转变慢。
本脚本按文件去重，只保留一方源码（src/include/tests/sdk/gen），并优先保留
RoboGo 主目标的编译参数，输出到 <build>/clangd/compile_commands.json。

用法（正常由 CMake 的 clangd_db 目标调用）：
    python3 tools/gen_clangd_db.py <源码根> <原 compile_commands.json> <输出目录>
"""

# 启用延迟注解求值，避免前向引用问题。
from __future__ import annotations

# 标准库：JSON 读写。
import json
# 标准库：命令行参数。
import sys
# 标准库：跨平台路径操作。
from pathlib import Path

# 允许保留的仓库相对路径前缀（只索引一方源码）。
KEEP_PREFIXES = ("src/", "include/", "tests/", "sdk/", "gen/")

# 同一个文件被多个目标编译时，优先用主程序的编译参数（宏/包含路径最完整）。
TARGET_PRIORITY = (
    # RoboGo 主程序优先级最高。
    ("CMakeFiles/RoboGo.dir", 4),
    # RoboGo 测试目标次之。
    ("CMakeFiles/RoboGoTests.dir", 3),
    # 独立视频接收测试。
    ("CMakeFiles/VideoReceiverTests.dir", 2),
    # 独立视频统计测试。
    ("CMakeFiles/VideoStatsTests.dir", 2),
    # SDK 目标。
    ("CMakeFiles/rm2027_sdk.dir", 2),
    # C 接口目标。
    ("CMakeFiles/rm2027_c.dir", 1),
# 优先级表结束。
)


# 返回编译记录所属目标的优先级分数，未列出返回 0。
def priority(entry: dict) -> int:
    """评估一条编译记录所属目标的优先级别。

    Args:
        entry: CMake 导出的单个 compile_commands 记录。

    Returns:
        目标优先级分数，数值越大越优先；未列出的目标返回 0。
    """
    # output 通常包含 CMakeFiles/<target>.dir，可据此识别编译目标。
    output = entry.get("output", "")
    # 按目标标记匹配优先级表。
    for marker, score in TARGET_PRIORITY:
        # 输出路径中出现目标标记即命中。
        if marker in output:
            # 返回命中目标的优先级分数。
            return score
    # 未匹配任何已知目标返回最低优先级。
    return 0


# 入口：过滤、去重并写出 clangd 专用编译数据库。
def main() -> int:
    """筛选、去重并写出 clangd 专用编译数据库。

    命令行参数依次为源码根目录、原始 compile_commands.json、输出目录。

    Returns:
        0 表示正常结束或按预期跳过（参数个数错误返回 2）；源数据库缺失、
        不可读或 JSON 非法时也以 0 结束，避免 CMake 因辅助索引步骤失败。

    Raises:
        OSError: 创建输出目录或写入结果失败时向上抛出，让构建系统暴露问题。
    """
    # 必须恰好传入三个路径；错误时打印模块用法。
    if len(sys.argv) != 4:
        # 参数个数错误：打印用法并返回错误码 2。
        print(__doc__, file=sys.stderr)
        # 返回 2 表示参数错误。
        return 2
    # 源码根转绝对路径，便于把记录中的绝对文件名转成仓库相对路径。
    source_root = Path(sys.argv[1]).resolve()
    # 原始编译数据库路径。
    database = Path(sys.argv[2])
    # 输出目录路径。
    output_dir = Path(sys.argv[3])

    # 尚未 configure 时没有编译数据库；clangd 索引可以等下一次构建再生成。
    if not database.is_file():
        # 源数据库缺失时打印跳过提示。
        print(f"跳过：{database} 不存在（先执行一次 cmake 配置）", file=sys.stderr)
        # 缺少数据库不阻断主构建，返回 0。
        return 0

    # 读取并解析完整 JSON 数组。
    try:
        # 读取 CMake 导出的完整 JSON 数组。
        entries = json.loads(database.read_text(encoding="utf-8"))
    # 读取或解析失败时跳过而非抛出。
    except (OSError, json.JSONDecodeError) as exc:
        # 数据库正在重写或内容损坏时不阻断主构建。
        print(f"跳过：无法读取 {database}: {exc}", file=sys.stderr)
        # 返回 0 避免辅助步骤导致构建失败。
        return 0

    # key 为仓库相对路径，value 为（优先级，原始记录）。
    kept: dict[str, tuple[int, dict]] = {}
    # 遍历所有编译记录，筛选一方源码。
    for entry in entries:
        # file 可能是相对路径，统一基于当前工作目录解析为绝对路径。
        file_path = Path(entry.get("file", "")).resolve()
        # 把记录中的文件路径解析为绝对路径。
        try:
            # 尝试转换为源码根相对路径。
            relative = file_path.relative_to(source_root).as_posix()
        # 不在源码根内的第三方文件直接跳过。
        except ValueError:
            # 第三方源码或源码根之外的文件不进入精简数据库。
            continue
        # 只保留主程序、测试、SDK 与生成代码等一方源码。
        if not relative.startswith(KEEP_PREFIXES):
            # 前缀不在白名单内则丢弃。
            continue
        # 计算该记录所属目标的优先级。
        score = priority(entry)
        # 获取该文件已保留的记录。
        previous = kept.get(relative)
        # 同一源文件被多个目标编译时，仅在新记录优先级更高时替换。
        if previous is None or score > previous[0]:
            # 仅当新记录优先级更高时替换。
            kept[relative] = (score, entry)

    # 确保 <build>/clangd 目录存在，再写 compile_commands.json。
    output_dir.mkdir(parents=True, exist_ok=True)
    # 输出文件路径为 <输出目录>/compile_commands.json。
    output_path = output_dir / "compile_commands.json"
    # 保持记录对象不变，只按 dict 插入顺序输出每个文件的最佳记录。
    text = json.dumps([entry for _, entry in kept.values()], indent=2, ensure_ascii=False)
    # 内容未变化时不重写，避免触发 clangd 无意义的重新索引。
    if not output_path.is_file() or output_path.read_text(encoding="utf-8") != text:
        # 内容有变化时写入文件。
        output_path.write_text(text, encoding="utf-8")
        # 打印过滤前后记录数便于观测。
        print(f"clangd 数据库：{len(entries)} -> {len(kept)} 条 ({output_path})")
    # 正常结束。
    return 0


# 直接以脚本运行时执行入口。
if __name__ == "__main__":
    # 将返回码作为进程退出码。
    raise SystemExit(main())
