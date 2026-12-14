#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""SDK Python 接口集成测试。

启动 tools/mock_rm_server.py（空闲端口），通过 ctypes 调用 librm2027_c：
- 接收至少一条 GameStatus；
- 发送 DartCommand / CommonCommand，并确认服务端产生回推消息；
- 视频接收器经 UDP 分片解出一帧 RGBA（需要 numpy；未安装时跳过该用例）。
端口与日志均隔离，重复执行不残留进程。
"""

from __future__ import annotations

import socket
import struct
import subprocess
import sys
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "sdk" / "python"))

import rm2027_sdk  # noqa: E402  (需要先设置 sys.path)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def free_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def send_video_sample(port: int, sample_path: Path, repeats: int = 10) -> None:
    """把完整 HEVC 样本按 8 字节大端分片头发送到本机 UDP 端口。"""
    sample = sample_path.read_bytes()
    header_total = len(sample)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        for frame_id in range(1, repeats + 1):
            for shard_id, offset in enumerate(range(0, len(sample), 1392)):
                chunk = sample[offset:offset + 1392]
                header = struct.pack(">HHI", frame_id, shard_id, header_total)
                sock.sendto(header + chunk, ("127.0.0.1", port))
            time.sleep(0.03)


def port_open(port: int, timeout: float = 0.2) -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout)
        return sock.connect_ex(("127.0.0.1", port)) == 0


def wait_until(predicate, timeout: float, interval: float = 0.05) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return False


class SdkPythonTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        # 确认共享库可加载，否则给出明确失败信息。
        rm2027_sdk.load_library()

    def test_message_roundtrip_with_mock_server(self) -> None:
        port = free_port()

        mock_proc = subprocess.Popen(
            [sys.executable, str(ROOT / "tools" / "mock_rm_server.py"),
             "--port", str(port), "--robot-id", "3", "--no-custom-byte"],
            cwd=str(ROOT), stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
            stderr=subprocess.STDOUT)
        self.addCleanup(self._stop_process, mock_proc)
        self.assertTrue(wait_until(lambda: port_open(port), 10.0),
                        "mock broker 未在 10s 内监听")

        client = rm2027_sdk.Client("127.0.0.1", port, client_id="sdk-py-test")
        self.addCleanup(client.close)

        received = []
        game_status_seen = threading.Event()

        def on_message(topic: str, data: dict) -> None:
            received.append((topic, data))
            if topic == "GameStatus":
                game_status_seen.set()

        client.on_message(on_message)
        client.start()

        self.assertTrue(game_status_seen.wait(15.0), "15s 内未收到 GameStatus")
        games = [data for topic, data in received if topic == "GameStatus"]
        self.assertTrue(games)
        self.assertIn("current_stage", games[0])
        self.assertIn("red_score", games[0])
        self.assertGreaterEqual(client.message_count, 1)
        self.assertTrue(client.message_name)
        self.assertTrue(client.message_fields_json.startswith("{"))

        # 发送两条上行指令；服务端会回推 GlobalLogisticsStatus / Event 等。
        client.send("CommonCommand", {"cmd_type": 1, "param": 10})
        client.send("DartCommand", {"target_id": 1, "open": True, "launch_confirm": True})

        # 条件轮询：等待至少又收到一条下行（mock 对 DartCommand 有事件回执）。
        baseline = client.message_count
        self.assertTrue(
            wait_until(lambda: client.message_count > baseline, 10.0),
            "发送后 10s 内未收到新的下行消息")
        self.assertTrue(client.last_error == "", "意外错误: " + client.last_error)

        client.stop()
        # 可重复停止
        client.stop()
        self.assertEqual(client.callback_errors, [], f"回调异常: {client.callback_errors}")

    def test_video_receiver_reads_frame(self) -> None:
        try:
            import numpy  # noqa: F401
        except ImportError:
            self.skipTest("numpy 未安装，跳过视频拉帧测试")

        sample_path = ROOT / "tests" / "data" / "sdk_video_320x180.h265"
        self.assertTrue(sample_path.exists(), f"缺少视频测试样本: {sample_path}")

        port = free_udp_port()
        receiver = rm2027_sdk.VideoReceiver(bind="127.0.0.1", port=port, codec="hevc")
        self.addCleanup(receiver.close)
        receiver.start()

        sender = threading.Thread(target=send_video_sample,
                                  args=(port, sample_path), daemon=True)
        sender.start()

        frame = receiver.read_frame(timeout=8.0)
        sender.join(timeout=2.0)
        self.assertEqual(frame.shape, (180, 320, 4))
        self.assertEqual(frame.dtype.name, "uint8")
        self.assertGreater(int(frame.max()), 0)
        self.assertGreater(len(set(frame[..., 0].reshape(-1).tolist())), 8)
        self.assertGreater(receiver.frame_count, 0)
        self.assertEqual(receiver.last_error, "")

        receiver.stop()
        # 可重复停止
        receiver.stop()

    @staticmethod
    def _stop_process(proc: subprocess.Popen) -> None:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        if proc.stdin is not None:
            try:
                proc.stdin.close()
            except OSError:
                pass


if __name__ == "__main__":
    unittest.main()
