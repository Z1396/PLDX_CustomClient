#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""SDK Python 接口集成测试。

启动 tools/mock_rm_server.py（空闲端口），通过 ctypes 调用 librm2027_c：
- 接收至少一条 GameStatus；
- 发送 DartCommand / CommonCommand，并确认服务端产生回推消息；
- 视频接收器经 UDP 分片解出一帧 RGBA（需要 numpy；未安装时跳过该用例）。
端口与日志均隔离，重复执行不残留进程。
"""

# 启用延迟注解求值。
from __future__ import annotations

# 标准库：套接字。
import socket
# 标准库：二进制打包。
import struct
# 标准库：启动子进程。
import subprocess
# 标准库：解释器路径。
import sys
# 标准库：后台发送线程。
import threading
# 标准库：时间控制。
import time
# 标准库：单元测试框架。
import unittest
# 标准库：路径操作。
from pathlib import Path

# 仓库根目录。
ROOT = Path(__file__).resolve().parent.parent
# 将 SDK 的 Python 包目录加入模块搜索路径。
sys.path.insert(0, str(ROOT / "sdk" / "python"))

# 导入被测 Python SDK。
import rm2027_sdk  # noqa: E402  (需要先设置 sys.path)


# 分配空闲 TCP 端口供 mock broker 使用。
def free_port() -> int:
    # 临时套接字绑定端口 0。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        # 绑定回环地址的临时端口获取可用端口号。
        sock.bind(("127.0.0.1", 0))
        # 返回内核分配的端口。
        return int(sock.getsockname()[1])


# 分配空闲 UDP 端口供视频接收器使用。
def free_udp_port() -> int:
    # 临时 UDP 套接字绑定端口 0。
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        # 绑定回环地址的临时端口用于视频测试。
        sock.bind(("127.0.0.1", 0))
        # 返回内核分配的端口。
        return int(sock.getsockname()[1])


# 把完整 HEVC 样本按 8 字节大端头循环发送到本机 UDP 端口。
def send_video_sample(port: int, sample_path: Path, repeats: int = 10) -> None:
    """把完整 HEVC 样本按 8 字节大端分片头发送到本机 UDP 端口。"""
    # 读取完整样本字节。
    sample = sample_path.read_bytes()
    # 整帧长度写入每个分片头。
    header_total = len(sample)
    # 创建用于发送的 UDP 套接字。
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        # 循环发送 repeats 帧。
        for frame_id in range(1, repeats + 1):
            # 按 1392 字节切分并编号。
            for shard_id, offset in enumerate(range(0, len(sample), 1392)):
                # 取出当前分片负载。
                chunk = sample[offset:offset + 1392]
                # 打包分片头：帧号、分片号与总分片数（网络字节序）。
                header = struct.pack(">HHI", frame_id, shard_id, header_total)
                # 发送分片头与分片数据到模拟服务器。
                sock.sendto(header + chunk, ("127.0.0.1", port))
            # 帧间隔 30ms。
            time.sleep(0.03)


# 探测 TCP 端口是否已监听。
def port_open(port: int, timeout: float = 0.2) -> bool:
    # 创建带超时的探测套接字。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        # 设置连接超时时间。
        sock.settimeout(timeout)
        # 连接成功返回 True。
        return sock.connect_ex(("127.0.0.1", port)) == 0


# 轮询等待谓词成立。
def wait_until(predicate, timeout: float, interval: float = 0.05) -> bool:
    # 计算截止时间。
    deadline = time.monotonic() + timeout
    # 在截止时间前循环。
    while time.monotonic() < deadline:
        # 条件成立返回 True。
        if predicate():
            # 返回 True 表示等待成功。
            return True
        # 按间隔重试。
        time.sleep(interval)
    # 超时返回 False。
    return False


# SDK Python 接口集成测试类。
class SdkPythonTest(unittest.TestCase):
    # 类级别初始化：确认共享库可加载。
    @classmethod
    # 加载共享库。
    def setUpClass(cls) -> None:
        # 确认共享库可加载，否则给出明确失败信息。
        rm2027_sdk.load_library()

    # 测试 MQTT 收发往返。
    def test_message_roundtrip_with_mock_server(self) -> None:
        # 分配 mock broker 端口。
        port = free_port()

        # 启动 mock 服务器。
        mock_proc = subprocess.Popen(
            # 以子进程启动 mock 服务器，指定端口、机器人编号。
            [sys.executable, str(ROOT / "tools" / "mock_rm_server.py"),
             # 禁用自定义字节流以便聚焦本测试场景。
             "--port", str(port), "--robot-id", "3", "--no-custom-byte"],
            # 丢弃 mock 输出、保持 stdin 管道。
            cwd=str(ROOT), stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
            # 合并 stderr。
            stderr=subprocess.STDOUT)
        # 测试结束确保停止 mock 进程。
        self.addCleanup(self._stop_process, mock_proc)
        # 等待 mock 端口在 10 秒内监听。
        self.assertTrue(wait_until(lambda: port_open(port), 10.0),
                        # 断言模拟 broker 已开始监听。
                        "mock broker 未在 10s 内监听")

        # 创建 Python SDK 客户端连接本地模拟 broker。
        client = rm2027_sdk.Client("127.0.0.1", port, client_id="sdk-py-test")
        # 测试结束自动关闭客户端。
        self.addCleanup(client.close)

        # 收集收到的全部消息。
        received = []
        # 收到 GameStatus 时触发的事件。
        game_status_seen = threading.Event()

        # 回调：记录消息并在 GameStatus 上置事件。
        def on_message(topic: str, data: dict) -> None:
            # 记录回调收到的消息。
            received.append((topic, data))
            # 收到 GameStatus 时置位事件。
            if topic == "GameStatus":
                # 收到 GameStatus 置位事件。
                game_status_seen.set()

        # 注册回调。
        client.on_message(on_message)
        # 启动后台 IO 线程。
        client.start()

        # 等待 GameStatus 下行消息，超时则失败。
        self.assertTrue(game_status_seen.wait(15.0), "15s 内未收到 GameStatus")
        # 过滤出所有 GameStatus 消息。
        games = [data for topic, data in received if topic == "GameStatus"]
        # 至少收到一条 GameStatus。
        self.assertTrue(games)
        # 解析结果应包含当前阶段字段。
        self.assertIn("current_stage", games[0])
        # 解析结果应包含红方比分字段。
        self.assertIn("red_score", games[0])
        # 累计消息计数至少为 1。
        self.assertGreaterEqual(client.message_count, 1)
        # 最近消息名非空。
        self.assertTrue(client.message_name)
        # 最近字段 JSON 以 { 开头。
        self.assertTrue(client.message_fields_json.startswith("{"))

        # 发送两条上行指令；服务端会回推 GlobalLogisticsStatus / Event 等。
        client.send("CommonCommand", {"cmd_type": 1, "param": 10})
        # 发送 DartCommand 指令验证上行链路。
        client.send("DartCommand", {"target_id": 1, "open": True, "launch_confirm": True})

        # 条件轮询：等待至少又收到一条下行（mock 对 DartCommand 有事件回执）。
        baseline = client.message_count
        # 发送后等待至少一条新下行消息。
        self.assertTrue(
            # 轮询消息计数增长。
            wait_until(lambda: client.message_count > baseline, 10.0),
            # 读取应在超时前收到新的下行消息。
            "发送后 10s 内未收到新的下行消息")
        # 确认发送过程中无错误记录。
        self.assertTrue(client.last_error == "", "意外错误: " + client.last_error)

        # 停止客户端。
        client.stop()
        # 可重复停止
        client.stop()
        # 确认回调未抛出异常。
        self.assertEqual(client.callback_errors, [], f"回调异常: {client.callback_errors}")

    # 测试视频接收器解出一帧 RGBA。
    def test_video_receiver_reads_frame(self) -> None:
        # 尝试导入 numpy。
        try:
            # numpy 未安装则跳过该用例。
            import numpy  # noqa: F401
        # 触发 unittest 跳过。
        except ImportError:
            # 无 numpy 时跳过视频拉帧测试。
            self.skipTest("numpy 未安装，跳过视频拉帧测试")

        # 定位视频测试样本文件路径。
        sample_path = ROOT / "tests" / "data" / "sdk_video_320x180.h265"
        # 样本缺失时断言失败。
        self.assertTrue(sample_path.exists(), f"缺少视频测试样本: {sample_path}")

        # 分配空闲 UDP 端口。
        port = free_udp_port()
        # 创建 HEVC 视频接收器连接测试端口。
        receiver = rm2027_sdk.VideoReceiver(bind="127.0.0.1", port=port, codec="hevc")
        # 测试结束自动关闭接收器。
        self.addCleanup(receiver.close)
        # 启动接收线程。
        receiver.start()

        # 后台线程发送 HEVC 样本。
        sender = threading.Thread(target=send_video_sample,
                                  # 透传端口与样本路径。
                                  args=(port, sample_path), daemon=True)
        # 启动发送线程。
        sender.start()

        # 等待并读取一帧 RGBA。
        frame = receiver.read_frame(timeout=8.0)
        # 等待发送线程结束。
        sender.join(timeout=2.0)
        # 帧尺寸应为 180x320x4。
        self.assertEqual(frame.shape, (180, 320, 4))
        # 校验解码帧数据类型为 uint8。
        self.assertEqual(frame.dtype.name, "uint8")
        # 帧应为 8 位无符号像素。
        self.assertGreater(int(frame.max()), 0)
        # 像素最大值必须大于 0。
        self.assertGreater(len(set(frame[..., 0].reshape(-1).tolist())), 8)
        # 红色通道应有多种取值。
        self.assertGreater(receiver.frame_count, 0)
        # 确认接收器无错误记录。
        self.assertEqual(receiver.last_error, "")

        # 停止接收器。
        receiver.stop()
        # 可重复停止
        receiver.stop()

    # 静态辅助：安全终止子进程并关闭管道。
    @staticmethod
    # 进程仍在运行时终止。
    def _stop_process(proc: subprocess.Popen) -> None:
        # 仍在运行。
        if proc.poll() is None:
            # 先发 SIGTERM。
            proc.terminate()
            # 等待退出。
            try:
                # 最多等待 5 秒。
                proc.wait(timeout=5)
            # 超时强制杀死。
            except subprocess.TimeoutExpired:
                # 发送 SIGKILL。
                proc.kill()
                # 回收进程。
                proc.wait(timeout=5)
        # 关闭 stdin 管道。
        if proc.stdin is not None:
            # 尝试关闭管道。
            try:
                # 忽略关闭错误。
                proc.stdin.close()
            # 忽略 OSError。
            except OSError:
                # 完成清理。
                pass


# 直接运行测试入口。
if __name__ == "__main__":
    # 直接运行时执行测试入口。
    unittest.main()
