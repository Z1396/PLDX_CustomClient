#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tools/mock_rm_server.py 与 tools/udp_weaknet_proxy.py 的标准库自动化测试。"""

# 标准库：argparse 命名空间构造。
import argparse
# 标准库：CRC32 计算。
import binascii
# 标准库：重定向标准输出。
import contextlib
# 标准库：深拷贝测试数据。
import copy
# 标准库：内存文本流。
import io
# 标准库：JSON 编解码。
import json
# 标准库：环境变量。
import os
# 标准库：路径操作。
from pathlib import Path
# 标准库：套接字。
import socket
# 标准库：二进制打包。
import struct
# 标准库：启动子进程。
import subprocess
# 标准库：解释器路径。
import sys
# 标准库：临时目录。
import tempfile
# 标准库：后台线程。
import threading
# 标准库：时间控制。
import time
# 标准库：单元测试框架。
import unittest
# 标准库：unittest 的 mock 工具。
from unittest import mock as unittest_mock

# 仓库根目录。
ROOT = Path(__file__).resolve().parents[1]
# 把仓库根目录加入模块搜索路径。
sys.path.insert(0, str(ROOT))

# 导入被测 mock 服务器。
from tools import mock_rm_server as mock  # noqa: E402
# 导入被测性能采样脚本。
from tools import profile_video_pipeline as profiling  # noqa: E402
# 导入被测指标汇总脚本。
from tools import summarize_metrics as metrics_summary  # noqa: E402
# 导入被测弱网代理。
from tools import udp_weaknet_proxy as weaknet  # noqa: E402


# HUD 演示场景文件路径。
HUD_PATH = ROOT / "examples" / "scenarios" / "hud_demo.json"


# 轮询等待谓词成立，超时返回最后结果。
def wait_until(predicate, timeout=3.0, interval=0.02):
    # 计算截止时间。
    deadline = time.monotonic() + timeout
    # 在截止时间前循环检查。
    while time.monotonic() < deadline:
        # 谓词成立返回 True。
        if predicate():
            # 返回 True 表示等待成功。
            return True
        # 按间隔重试。
        time.sleep(interval)
    # 超时后再检查一次并返回。
    return predicate()


# 场景校验测试用例。
class ScenarioValidationTests(unittest.TestCase):
    # 校验 HUD 演示场景可加载并映射到真实 proto 字段。
    def test_hud_demo_is_valid_and_uses_real_proto_fields(self):
        # 加载并校验 HUD 演示场景文件。
        script = mock.load_scenario(str(HUD_PATH))
        # 步骤 topic 应按时间顺序排列。
        self.assertEqual([topic for _at, topic, _payload in script.steps],
                         # 期望的四个 topic 序列。
                         ["GameStatus", "GlobalUnitStatus", "Event", "RobotDynamicStatus"])
        # 步骤时间戳应与定义一致。
        self.assertEqual([at for at, _topic, _payload in script.steps],
                         # 期望的四个时间点。
                         [0.0, 0.25, 0.5, 0.75])
        # 解析第四步 RobotDynamicStatus 的字段。
        fields = mock.parse_fields(script.steps[3][2])
        # 字段 1 为血量值 380。
        self.assertEqual(fields[1], [380])
        # 字段 2 为坐标值 12.5。
        self.assertAlmostEqual(fields[2][0], 12.5, places=5)
        # 字段 9 为兵种编号 86。
        self.assertEqual(fields[9], [86])

        # 嵌套 RadarInfoToClient 应校验并通过。
        nested = mock.validate_scenario({"steps": [{
            # 场景步骤定义。
            "at": 0, "topic": "RadarInfoToClient",
            # 雷达消息数据。
            "data": {"robots_info": [
                # 机器人信息列表。
                {"target_pos_x": 100, "target_pos_y": 200, "is_high_light": 1},
                # 第一台机器人。
                {"1": 110, "2": 210, "3": 0},
            # 第二台机器人。
            ]},
        # 校验并返回标准化后的步骤。
        }]})
        # 解析外层 RadarInfoToClient 字段。
        outer = mock.parse_fields(nested[0][2])
        # 外层字段 1 应包含 2 个嵌套消息。
        self.assertEqual(len(outer[1]), 2)
        # 解析第一个嵌套机器人信息。
        first = mock.parse_fields(outer[1][0])
        # 嵌套字段 1 为 x 坐标。
        self.assertEqual(first[1], [100])
        # 嵌套字段 2 为 y 坐标。
        self.assertEqual(first[2], [200])

    # 非法 JSON 与非法步骤应被拒绝。
    def test_invalid_json_and_steps_are_rejected(self):
        # 合法文档模板。
        valid = {"steps": [{"at": 0, "topic": "Event",
                            # Event 步骤数据。
                            "data": {"event_id": 9, "param": "2,4"}}]}
        # 各类非法场景文档。
        bad_documents = [
            # 非法文档列表开始。
            None,
            # 非 dict 根文档。
            [],
            # 空列表。
            {},
            # 缺少 steps。
            {"steps": {}},
            # steps 类型错误。
            {"steps": [None]},
            # 步骤为 null。
            {"steps": [{"topic": "Event", "data": {}}]},
            # 缺少 at。
            {"steps": [{"at": 0, "data": {}}]},
            # 缺少 topic。
            {"steps": [{"at": 0, "topic": "Event"}]},
            # 缺失 data。
            {"steps": [{"at": -0.1, "topic": "Event", "data": {}}]},
            # at 为负。
            {"steps": [{"at": True, "topic": "Event", "data": {}}]},
            # at 为 bool。
            {"steps": [{"at": "0", "topic": "Event", "data": {}}]},
            # at 为字符串。
            {"steps": [{"at": 0, "topic": "NotATopic", "data": {}}]},
            # 未知 topic。
            {"steps": [{"at": 0, "topic": "RadarSingleRobotInfo", "data": {}}]},
            # 嵌套消息名不能作为顶层 topic。
            {"steps": [{"at": 0, "topic": "Event", "data": []}]},
            # data 非 dict。
            {"steps": [{"at": 0, "topic": "Event", "data": {"no_such_field": 1}}]},
            # 未知字段名。
            {"steps": [{"at": 0, "topic": "Event", "data": {"999": 1}}]},
            # 字段编号越界。
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": "9"}}]},
            # 整数字段收到字符串。
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": 1.5}}]},
            # 整数字段收到浮点。
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": 0x80000000}}]},
            # 整数字段超出 uint32。
            {"steps": [{"at": 0, "topic": "Event", "data": {"param": 7}}]},
            # param 类型错误。
            {"steps": [{"at": 0, "topic": "GlobalUnitStatus",
                        # GlobalUnitStatus 缺少嵌套结构。
                        "data": {"robot_health": 400}}]},
            # 嵌套字段类型错误。
            {"steps": [{"at": 0, "topic": "RadarInfoToClient",
                        # 缺少 robots_info。
                        "data": {"target_pos_x": 100}}]},
            # 嵌套项含未知字段。
            {"steps": [{"at": 0, "topic": "RadarInfoToClient",
                        # 非法文档列表结束。
                        "data": {"robots_info": [{"unknown": 1}]}}]},
        # 命令参数列表结束。
        ]
        # 逐项断言抛出场景校验异常。
        for document in bad_documents:
            # 子测试名使用文档本身。
            with self.subTest(document=document):
                # 断言校验器拒绝该文档。
                with self.assertRaises(mock.ScenarioValidationError):
                    # 执行校验。
                    mock.validate_scenario(document)

        # 临时目录测试非法 JSON 文件。
        with tempfile.TemporaryDirectory() as temp_dir:
            # 构造非法 JSON 路径。
            path = Path(temp_dir) / "bad.json"
            # 写入无法解析的 JSON。
            path.write_text("{not json", encoding="utf-8")
            # 断言加载失败。
            with self.assertRaises(mock.ScenarioValidationError):
                # 加载非法 JSON 文件。
                mock.load_scenario(str(path))

            # 构造重复键 JSON 路径。
            duplicate = Path(temp_dir) / "duplicate.json"
            # 写入重复 steps 键。
            duplicate.write_text('{"steps":[],"steps":[]}', encoding="utf-8")
            # 断言重复键被拒绝。
            with self.assertRaises(mock.ScenarioValidationError):
                # 加载重复键文件。
                mock.load_scenario(str(duplicate))

        # 非法重复次数/速度组合均应被拒绝。
        for repeat, speed in ((-1, 1.0), (1, 0), (1, -2), (1, float("nan"))):
            # 断言构造抛异常。
            with self.assertRaises(mock.ScenarioValidationError):
                # 构造场景脚本。
                mock.ScenarioScript([], repeat=repeat, speed=speed)

    # 非法场景应在监听前以退出码 2 结束。
    def test_invalid_scenario_exits_before_broker_listen(self):
        # 临时目录写入非法场景。
        with tempfile.TemporaryDirectory() as temp_dir:
            # 场景文件路径。
            path = Path(temp_dir) / "bad.json"
            # 写入非法 GameStatus 文档。
            path.write_text(json.dumps({"steps": [{
                # 非法字段。
                "at": 0, "topic": "GameStatus", "data": {"unknown": 1},
            # 写入文件。
            }]}), encoding="utf-8")
            # 隔离字节码缓存。
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
            # 以子进程运行 mock 服务器。
            result = subprocess.run(
                # 传入非法场景与临时端口。
                [sys.executable, "-B", str(ROOT / "tools" / "mock_rm_server.py"),
                 # 指定场景文件与端口 0。
                 "--scenario", str(path), "--port", "0"],
                # 捕获输出并限制 5 秒。
                cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        # 退出码应为 2。
        self.assertEqual(result.returncode, 2, msg=result.stderr)
        # stderr 应包含非法场景提示。
        self.assertIn("非法场景", result.stderr)
        # stdout 不应出现监听日志。
        self.assertNotIn("监听", result.stdout)


# 记录 publish 调用的测试替身 Broker。
class _RecordingBroker:
    # 初始化记录列表。
    def __init__(self):
        # 记录列表。
        self.records = []

    # 记录发布时间与 topic。
    def publish(self, topic, payload):
        # 追加一条记录。
        self.records.append((time.monotonic(), topic))


# 场景调度测试用例。
class ScenarioScheduleTests(unittest.TestCase):
    # 验证排序、重复与加速。
    def test_sorted_order_repeat_and_speed(self):
        # 校验三步场景。
        steps = mock.validate_scenario({"steps": [
            # 第三步时间戳。
            {"at": 1.0, "topic": "Event", "data": {"event_id": 2}},
            # 第一步时间戳。
            {"at": 0.0, "topic": "GameStatus", "data": {"red_score": 1}},
            # 第二步时间戳。
            {"at": 0.5, "topic": "RobotDynamicStatus", "data": {"current_health": 300}},
        # 场景步骤结束。
        ]})
        # 构造 2 轮 20 倍速脚本。
        script = mock.ScenarioScript(steps, repeat=2, speed=20.0)
        # 记录型 broker。
        broker = _RecordingBroker()
        # 场景播放器。
        player = mock.ScenarioPlayer(broker, script)
        # 启动播放。
        player.start()
        # 保证测试结束停止播放。
        try:
            # 等待收到 6 条消息。
            self.assertTrue(wait_until(lambda: len(broker.records) >= 6, timeout=3.0))
        # 无论成功失败停止播放。
        finally:
            # 停止播放器。
            player.stop()
        # 提取发布 topic 序列。
        topics = [topic for _now, topic in broker.records]
        # 两轮应按时间排序。
        self.assertEqual(topics, ["GameStatus", "RobotDynamicStatus", "Event"] * 2)
        # 第一条发布时间。
        first_time = broker.records[0][0]
        # 最后一条发布时间。
        last_time = broker.records[-1][0]
        # 未加速时两轮至少约 2 秒；speed=20 后理论约 0.1 秒。上界留足 CI 抖动。
        # 加速后总耗时应明显小于 0.9 秒。
        self.assertLess(last_time - first_time, 0.9)
        # 共发送 6 条。
        self.assertEqual(player.sent, 6)


# 构造一条 network_capture binary-v2 记录（含 CRC）。
def _capture_record(timestamp_us, transport, direction, topic, payload, corrupt_crc=False):
    """构造一条 network_capture binary-v2 记录（含 CRC）。"""
    # topic 编码为 UTF-8。
    channel = topic.encode("utf-8")
    # 固定对端地址字符串。
    peer = b"127.0.0.1:3333"
    # 拼接定长头与变长字段。
    body = (struct.pack("<QBBHHI", timestamp_us, transport, direction,
                        # 头部字段：时间戳、传输、方向与三个长度。
                        len(channel), len(peer), len(payload))
            # 追加 topic、peer 与 payload。
            + channel + peer + payload)
    # 计算 CRC32。
    crc = binascii.crc32(body) & 0xFFFFFFFF
    # 可选破坏 CRC。
    if corrupt_crc:
        # 翻转 CRC 所有位。
        crc ^= 0xFFFFFFFF
    # 返回 REC2 头、长度、CRC 与正文。
    return b"REC2" + struct.pack("<II", len(body), crc) + body


# 抓包回放测试用例。
class CaptureReplayTests(unittest.TestCase):
    # 解析抓包时仅保留 MQTT 下行并跳过坏 CRC。
    def test_parse_filters_mqtt_rx_and_skips_bad_crc(self):
        # 构造文件头与两条计数。
        data = b"RBNCAP1\n" + struct.pack("<II", 2, 0)
        # 追加合法 GameStatus 下行记录。
        data += _capture_record(1_000_000, 1, 1, "GameStatus", b"\x08\x04")
        # 上行不回放
        # 追加上行记录（应被过滤）。
        data += _capture_record(1_001_000, 1, 2, "KeyboardMouseControl", b"\x08\x01")
        # UDP 不回放
        # 追加 UDP 记录（应被过滤）。
        data += _capture_record(1_002_000, 2, 1, "video-stream", b"\x00" * 8)
        # CRC 损坏
        # 追加 CRC 损坏记录（应被跳过）。
        data += _capture_record(1_003_000, 1, 1, "Event", b"\x08\x09", corrupt_crc=True)
        # 临时目录写入抓包文件。
        with tempfile.TemporaryDirectory() as temp_dir:
            # 抓包文件路径。
            path = Path(temp_dir) / "capture.bin"
            # 写入二进制内容。
            path.write_bytes(data)
            # 解析并筛选 MQTT 下行记录。
            records, flags, skipped = mock.read_capture_mqtt(str(path))

        # flags 应为 0。
        self.assertEqual(flags, 0)
        # 跳过的记录数为 1。
        self.assertEqual(skipped, 1)
        # 仅保留 GameStatus 一条记录。
        self.assertEqual(records, [(1_000_000, "GameStatus", b"\x08\x04")])

    # 回放应按时间戳排序并重复。
    def test_replay_publishes_in_timestamp_order_and_repeats(self):
        # 构造乱序记录。
        records = [(2_000_000, "Event", b"\x08\x01"),
                   # 第二条记录。
                   (1_000_000, "GameStatus", b"\x08\x02")]
        # 记录型 broker。
        broker = _RecordingBroker()
        # 构造 1000 倍速 2 轮回放。
        replay = mock.CaptureReplay(broker, records, speed=1000.0, repeat=2)
        # 立即执行回放。
        replay.run()
        # 应发布 4 条。
        self.assertEqual(len(broker.records), 4)
        # topic 顺序应为排序后的两轮。
        self.assertEqual([topic for _now, topic in broker.records],
                         # 期望顺序。
                         ["GameStatus", "Event", "GameStatus", "Event"])
        # 回放发送计数应为 4。
        self.assertEqual(replay.sent, 4)

    # 非法抓包头应被拒绝。
    def test_invalid_capture_header_is_rejected(self):
        # 临时目录写入坏文件。
        with tempfile.TemporaryDirectory() as temp_dir:
            # 坏文件路径。
            path = Path(temp_dir) / "bad.bin"
            # 写入非法魔数。
            path.write_bytes(b"NOTCAP\n" + b"\x00" * 16)
            # 断言解析抛异常。
            with self.assertRaises(mock.ScenarioValidationError):
                # 尝试解析坏文件。
                mock.read_capture_mqtt(str(path))


# Broker 身份与日志测试用例。
class BrokerIdentityTests(unittest.TestCase):
    # 静态辅助：建立探活 socket。
    @staticmethod
    # 连接参数。
    def _connect(client_id="3"):
        # 创建连接（端口 0 为占位）。
        sock = socket.create_connection(("127.0.0.1", 0), timeout=2)
        # 返回连接。
        return sock

    # 静态辅助：发送 MQTT CONNECT 并校验 CONNACK。
    @staticmethod
    # 函数签名。
    def _mqtt_connect(sock, client_id):
        # client_id 编码。
        cid = client_id.encode("utf-8")
        # 固定可变头：MQTT 4 协议等。
        variable_header = b"\x00\x04MQTT\x04\x02\x00\x3c"
        # 拼接 client_id 长度与内容。
        body = variable_header + struct.pack(">H", len(cid)) + cid
        # 发送 CONNECT 报文。
        sock.sendall(b"\x10" + mock._encode_remaining_length(len(body)) + body)
        # 设置读取超时。
        sock.settimeout(2)
        # 读取 4 字节 CONNACK。
        self_connack = mock._read_exact(sock, 4)
        # 校验 CONNACK 内容。
        if self_connack != b"\x20\x02\x00\x00":
            # 不符合预期则抛断言错误。
            raise AssertionError("CONNACK 异常: %r" % self_connack)

    # 静态辅助：发送 SUBSCRIBE 并校验 SUBACK。
    @staticmethod
    # 函数签名。
    def _subscribe(sock):
        # 报文标识符 7。
        body = b"\x00\x07"
        # 订阅 GameStatus(QoS1) 与 Event(QoS0)。
        for topic, qos in (("GameStatus", 1), ("Event", 0)):
            # topic 字符串。
            raw = topic.encode("utf-8")
            # 追加 UTF-8 长度、topic 与 QoS。
            body += struct.pack(">H", len(raw)) + raw + bytes([qos])
        # 发送 SUBSCRIBE 报文。
        sock.sendall(b"\x82" + mock._encode_remaining_length(len(body)) + body)
        # 读取固定头首字节。
        header = mock._read_exact(sock, 1)[0]
        # 读取剩余长度。
        length = mock._read_remaining_length(sock)
        # 读取 SUBACK 负载。
        payload = mock._read_exact(sock, length)
        # 校验报文类型与授予 QoS。
        if header != 0x90 or payload[-2:] != b"\x01\x00":
            # 说明：按请求授予 QoS。
            # broker 按请求逐项授予 QoS：GameStatus 请求 1 -> 授予 1，Event 请求 0 -> 授予 0。
            # 异常信息。
            raise AssertionError("SUBACK 异常: %02x %r" % (header, payload))

    # 测试 client_id、订阅 QoS 与断开日志。
    def test_client_id_subscribe_qos_and_disconnect_log(self):
        # 创建 MiniBroker。
        broker = mock.MiniBroker("127.0.0.1", 0)
        # 启动 broker。
        broker.start()
        # 等待就绪。
        self.assertTrue(broker.wait_ready())
        # 连接句柄初值。
        sock = None
        # 捕获标准输出。
        logs = io.StringIO()
        # 保证关闭连接与 broker。
        try:
            # 重定向 stdout 到内存流。
            with contextlib.redirect_stdout(logs):
                # 建立 TCP 连接。
                sock = socket.create_connection(("127.0.0.1", broker.port), timeout=2)
                # 发送 CONNECT。
                self._mqtt_connect(sock, "3")
                # 发送 SUBSCRIBE。
                self._subscribe(sock)
                # 等待 broker 记录客户端。
                self.assertTrue(wait_until(lambda: bool(broker.client_snapshot())))
                # 取得客户端快照。
                snapshot = broker.client_snapshot()
                # client_id 应为 3。
                self.assertEqual(snapshot[0]["client_id"], "3")
                # 校验订阅列表。
                self.assertEqual(
                    # 遍历订阅项。
                    [(item["filter"], item["qos"])
                     # 每一项的过滤器与 QoS。
                     for item in snapshot[0]["subscriptions"]],
                    # 期望 GameStatus 1，Event 0。
                    [("GameStatus", 1), ("Event", 0)])
                # 发送 DISCONNECT。
                # DISCONNECT
                # 发送 DISCONNECT 报文。
                sock.sendall(b"\xe0\x00")
                # 关闭连接。
                sock.close()
                # 清空连接句柄。
                sock = None
                # 等待 broker 移除客户端。
                self.assertTrue(wait_until(lambda: not broker.client_snapshot()))
            # 取出捕获的输出。
            output = logs.getvalue()
            # 校验 CONNECT 日志。
            self.assertIn("CONNECT clientID=3", output)
            # 校验 GameStatus 订阅日志。
            self.assertIn("topic=GameStatus QoS=1", output)
            # 校验 Event 订阅日志。
            self.assertIn("topic=Event QoS=0", output)
            # 校验断开日志。
            self.assertIn("断开 clientID=3", output)
        # finally 清理。
        finally:
            # 关闭连接。
            if sock is not None:
                # 关闭连接。
                sock.close()
            # 停止 broker。
            broker.stop()


# UDP 弱网代理测试用例。
class UdpProxyTests(unittest.TestCase):
    # 创建接收端与发送端 socket。
    def setUp(self):
        # 创建接收端 UDP socket。
        self.sink = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 绑定本地随机端口。
        self.sink.bind(("127.0.0.1", 0))
        # 设置 0.1 秒接收超时。
        self.sink.settimeout(0.1)
        # 测试结束自动关闭接收端。
        self.addCleanup(self.sink.close)
        # 创建发送端 UDP socket。
        self.source = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 测试结束自动关闭发送端。
        self.addCleanup(self.source.close)

    # 启动代理并指向接收端。
    def start_proxy(self, **kwargs):
        # 取得接收端端口。
        target_port = self.sink.getsockname()[1]
        # 构造弱网代理。
        proxy = weaknet.WeaknetProxy(
            # 指定监听地址与临时端口。
            listen_host="127.0.0.1", listen_port=0,
            # 指定目标地址与接收端口。
            target_host="127.0.0.1", target_port=target_port,
            # 关闭周期统计并传入故障参数。
            stats_interval=0, **kwargs)
        # 启动代理线程。
        proxy.start()
        # 测试结束自动停止。
        self.addCleanup(proxy.stop)
        # 等待监听就绪。
        self.assertTrue(proxy.wait_ready())
        # 返回代理实例。
        return proxy

    # 发送 count 个测试数据报。
    def send_packets(self, proxy, count):
        # 保存已发送数据报。
        packets = []
        # 循环构造数据报。
        for index in range(count):
            # 构造负载文本。
            payload = b"payload-%d" % index
            # 组合 8 字节头与负载。
            packet = struct.pack(">HHI", index + 1, 0, 100 + index) + payload
            # 记录发送内容。
            packets.append(packet)
            # 发送到代理监听端口。
            self.source.sendto(packet, ("127.0.0.1", proxy.bound_port))
        # 返回已发送列表。
        return packets

    # 从接收端收取 count 个数据报。
    def receive_packets(self, count, timeout=3.0):
        # 保存收到的数据报。
        received = []
        # 计算截止时间。
        deadline = time.monotonic() + timeout
        # 在超时前尽量收满。
        while len(received) < count and time.monotonic() < deadline:
            # 尝试接收一个数据报。
            try:
                # 解包接收内容。
                data, _addr = self.sink.recvfrom(65535)
                # 记录收到的数据报。
                received.append(data)
            # 超时则继续等待。
            except socket.timeout:
                # 继续接收。
                continue
        # 返回收到的数据报列表。
        return received

    # 测试正常转发应字节完全一致。
    def test_normal_forward_is_byte_identical(self):
        # 启动无故障代理。
        proxy = self.start_proxy(seed=3)
        # 发送 5 个数据报。
        sent = self.send_packets(proxy, 5)
        # 接收 5 个数据报。
        received = self.receive_packets(5)
        # 收到内容应与发送一致。
        self.assertEqual(received, sent)
        # 等待转发计数达到 5。
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 5))
        # 统计字典应全部符合预期。
        self.assertEqual(proxy.stats, {
            # 其余计数为 0。
            "received": 5, "forwarded": 5, "dropped": 0, "duplicated": 0,
            # 继续计数项。
            "reordered": 0, "delayed": 0, "bad_length": 0, "frame_skip": 0,
        # 统计字典结束。
        })

    # 测试丢包计数。
    def test_loss_drop_count(self):
        # 启动 100% 丢包代理。
        proxy = self.start_proxy(loss_rate=1.0)
        # 发送 3 个数据报。
        self.send_packets(proxy, 3)
        # 等待收到计数为 3。
        self.assertTrue(wait_until(lambda: proxy.stats["received"] == 3))
        # 等待丢弃计数为 3。
        self.assertTrue(wait_until(lambda: proxy.stats["dropped"] == 3))
        # 稍等确认无转发。
        time.sleep(0.1)
        # 转发计数应为 0。
        self.assertEqual(proxy.stats["forwarded"], 0)

    # 测试突发丢包与延迟计数。
    def test_burst_loss_and_delay_counters(self):
        # 启动 5ms 延迟代理。
        proxy = self.start_proxy(delay_ms=5, seed=11)
        # 手动设置当前突发剩余 2。
        proxy._burst_remaining = 2
        # 发送 4 个数据报。
        self.send_packets(proxy, 4)
        # 接收剩余 2 个数据报。
        received = self.receive_packets(2)
        # 应收到 2 个。
        self.assertEqual(len(received), 2)
        # 等待转发计数为 2。
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 2))
        # 丢弃计数应为 2。
        self.assertEqual(proxy.stats["dropped"], 2)
        # 延迟计数应为 2。
        self.assertEqual(proxy.stats["delayed"], 2)

    # 测试复制计数与负载。
    def test_duplicate_count_and_payload(self):
        # 启动 100% 复制代理。
        proxy = self.start_proxy(duplicate_rate=1.0)
        # 发送 3 个数据报。
        sent = self.send_packets(proxy, 3)
        # 应收到 6 个数据报。
        received = self.receive_packets(6)
        # 应收到 6 个。
        self.assertEqual(len(received), 6)
        # 等待转发计数为 6。
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 6))
        # 复制计数应为 3。
        self.assertEqual(proxy.stats["duplicated"], 3)
        # 收到集合应为发送集合的两倍。
        self.assertEqual(sorted(received), sorted(sent * 2))

    # 测试头字段篡改只影响头部。
    def test_bad_length_and_frame_skip_only_touch_headers(self):
        # 启动 100% 长度篡改与帧号跳变。
        proxy = self.start_proxy(bad_length_rate=1.0, frame_skip_rate=1.0)
        # 发送并取原始包。
        original = self.send_packets(proxy, 1)[0]
        # 接收并取篡改包。
        received = self.receive_packets(1)[0]
        # 等待长度篡改计数。
        self.assertTrue(wait_until(lambda: proxy.stats["bad_length"] == 1))
        # 等待帧号跳变计数。
        self.assertTrue(wait_until(lambda: proxy.stats["frame_skip"] == 1))
        # 包长度应保持不变。
        self.assertEqual(len(received), len(original))
        # 解析原始头。
        old_frame, old_shard, old_length = struct.unpack(">HHI", original[:8])
        # 解析篡改后的头。
        new_frame, new_shard, new_length = struct.unpack(">HHI", received[:8])
        # 帧号应发生变化。
        self.assertNotEqual(new_frame, old_frame)
        # 整帧长度应发生变化。
        self.assertNotEqual(new_length, old_length)
        # 分片号不应变化。
        self.assertEqual(new_shard, old_shard)
        # 负载部分不应变化。
        self.assertEqual(received[8:], original[8:])

    # 测试乱序与 seed 可复现。
    def test_reorder_delay_and_seed_reproducibility(self):
        # 启动乱序窗口 4 的代理。
        proxy = self.start_proxy(reorder_window=4, seed=9)
        # 发送 4 个数据报。
        sent = self.send_packets(proxy, 4)
        # 接收 4 个数据报。
        received = self.receive_packets(4)
        # 应收到 4 个。
        self.assertEqual(len(received), 4)
        # 顺序应发生重排。
        self.assertNotEqual([item[:2] for item in received], [item[:2] for item in sent])
        # 乱序计数应至少为 1。
        self.assertTrue(wait_until(lambda: proxy.stats["reordered"] >= 1))

        # 以指定 seed 篡改同一数据报。
        def mutated_with_seed(seed):
            # 构造同参数代理。
            instance = weaknet.WeaknetProxy(
                # 仅启用篡改并指定 seed。
                bad_length_rate=1.0, frame_skip_rate=1.0, seed=seed)
            # 构造测试数据报。
            packet = struct.pack(">HHI", 10, 2, 1234) + b"x"
            # 返回篡改后的包。
            return instance._mutate(packet)[0]

        # 相同 seed 结果应一致。
        self.assertEqual(mutated_with_seed(42), mutated_with_seed(42))

    # 测试 CLI duration 输出 final 并退出。
    def test_cli_duration_emits_final_json_and_exits(self):
        # 创建临时目标 socket 取得端口。
        target = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 创建 UDP socket。
        target.bind(("127.0.0.1", 0))
        # 绑定 0 取得空闲端口。
        target_port = target.getsockname()[1]
        # 记录端口。
        target.close()
        # 关闭 socket 释放端口。
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
        # 隔离字节码缓存。
        result = subprocess.run(
            # 运行代理 CLI。
            [sys.executable, "-B", str(ROOT / "tools" / "udp_weaknet_proxy.py"),
             # 参数：监听端口 0、目标端口。
             "--listen-port", "0", "--target-port", str(target_port),
             # 运行 0.15 秒、无周期统计、seed 7。
             "--duration", "0.15", "--stats-interval", "0", "--seed", "7"],
            # 捕获输出并限制 5 秒。
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        # 退出码应为 0。
        self.assertEqual(result.returncode, 0, msg=result.stderr)
        # 取非空输出行。
        lines = [line for line in result.stdout.splitlines() if line.strip()]
        # 解析最后一行 JSON。
        final = json.loads(lines[-1])
        # event 应为 final。
        self.assertEqual(final["event"], "final")
        # 遍历统计键。
        for key in weaknet.STATS_KEYS:
            # 应包含全部统计键。
            self.assertIn(key, final)


# 性能采样工具测试用例。
class ProfilingToolsTests(unittest.TestCase):
    # 测试 --help 与非法参数在启动前退出。
    def test_profile_help_and_invalid_arguments_exit_before_launch(self):
        # 被测脚本路径。
        script = ROOT / "tools" / "profile_video_pipeline.py"
        # 隔离字节码缓存。
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
        # 运行 --help。
        help_result = subprocess.run(
            # 命令行参数。
            [sys.executable, "-B", str(script), "--help"],
            # 捕获输出并限制 5 秒。
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        # --help 退出码应为 0。
        self.assertEqual(help_result.returncode, 0, msg=help_result.stderr)
        # 帮助应列出 merge-upload-render。
        self.assertIn("--merge-upload-render", help_result.stdout)
        # 帮助应列出 gpu-timestamps。
        self.assertIn("--gpu-timestamps", help_result.stdout)

        # 运行非法 duration=0。
        invalid = subprocess.run(
            # 命令行参数。
            [sys.executable, "-B", str(script), "--duration", "0"],
            # 捕获输出并限制 5 秒。
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        # 非法参数退出码为 2。
        self.assertEqual(invalid.returncode, 2)
        # stderr 应包含 --duration。
        self.assertIn("--duration", invalid.stderr)

        # 运行不存在的回放文件。
        missing = subprocess.run(
            # 命令行参数。
            [sys.executable, "-B", str(script), "--file", "/no/such/video.h265"],
            # 捕获输出并限制 5 秒。
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        # 退出码应为 2。
        self.assertEqual(missing.returncode, 2)
        # stderr 应包含文件不存在提示。
        self.assertIn("回放文件不存在", missing.stderr)

    # 测试应用命令行使用真实选项与可选实验路径。
    def test_app_command_uses_real_options_and_optional_experimental_paths(self):
        # 构造参数命名空间。
        args = argparse.Namespace(
            # 使用 mailbox、ring 3 并开启两个可选开关。
            app="/tmp/RoboGo", present_mode="mailbox", ring_size=3,
            # 继续构造参数。
            gpu_timestamps=True, merge_upload_render=True)
        # 组装应用命令行。
        command = profiling.build_app_command(args, 5000, "tcp://127.0.0.1:1883",
                                               # 传入端口、MQTT 地址与指标路径。
                                               Path("/tmp/metrics.jsonl"))
        # 应包含下划线形式的 --video_port。
        self.assertIn("--video_port", command)
        # 不应包含连字符形式 --video-port。
        self.assertNotIn("--video-port", command)
        # 端口值应为 5000。
        self.assertEqual(command[command.index("--video_port") + 1], "5000")
        # 校验 --mqtt_server 的值。
        self.assertEqual(command[command.index("--mqtt_server") + 1],
                         # 期望的 MQTT 地址。
                         "tcp://127.0.0.1:1883")
        # 应包含 --gpu-timestamps。
        self.assertIn("--gpu-timestamps", command)
        # 应包含 --merge-upload-render。
        self.assertIn("--merge-upload-render", command)

    # 测试停止子进程且幂等。
    def test_stop_process_terminates_and_is_idempotent(self):
        # 启动睡眠子进程。
        proc = subprocess.Popen([sys.executable, "-B", "-c", "import time; time.sleep(30)"])
        # 保证异常时清理子进程。
        try:
            # 优雅停止并获取退出码。
            code = profiling.stop_process(proc, timeout=2)
            # 不应返回 0。
            self.assertNotEqual(code, 0)
            # 再次停止应返回相同退出码。
            self.assertEqual(profiling.stop_process(proc, timeout=2), code)
        # finally 清理。
        finally:
            # 进程仍存活时强杀。
            if proc.poll() is None:
                # 发送 SIGKILL。
                proc.kill()
                # 回收进程。
                proc.wait()

    # 测试指标汇总过滤无效 GPU 样本并写出 Markdown。
    def test_metrics_summary_filters_invalid_gpu_samples_and_writes_markdown(self):
        # 临时目录。
        with tempfile.TemporaryDirectory() as temp_dir:
            # 根路径。
            root = Path(temp_dir)
            # 指标文件路径。
            jsonl = root / "metrics.jsonl"
            # 三条样本：预热一条无效、两条有效。
            rows = [
                # 预热样本：gpu_render_ms 有效但会被 warmup 丢弃。
                {"frame_ms": 99.0, "gpu_render_ms": 50.0},
                # 第二条：gpu_render_ms=-1 应被过滤。
                {"frame_ms": 10.0, "gpu_render_ms": -1.0,
                 # 继续字段。
                 "upload_skipped": 0, "present_mode": "fifo"},
                # 第三条：有效 GPU 样本。
                {"frame_ms": 20.0, "gpu_render_ms": 8.0,
                 # 继续字段。
                 "upload_skipped": 2, "present_mode": "fifo"},
            # 行列表结束。
            ]
            # 写入 JSONL。
            jsonl.write_text("\n".join(json.dumps(row) for row in rows) + "\n", encoding="utf-8")
            # Markdown 输出路径。
            markdown = root / "summary.md"
            # 捕获标准输出。
            output = io.StringIO()
            # 保存原 stdout。
            old_stdout = sys.stdout
            # 临时替换 stdout。
            try:
                # 替换 stdout。
                sys.stdout = output
                # 丢弃 stderr。
                with contextlib.redirect_stderr(io.StringIO()):
                    # 调用汇总脚本 main。
                    with unittest_mock.patch.object(
                            # 模拟命令行参数。
                            sys, "argv", ["summarize_metrics.py", str(jsonl),
                                          # 传入文件、warmup=1、markdown 路径。
                                          "--warmup", "1", "--markdown", str(markdown)]):
                        # 断言返回 0。
                        self.assertEqual(metrics_summary.main(), 0)
            # finally 恢复 stdout。
            finally:
                # 恢复 stdout。
                sys.stdout = old_stdout
            # 解析输出 JSON。
            result = json.loads(output.getvalue())
            # 有效样本数应为 2。
            self.assertEqual(result["samples"], 2)
            # frame_ms 均值应为 15。
            self.assertAlmostEqual(result["frame_ms"]["mean"], 15.0)
            # gpu_render_ms 均值应为 8。
            self.assertAlmostEqual(result["gpu_render_ms"]["mean"], 8.0)
            # upload_skipped 累计应为 2。
            self.assertEqual(result["counters"]["upload_skipped"], 2)
            # Markdown 应包含 frame_ms。
            self.assertIn("frame_ms", markdown.read_text(encoding="utf-8"))


# 直接运行测试文件入口。
if __name__ == "__main__":
    # 直接运行时以详细模式运行测试。
    unittest.main(verbosity=2)
