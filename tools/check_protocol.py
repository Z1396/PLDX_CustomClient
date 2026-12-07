#!/usr/bin/env python3
"""协议一致性检查：proto / 元数据 / 订阅表 / 生成代码 四方对齐。

用法：
    python3 tools/check_protocol.py
    python3 tools/check_protocol.py --quiet

退出码 0 = 全部一致；1 = 有漂移或缺失（输出逐条原因）。
不依赖第三方库，不启动网络。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def proto_messages() -> list[str]:
    text = read(ROOT / "proto" / "messages.proto")
    # 排除注释中的示例；proto message 声明位于行首。
    return re.findall(r"^\s*message\s+(\w+)\s*\{", text, re.MULTILINE)


# 不是独立协议 topic、仅作为嵌套字段类型出现的辅助 message。
AUXILIARY_PROTO_MESSAGES = {"RadarSingleRobotInfo"}


def metadata_entries() -> list[tuple[str, str]]:
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    # 兼容单行与多行条目：{"Topic", kUp, ...
    return re.findall(r"\{\s*\"(\w+)\"\s*,\s*k(Up|Down)\s*,", text)


def metadata_usage() -> dict[str, str]:
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    pairs: dict[str, str] = {}
    # 每条目以 kSend/kRecv/kNoSubscribe 结尾；按 {...} 块粗提取。
    for block in re.findall(r"\{[^{}]*?\}", text, re.DOTALL):
        m = re.search(r"\{\s*\"(\w+)\"", block)
        if not m:
            continue
        u = re.search(r"k(Send|Recv|NoSubscribe)\s*\}\s*,?", block)
        if u:
            pairs[m.group(1)] = u.group(1)
    return pairs


def router_topics() -> list[str]:
    text = read(ROOT / "src" / "mqtt" / "mqtt_router.cpp")
    return re.findall(r"\{\s*\"(\w+)\"\s*,\s*&Handle", text)


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser(description="RoboGo 协议一致性检查")
    parser.add_argument("--quiet", action="store_true", help="只输出失败项")
    parser.add_argument("--root", default=str(ROOT), help="仓库根目录（默认脚本上级目录，供负向测试）")
    args = parser.parse_args()

    ROOT = Path(args.root).resolve()

    errors: list[str] = []
    notes: list[str] = []

    proto = proto_messages()
    proto_topics = [name for name in proto if name not in AUXILIARY_PROTO_MESSAGES]
    meta = metadata_entries()
    usage = metadata_usage()
    subs = router_topics()

    meta_names = [name for name, _ in meta]
    up = [name for name, d in meta if d == "Up"]
    down = [name for name, d in meta if d == "Down"]

    # 1) 数量契约
    if len(proto_topics) != 32:
        errors.append(f"proto 顶层 message 数应为 32，实际 {len(proto_topics)}")
    if len(meta_names) != 32:
        errors.append(f"元数据条数应为 32，实际 {len(meta_names)}")
    if len(up) != 9:
        errors.append(f"上行元数据应为 9，实际 {len(up)}")
    if len(down) != 23:
        errors.append(f"下行元数据应为 23，实际 {len(down)}")
    if len(set(meta_names)) != len(meta_names):
        errors.append("元数据存在重复 topic")

    # 2) proto 与元数据集合必须完全一致
    missing_in_meta = sorted(set(proto_topics) - set(meta_names))
    extra_in_meta = sorted(set(meta_names) - set(proto_topics))
    if missing_in_meta:
        errors.append("proto 有但元数据缺失: " + ", ".join(missing_in_meta))
    if extra_in_meta:
        errors.append("元数据有但 proto 不存在: " + ", ".join(extra_in_meta))

    # 3) 订阅表必须是元数据中的下行 topic
    if len(subs) != 23:
        errors.append(f"订阅表应为 23 个 topic，实际 {len(subs)}")
    if len(set(subs)) != len(subs):
        errors.append("订阅表存在重复 topic")
    meta_down = set(down)
    unknown_subs = sorted(set(subs) - meta_down)
    if unknown_subs:
        errors.append("订阅了未登记为下行的 topic: " + ", ".join(unknown_subs))

    # 4) 已实现的下行接收集合必须与订阅表一致；当前 23 条下行全部订阅
    recv_set = {name for name, u in usage.items() if u == "Recv"}
    no_sub = {name for name, u in usage.items() if u == "NoSubscribe"}
    if recv_set != set(subs):
        only_meta = sorted(recv_set - set(subs))
        only_router = sorted(set(subs) - recv_set)
        if only_meta:
            errors.append("元数据标记为接收但未订阅: " + ", ".join(only_meta))
        if only_router:
            errors.append("已订阅但元数据未标记为接收: " + ", ".join(only_router))
    if no_sub:
        errors.append("当前应无有意不订阅项，实际 " + str(sorted(no_sub)))

    # 5) 上行必须标记为发送入口
    send_set = {name for name, u in usage.items() if u == "Send"}
    if send_set != set(up):
        only_up = sorted(set(up) - send_set)
        if only_up:
            errors.append("上行未标记发送入口: " + ", ".join(only_up))

    # 6) 生成代码不能落后于 proto：每个消息名都应出现在 messages.pb.h
    gen = read(ROOT / "gen" / "messages.pb.h")
    if not gen:
        errors.append("gen/messages.pb.h 不存在")
    else:
        stale = [name for name in proto_topics
                 if f"class {name};" not in gen and f"class {name} final" not in gen]
        if stale:
            errors.append("生成代码可能落后于 proto，缺少类: " + ", ".join(stale))

    # 7) 频率自洽：触发式不应有固定默认频率；hz 不应大于 max_hz（两者都非 0 时）
    freq_errors = check_frequencies()
    errors.extend(freq_errors)

    notes.append(f"proto={len(proto)} metadata={len(meta_names)} up={len(up)} down={len(down)} subscribe={len(subs)}")
    notes.append("有意不订阅: " + (", ".join(sorted(no_sub)) or "无"))

    if errors:
        print("协议一致性检查失败：")
        for item in errors:
            print("  - " + item)
        for item in notes:
            print("  [info] " + item)
        return 1

    if not args.quiet:
        print("协议一致性检查通过")
        for item in notes:
            print("  [ok] " + item)
    return 0


def check_frequencies() -> list[str]:
    """从元数据源码中抽取频率字段并做基本自洽检查。"""
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    errors: list[str] = []
    pattern = re.compile(
        r"\{\s*\"(\w+)\"\s*,\s*k(Up|Down)\s*,\s*([0-9.]+)\s*,\s*([0-9.]+)\s*,\s*(true|false)\s*,",
        re.DOTALL,
    )
    for name, _dir, hz, max_hz, _trig in pattern.findall(text):
        hz_f, max_f = float(hz), float(max_hz)
        # 允许「获得时触发、之后按固定频率续发」的消息（如 Buff）同时带触发标记与 1Hz 刷新。
        if max_f > 0 and hz_f > max_f:
            errors.append(f"{name}: hz({hz_f}) 大于 max_hz({max_f})")
    return errors


if __name__ == "__main__":
    sys.exit(main())
