#!/usr/bin/env python3
"""HEVC UDP 发送工具测试：帧切分、分片头、真实回环发送。

不依赖真实 HEVC 编码器：用 Annex-B 起始码构造最小 NAL 序列，
只验证「文件 -> 帧 -> 分片 -> UDP」的协议层正确性。
"""
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：JSON 解析。
import json
# 标准库：UDP 套接字。
import socket
# 标准库：子进程调用。
import subprocess
# 标准库：模块搜索路径。
import sys
# 标准库：单元测试框架。
import unittest
# 标准库：路径操作。
from pathlib import Path

# 仓库根目录（tests 的上级）。
ROOT = Path(__file__).resolve().parent.parent
# 把 tools 目录加入模块搜索路径。
sys.path.insert(0, str(ROOT / "tools"))

# 导入被测的 HEVC UDP 发送工具。
import hevc_udp_sender as sender  # noqa: E402


# 构造最小 Annex-B NAL 单元（起始码 + 两字节头 + 负载）。
def annex_b(nal_type: int, payload: bytes = b"\x01\x02\x03") -> bytes:
    # 按 HEVC NAL 头格式拼接类型与固定层标识。
    header = bytes([(nal_type << 1) & 0x7E, 0x01])
    # 拼接 4 字节起始码、头部与负载。
    return b"\x00\x00\x00\x01" + header + payload


# 帧切分测试。
class FrameSplitTests(unittest.TestCase):
    # 验证 NAL 类型解析。
    def test_nal_type(self) -> None:
        # 4 字节起始码的 VPS 类型解析为 32。
        self.assertEqual(sender.nal_type(annex_b(32)), 32)
        # 3 字节起始码的 IDR 类型解析为 19。
        self.assertEqual(sender.nal_type(b"\x00\x00\x01" + bytes([(19 << 1) & 0x7E, 0x01])), 19)
        # 输入不足时返回 None。
        self.assertIsNone(sender.nal_type(b"\x00"))

    # 验证按访问单元切分帧。
    def test_split_frames_groups_aus(self) -> None:
        # VPS/SPS/PPS + IDR + 两个非 IDR 帧。
        data = (annex_b(32) + annex_b(33) + annex_b(34) + annex_b(19)
                # 连续拼接六个 NAL 单元（两帧）。
                + annex_b(1) + annex_b(1))
        # 调用被测切分函数。
        frames = sender.split_frames(data)
        # 应切出 3 帧。
        self.assertEqual(len(frames), 3)
        # 第一帧应包含 VPS。
        self.assertIn(annex_b(32), frames[0])
        # 第一帧应包含 IDR。
        self.assertIn(annex_b(19), frames[0])
        # 第一帧不应包含后续非 IDR 帧。
        self.assertNotIn(annex_b(1), frames[0])
        # 第二帧应为单个非 IDR 单元。
        self.assertEqual(frames[1], annex_b(1))
        # 第三帧同样为单个非 IDR 单元。
        self.assertEqual(frames[2], annex_b(1))

    # 无起始码时回退为整段单帧。
    def test_split_frames_without_start_code_falls_back(self) -> None:
        # 非 Annex-B 原始字节。
        raw = b"not-an-annex-b-stream"
        # 应原样返回单元素列表。
        self.assertEqual(sender.split_frames(raw), [raw])

    # 验证分片头与分片划分。
    def test_make_packets_header_and_shards(self) -> None:
        # 3072 字节
        frame = bytes(range(256)) * 12
        # 构造 3072 字节帧，按 1392 字节分片。
        packets = sender.make_packets(frame, 7, 1392)
        # 应分为 3 片。
        self.assertEqual(len(packets), 3)
        # 用于重组验证的缓冲。
        reassembled = bytearray()
        # 逐片解包头部并校验。
        for shard_id, packet in enumerate(packets):
            # 解析 8 字节大端分片头。
            frame_id, got_shard, total = sender.HEADER.unpack(packet[:8])
            # 帧号应为 7。
            self.assertEqual(frame_id, 7)
            # 分片序号应与枚举一致。
            self.assertEqual(got_shard, shard_id)
            # 总长度应为帧长。
            self.assertEqual(total, len(frame))
            # 单包不超过 1400 字节（含 8 字节头）。
            self.assertLessEqual(len(packet), 1400)
            # 追加分片负载。
            reassembled += packet[8:]
        # 重组结果应与原帧一致。
        self.assertEqual(bytes(reassembled), frame)


# UDP 回环发送测试。
class UdpSendTests(unittest.TestCase):
    # 验证完整回环收发。
    def test_loopback_roundtrip(self) -> None:
        # 准备临时 .h265：2 帧。
        tmp = ROOT / "tests" / "results" / "tmp_sender.h265"
        # 创建临时目录。
        tmp.parent.mkdir(parents=True, exist_ok=True)
        # 写入 2 帧最小 .h265 样本。
        tmp.write_bytes(annex_b(32) + annex_b(33) + annex_b(34) + annex_b(19) + annex_b(1))

        # 创建 UDP 套接字。
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 绑定本地随机端口。
        sock.bind(("127.0.0.1", 0))
        # 取得实际端口。
        port = sock.getsockname()[1]
        # 设置 2 秒接收超时。
        sock.settimeout(2.0)
        # 保证异常时关闭套接字与清理文件。
        try:
            # 以子进程运行发送工具。
            proc = subprocess.run(
                # 命令行参数：输入文件、主机、端口与帧间隔。
                [sys.executable, str(ROOT / "tools" / "hevc_udp_sender.py"),
                 # 参数续行：视频文件与目标地址。
                 "--file", str(tmp), "--host", "127.0.0.1", "--port", str(port),
                 # 参数续行：目标端口与不限帧率。
                 "--fps", "0"],
                # 捕获输出并设置 15 秒超时。
                cwd=ROOT, capture_output=True, text=True, timeout=15)
            # 发送进程应以 0 退出。
            self.assertEqual(proc.returncode, 0, proc.stderr)
            # 解析最后一行 JSON 统计。
            stats = json.loads(proc.stdout.strip().splitlines()[-1])
            # 应发送 2 帧。
            self.assertEqual(stats["frames_sent"], 2)
            # 至少发送 2 个分片包。
            self.assertGreaterEqual(stats["packets_sent"], 2)

            # 收集回环收到的帧与总长度。
            frames: dict[int, bytearray] = {}
            # 帧号 -> 声明总长度。
            totals: dict[int, int] = {}
            # 持续接收直到超时。
            while True:
                # 尝试接收一个数据报。
                try:
                    # 解包 8 字节头。
                    packet, _ = sock.recvfrom(65535)
                # 超时表示发送结束。
                except socket.timeout:
                    # 退出接收循环。
                    break
                # 解析帧号、分片序号与总长。
                frame_id, shard_id, total = sender.HEADER.unpack(packet[:8])
                # 按帧号拼接负载。
                frames.setdefault(frame_id, bytearray()).extend(packet[8:])
                # 记录该帧总长。
                totals[frame_id] = total
            # 应收到帧号 0 和 1。
            self.assertEqual(sorted(frames), [0, 1])
            # 校验每帧重组长度与声明一致。
            for frame_id, data in frames.items():
                # 逐帧比较长度。
                self.assertEqual(len(data), totals[frame_id])
        # 清理套接字与临时文件。
        finally:
            # 关闭套接字。
            sock.close()
            # 删除临时 .h265 文件。
            tmp.unlink(missing_ok=True)


# 测试入口。
if __name__ == "__main__":
    # 运行 unittest。
    unittest.main()
