#!/usr/bin/env python3
"""HEVC UDP 发送工具测试：帧切分、分片头、真实回环发送。

不依赖真实 HEVC 编码器：用 Annex-B 起始码构造最小 NAL 序列，
只验证「文件 -> 帧 -> 分片 -> UDP」的协议层正确性。
"""
from __future__ import annotations

import json
import socket
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import hevc_udp_sender as sender  # noqa: E402


def annex_b(nal_type: int, payload: bytes = b"\x01\x02\x03") -> bytes:
    header = bytes([(nal_type << 1) & 0x7E, 0x01])
    return b"\x00\x00\x00\x01" + header + payload


class FrameSplitTests(unittest.TestCase):
    def test_nal_type(self) -> None:
        self.assertEqual(sender.nal_type(annex_b(32)), 32)
        self.assertEqual(sender.nal_type(b"\x00\x00\x01" + bytes([(19 << 1) & 0x7E, 0x01])), 19)
        self.assertIsNone(sender.nal_type(b"\x00"))

    def test_split_frames_groups_aus(self) -> None:
        # VPS/SPS/PPS + IDR + 两个非 IDR 帧。
        data = (annex_b(32) + annex_b(33) + annex_b(34) + annex_b(19)
                + annex_b(1) + annex_b(1))
        frames = sender.split_frames(data)
        self.assertEqual(len(frames), 3)
        self.assertIn(annex_b(32), frames[0])
        self.assertIn(annex_b(19), frames[0])
        self.assertNotIn(annex_b(1), frames[0])
        self.assertEqual(frames[1], annex_b(1))
        self.assertEqual(frames[2], annex_b(1))

    def test_split_frames_without_start_code_falls_back(self) -> None:
        raw = b"not-an-annex-b-stream"
        self.assertEqual(sender.split_frames(raw), [raw])

    def test_make_packets_header_and_shards(self) -> None:
        # 3072 字节
        frame = bytes(range(256)) * 12
        packets = sender.make_packets(frame, 7, 1392)
        self.assertEqual(len(packets), 3)
        reassembled = bytearray()
        for shard_id, packet in enumerate(packets):
            frame_id, got_shard, total = sender.HEADER.unpack(packet[:8])
            self.assertEqual(frame_id, 7)
            self.assertEqual(got_shard, shard_id)
            self.assertEqual(total, len(frame))
            self.assertLessEqual(len(packet), 1400)
            reassembled += packet[8:]
        self.assertEqual(bytes(reassembled), frame)


class UdpSendTests(unittest.TestCase):
    def test_loopback_roundtrip(self) -> None:
        # 准备临时 .h265：2 帧。
        tmp = ROOT / "tests" / "results" / "tmp_sender.h265"
        tmp.parent.mkdir(parents=True, exist_ok=True)
        tmp.write_bytes(annex_b(32) + annex_b(33) + annex_b(34) + annex_b(19) + annex_b(1))

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.settimeout(2.0)
        try:
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "hevc_udp_sender.py"),
                 "--file", str(tmp), "--host", "127.0.0.1", "--port", str(port),
                 "--fps", "0"],
                cwd=ROOT, capture_output=True, text=True, timeout=15)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            stats = json.loads(proc.stdout.strip().splitlines()[-1])
            self.assertEqual(stats["frames_sent"], 2)
            self.assertGreaterEqual(stats["packets_sent"], 2)

            frames: dict[int, bytearray] = {}
            totals: dict[int, int] = {}
            while True:
                try:
                    packet, _ = sock.recvfrom(65535)
                except socket.timeout:
                    break
                frame_id, shard_id, total = sender.HEADER.unpack(packet[:8])
                frames.setdefault(frame_id, bytearray()).extend(packet[8:])
                totals[frame_id] = total
            self.assertEqual(sorted(frames), [0, 1])
            for frame_id, data in frames.items():
                self.assertEqual(len(data), totals[frame_id])
        finally:
            sock.close()
            tmp.unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
