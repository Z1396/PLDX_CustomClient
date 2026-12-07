#!/usr/bin/env python3
"""把现成 HEVC Annex-B 文件按 RM2027 图传协议分片并通过 UDP 发送。

用途：在**没有 HEVC 编码器**的环境里验证接收端的分片重组/解码链路。
本工具只做「文件 -> 帧切分 -> 8 字节大端头分片 -> UDP」，不编码。
随仓库附带的 FFmpeg 静态库未包含 HEVC 编码器；需要实时编码矩阵时，
请自行准备带 libx265 的 FFmpeg 构建，或先用 ffmpeg 生成 .h265 再喂给本工具。

协议头（大端，与 2027 V1.0.0 第 2 章一致）：
    u16 frame_id
    u16 shard_id
    u32 frame_total_bytes
单个 UDP 包默认负载 1392 字节（总包 ≤1400）。

用法：
    python3 tools/hevc_udp_sender.py --file assets/demo.h265 --fps 30 --duration 5
    python3 tools/hevc_udp_sender.py --file demo.h265 --host 127.0.0.1 --port 3334 --loop

统计以 JSON 输出，便于脚本断言。
"""
from __future__ import annotations

import argparse
import json
import socket
import struct
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

HEADER = struct.Struct(">HHI")
DEFAULT_SHARD_PAYLOAD = 1392


@dataclass
class Stats:
    frames_sent: int = 0
    packets_sent: int = 0
    bytes_sent: int = 0
    loops: int = 0
    errors: list[str] = field(default_factory=list)

    def as_dict(self) -> dict:
        return {
            "frames_sent": self.frames_sent,
            "packets_sent": self.packets_sent,
            "bytes_sent": self.bytes_sent,
            "loops": self.loops,
            "errors": self.errors[-10:],
        }


def split_annex_b(data: bytes) -> list[bytes]:
    """按 Annex-B 起始码切出 NAL 单元（保留起始码）。"""
    starts: list[int] = []
    i = 0
    n = len(data)
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1:
            starts.append(i)
            i += 3
        elif i + 4 <= n and data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 0 and data[i + 3] == 1:
            starts.append(i)
            i += 4
        else:
            i += 1
    if not starts:
        return []
    if starts[0] != 0:
        starts.insert(0, 0)
    nals: list[bytes] = []
    for idx, begin in enumerate(starts):
        end = starts[idx + 1] if idx + 1 < len(starts) else n
        if end > begin:
            nals.append(data[begin:end])
    return nals


def nal_type(nal: bytes) -> int | None:
    """返回 HEVC NAL type；不是 Annex-B 或长度不足时返回 None。"""
    if len(nal) < 5:
        return None
    start = 3 if nal[:3] == b"\x00\x00\x01" else 4 if nal[:4] == b"\x00\x00\x00\x01" else 0
    if start == 0 or len(nal) <= start:
        return None
    return (nal[start] >> 1) & 0x3F


def split_frames(data: bytes) -> list[bytes]:
    """把 Annex-B 码流按访问单元切帧。

    规则：参数集（32/33/34）与 AUD（35）归入下一帧；遇到新的 VCL NAL
    （type 0..9 或 16..21）且当前帧已含 VCL NAL 时开始新帧。
    无法识别时退化为「整个文件作为一帧」，保证工具仍可用于连通性测试。
    """
    nals = split_annex_b(data)
    if not nals:
        return [data] if data else []
    vcl_types = set(range(0, 10)) | set(range(16, 22))
    frames: list[bytearray] = []
    current = bytearray()
    current_has_vcl = False
    for nal in nals:
        t = nal_type(nal)
        is_vcl = t in vcl_types
        if is_vcl and current_has_vcl:
            frames.append(current)
            current = bytearray()
            current_has_vcl = False
        current += nal
        if is_vcl:
            current_has_vcl = True
    if current:
        frames.append(current)
    return [bytes(f) for f in frames]


def make_packets(frame: bytes, frame_id: int, shard_payload: int) -> list[bytes]:
    """把一帧切成分片包，返回 [8字节头 + 负载, ...]。"""
    if shard_payload <= 0:
        raise ValueError("shard_payload 必须为正数")
    total = len(frame)
    packets: list[bytes] = []
    shard_id = 0
    offset = 0
    while offset < total:
        chunk = frame[offset:offset + shard_payload]
        packets.append(HEADER.pack(frame_id & 0xFFFF, shard_id & 0xFFFF, total) + chunk)
        offset += len(chunk)
        shard_id += 1
    return packets


def run(args: argparse.Namespace) -> int:
    path = Path(args.file)
    if not path.exists():
        print(json.dumps({"error": f"文件不存在: {path}"}, ensure_ascii=False))
        return 2
    data = path.read_bytes()
    frames = split_frames(data)
    if not frames:
        print(json.dumps({"error": "未从文件中切出任何帧（不是 Annex-B 码流？）"}, ensure_ascii=False))
        return 2

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if args.src_port:
        sock.bind(("0.0.0.0", args.src_port))
    target = (args.host, args.port)
    stats = Stats()
    interval = 1.0 / args.fps if args.fps > 0 else 0.0
    start = time.monotonic()
    frame_id = 0
    try:
        while True:
            for frame in frames:
                if args.duration > 0 and time.monotonic() - start >= args.duration:
                    break
                for packet in make_packets(frame, frame_id, args.shard_payload):
                    sock.sendto(packet, target)
                    stats.packets_sent += 1
                    stats.bytes_sent += len(packet)
                stats.frames_sent += 1
                frame_id = (frame_id + 1) & 0xFFFF
                if interval:
                    time.sleep(interval)
            if args.duration > 0 and time.monotonic() - start >= args.duration:
                break
            if not args.loop:
                break
            stats.loops += 1
    finally:
        print(json.dumps({"event": "final", **stats.as_dict()}, ensure_ascii=False))
        sock.close()
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="HEVC 文件 -> RM2027 UDP 图传分片发送")
    parser.add_argument("--file", required=True, help="Annex-B HEVC 文件（.h265/.hevc）")
    parser.add_argument("--host", default="127.0.0.1", help="接收端地址")
    parser.add_argument("--port", type=int, default=3334, help="接收端 UDP 端口")
    parser.add_argument("--fps", type=float, default=30.0, help="发送帧率（0=不等待，全速）")
    parser.add_argument("--duration", type=float, default=0.0, help="持续秒数；0=播完一次即退出（配合 --loop 则需 duration）")
    parser.add_argument("--loop", action="store_true", help="循环发送；建议同时给 --duration")
    parser.add_argument("--shard-payload", type=int, default=DEFAULT_SHARD_PAYLOAD,
                        help="单包最大负载（默认 1392，含头 1400）")
    parser.add_argument("--src-port", type=int, default=0, help="绑定本地端口（0=随机）")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.loop and args.duration <= 0:
        print(json.dumps({"error": "--loop 必须配合 --duration（>0）使用，避免无限发送"}, ensure_ascii=False))
        return 2
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
