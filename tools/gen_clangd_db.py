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

from __future__ import annotations

import json
import sys
from pathlib import Path

KEEP_PREFIXES = ("src/", "include/", "tests/", "sdk/", "gen/")

# 同一个文件被多个目标编译时，优先用主程序的编译参数（宏/包含路径最完整）。
TARGET_PRIORITY = (
    ("CMakeFiles/RoboGo.dir", 4),
    ("CMakeFiles/RoboGoTests.dir", 3),
    ("CMakeFiles/VideoReceiverTests.dir", 2),
    ("CMakeFiles/VideoStatsTests.dir", 2),
    ("CMakeFiles/rm2027_sdk.dir", 2),
    ("CMakeFiles/rm2027_c.dir", 1),
)


def priority(entry: dict) -> int:
    output = entry.get("output", "")
    for marker, score in TARGET_PRIORITY:
        if marker in output:
            return score
    return 0


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    source_root = Path(sys.argv[1]).resolve()
    database = Path(sys.argv[2])
    output_dir = Path(sys.argv[3])

    if not database.is_file():
        print(f"跳过：{database} 不存在（先执行一次 cmake 配置）", file=sys.stderr)
        return 0

    try:
        entries = json.loads(database.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        print(f"跳过：无法读取 {database}: {exc}", file=sys.stderr)
        return 0

    kept: dict[str, tuple[int, dict]] = {}
    for entry in entries:
        file_path = Path(entry.get("file", "")).resolve()
        try:
            relative = file_path.relative_to(source_root).as_posix()
        except ValueError:
            continue
        if not relative.startswith(KEEP_PREFIXES):
            continue
        score = priority(entry)
        previous = kept.get(relative)
        if previous is None or score > previous[0]:
            kept[relative] = (score, entry)

    output_dir.mkdir(parents=True, exist_ok=True)
    output_path = output_dir / "compile_commands.json"
    text = json.dumps([entry for _, entry in kept.values()], indent=2, ensure_ascii=False)
    if not output_path.is_file() or output_path.read_text(encoding="utf-8") != text:
        output_path.write_text(text, encoding="utf-8")
        print(f"clangd 数据库：{len(entries)} -> {len(kept)} 条 ({output_path})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
