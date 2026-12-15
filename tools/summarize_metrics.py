#!/usr/bin/env python3
"""把 metrics JSONL 汇总为同口径的性能对比 JSON/Markdown。"""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path

METRICS = [
    "render_fps_1s", "display_fps_1s", "frame_ms", "main_cpu_ms", "present_wait_ms",
    "ui_ms", "upload_ms", "convert_ms", "decode_ms", "frame_p95", "main_cpu_p95",
    "upload_p95", "convert_p95", "decode_p95", "gpu_upload_ms", "gpu_render_ms",
]


def percentile(values: list[float], percent: int) -> float:
    if not values:
        return math.nan
    values = sorted(values)
    index = max(0, math.ceil(len(values) * percent / 100) - 1)
    return values[min(index, len(values) - 1)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path)
    parser.add_argument("--warmup", type=int, default=3, help="丢弃前 N 条启动样本")
    parser.add_argument("--markdown", type=Path)
    args = parser.parse_args()

    rows = [json.loads(line) for line in args.jsonl.read_text().splitlines() if line.strip()]
    if args.warmup < 0:
        parser.error("--warmup 必须 >= 0")
    stable = rows[args.warmup:] if len(rows) > args.warmup else rows
    result: dict[str, object] = {"samples": len(stable), "source": str(args.jsonl)}
    for key in METRICS:
        values = [float(row[key]) for row in stable
                  if key in row and float(row[key]) >= 0.0]
        if not values:
            continue
        result[key] = {
            "mean": sum(values) / len(values),
            "p95": percentile(values, 95),
            "p99": percentile(values, 99),
            "last": values[-1],
        }
    if stable:
        last = stable[-1]
        result["counters"] = {key: last.get(key) for key in [
            "upload_skipped", "upload_submits", "preconvert_dropped", "dropped_frames", "mqtt_merged",
            "mqtt_backpressure", "mqtt_stopped", "mqtt_queue_max", "swapchain_images",
            "present_mode", "zero_copy"]}

    text = json.dumps(result, ensure_ascii=False, indent=2) + "\n"
    print(text)
    if args.markdown:
        lines = ["| 指标 | 平均 | P95 | P99 |", "|---|---:|---:|---:|"]
        for key in METRICS:
            if key not in result:
                continue
            item = result[key]
            lines.append(f"| {key} | {item['mean']:.3f} | {item['p95']:.3f} | {item['p99']:.3f} |")
        args.markdown.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
