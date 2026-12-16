#!/usr/bin/env python3
"""把 metrics JSONL 汇总为同口径的性能对比 JSON/Markdown。

读取应用产生的逐行 JSON 指标，丢弃可选的启动预热样本，为每个存在的指标
计算平均值、P95、P99 和最后一个有效值，并保留最后一条样本的累计计数器。
仅做离线统计，不启动应用、不修改输入文件；JSON 结果写到标准输出。
"""
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：命令行参数解析。
import argparse
# 标准库：JSON 读写。
import json
# 标准库：百分位计算。
import math
# 标准库：路径操作。
from pathlib import Path

# 离线汇总关注的性能指标字段列表。
METRICS = [
    # 帧率与延迟指标。
    "render_fps_1s", "display_fps_1s", "frame_ms", "main_cpu_ms", "present_wait_ms",
    # 其余耗时与分位指标。
    "ui_ms", "upload_ms", "convert_ms", "decode_ms", "frame_p95", "main_cpu_p95",
    # 更多耗时与分位指标。
    "upload_p95", "convert_p95", "decode_p95", "gpu_upload_ms", "gpu_render_ms",
# 指标列表结束。
]


# 计算升序样本的最近秩百分位数。
def percentile(values: list[float], percent: int) -> float:
    """按最近秩法计算升序样本的百分位数。

    Args:
        values: 同一指标的样本值；函数内部排序，不修改调用方列表。
        percent: 百分位（例如 95、99），按 0~100 的整数解释。

    Returns:
        对应位置的样本值；空列表返回 NaN，索引越界时夹到首尾。
    """
    # 空样本无法取百分位，NaN 由 JSON 输出侧作为非标准值保留给脚本判断。
    if not values:
        # 空列表返回 NaN。
        return math.nan
    # sorted 返回新列表，避免影响后续 last 等统计所依赖的原始顺序。
    values = sorted(values)
    # ceil(N*p/100)-1 是最近秩公式对应的 0 基下标。
    index = max(0, math.ceil(len(values) * percent / 100) - 1)
    # min 防止浮点边界使下标达到 len(values)。
    return values[min(index, len(values) - 1)]


# 命令行入口。
def main() -> int:
    """解析命令行、汇总 JSONL，并输出 JSON 与可选 Markdown。

    Returns:
        0 表示统计完成；参数非法时由 ``parser.error`` 以退出码 2 结束。

    Raises:
        OSError: 输入文件不可读或 Markdown 不可写时向上抛出。
        json.JSONDecodeError: 任一非空输入行不是合法 JSON 时向上抛出。
        KeyError/TypeError/ValueError: 指标字段无法转换为 float 时向上抛出。
    """
    # 创建参数解析器并绑定输入文件路径。
    parser = argparse.ArgumentParser(description=__doc__)
    # 必填位置参数：输入 JSONL 文件。
    parser.add_argument("jsonl", type=Path)
    # 丢弃前 N 条预热样本，默认 3。
    parser.add_argument("--warmup", type=int, default=3, help="丢弃前 N 条启动样本")
    # 可选输出 Markdown 报告路径。
    parser.add_argument("--markdown", type=Path)
    # 解析命令行参数。
    args = parser.parse_args()

    # 每个非空行是一条独立 JSON 样本，空行直接忽略。
    rows = [json.loads(line) for line in args.jsonl.read_text().splitlines() if line.strip()]
    # 在读取后校验预热条数；负值没有明确的切片语义，直接拒绝。
    if args.warmup < 0:
        # 预热条数为负直接报错。
        parser.error("--warmup 必须 >= 0")
    # 样本不足时保留全部行，避免 warmup 大于总数后得到空统计。
    stable = rows[args.warmup:] if len(rows) > args.warmup else rows
    # samples 是实际参与统计的行数，source 记录输入路径以便对比报告溯源。
    result: dict[str, object] = {"samples": len(stable), "source": str(args.jsonl)}
    # 逐个指标汇总统计。
    for key in METRICS:
        # 缺失字段和负值不参与数值统计；
        # 按行顺序过滤，因此 last 是最后一个有效样本而非排序后的最大值。
        values = [float(row[key]) for row in stable
                  # 过滤有效数值样本（非负）。
                  if key in row and float(row[key]) >= 0.0]
        # 无有效样本则跳过该指标。
        if not values:
            # 继续下一个指标。
            continue
        # 写入均值、P95、P99 与最后一个有效值。
        result[key] = {
            # 平均值。
            "mean": sum(values) / len(values),
            # P95。
            "p95": percentile(values, 95),
            # P99。
            "p99": percentile(values, 99),
            # 最后一个有效值。
            "last": values[-1],
        # 指标统计字典结束。
        }
    # 稳定窗口非空时记录累计计数器。
    if stable:
        # 累计计数器只取稳定窗口最后一条，不能对各帧计数求平均或求和。
        last = stable[-1]
        # 收集最后一条样本里的累计计数器。
        result["counters"] = {key: last.get(key) for key in [
            # 上传/丢帧/合并计数。
            "upload_skipped", "upload_submits", "preconvert_dropped", "dropped_frames", "mqtt_merged",
            # 背压与交换链字段。
            "mqtt_backpressure", "mqtt_stopped", "mqtt_queue_max", "swapchain_images",
            # 呈现模式与零拷贝状态。
            "present_mode", "zero_copy"]}

    # 标准输出始终输出完整 JSON，便于重定向为性能对比结果。
    text = json.dumps(result, ensure_ascii=False, indent=2) + "\n"
    # 输出完整 JSON 文本。
    print(text)
    # 如指定 Markdown 路径则同步写出表格。
    if args.markdown:
        # Markdown 只列出有数值样本的指标，P95/P99 与 JSON 使用同一算法。
        lines = ["| 指标 | 平均 | P95 | P99 |", "|---|---:|---:|---:|"]
        # 逐指标输出 Markdown 行。
        for key in METRICS:
            # 跳过没有数值样本的指标。
            if key not in result:
                # 继续下一个指标。
                continue
            # 取该指标的统计字典。
            item = result[key]
            # 追加一行表格。
            lines.append(f"| {key} | {item['mean']:.3f} | {item['p95']:.3f} | {item['p99']:.3f} |")
        # 写入 Markdown 文件。
        args.markdown.write_text("\n".join(lines) + "\n", encoding="utf-8")
    # 正常结束。
    return 0


# 直接以脚本运行时执行入口。
if __name__ == "__main__":
    # 将返回码作为进程退出码。
    raise SystemExit(main())
