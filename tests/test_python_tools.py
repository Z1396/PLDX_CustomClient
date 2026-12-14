#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tools/mock_rm_server.py 与 tools/udp_weaknet_proxy.py 的标准库自动化测试。"""

import binascii
import contextlib
import copy
import io
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools import mock_rm_server as mock  # noqa: E402
from tools import udp_weaknet_proxy as weaknet  # noqa: E402


HUD_PATH = ROOT / "examples" / "scenarios" / "hud_demo.json"


def wait_until(predicate, timeout=3.0, interval=0.02):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return predicate()


class ScenarioValidationTests(unittest.TestCase):
    def test_hud_demo_is_valid_and_uses_real_proto_fields(self):
        script = mock.load_scenario(str(HUD_PATH))
        self.assertEqual([topic for _at, topic, _payload in script.steps],
                         ["GameStatus", "GlobalUnitStatus", "Event", "RobotDynamicStatus"])
        self.assertEqual([at for at, _topic, _payload in script.steps],
                         [0.0, 0.25, 0.5, 0.75])
        fields = mock.parse_fields(script.steps[3][2])
        self.assertEqual(fields[1], [380])
        self.assertAlmostEqual(fields[2][0], 12.5, places=5)
        self.assertEqual(fields[9], [86])

        nested = mock.validate_scenario({"steps": [{
            "at": 0, "topic": "RadarInfoToClient",
            "data": {"robots_info": [
                {"target_pos_x": 100, "target_pos_y": 200, "is_high_light": 1},
                {"1": 110, "2": 210, "3": 0},
            ]},
        }]})
        outer = mock.parse_fields(nested[0][2])
        self.assertEqual(len(outer[1]), 2)
        first = mock.parse_fields(outer[1][0])
        self.assertEqual(first[1], [100])
        self.assertEqual(first[2], [200])

    def test_invalid_json_and_steps_are_rejected(self):
        valid = {"steps": [{"at": 0, "topic": "Event",
                            "data": {"event_id": 9, "param": "2,4"}}]}
        bad_documents = [
            None,
            [],
            {},
            {"steps": {}},
            {"steps": [None]},
            {"steps": [{"topic": "Event", "data": {}}]},
            {"steps": [{"at": 0, "data": {}}]},
            {"steps": [{"at": 0, "topic": "Event"}]},
            {"steps": [{"at": -0.1, "topic": "Event", "data": {}}]},
            {"steps": [{"at": True, "topic": "Event", "data": {}}]},
            {"steps": [{"at": "0", "topic": "Event", "data": {}}]},
            {"steps": [{"at": 0, "topic": "NotATopic", "data": {}}]},
            {"steps": [{"at": 0, "topic": "RadarSingleRobotInfo", "data": {}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": []}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"no_such_field": 1}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"999": 1}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": "9"}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": 1.5}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"event_id": 0x80000000}}]},
            {"steps": [{"at": 0, "topic": "Event", "data": {"param": 7}}]},
            {"steps": [{"at": 0, "topic": "GlobalUnitStatus",
                        "data": {"robot_health": 400}}]},
            {"steps": [{"at": 0, "topic": "RadarInfoToClient",
                        "data": {"target_pos_x": 100}}]},
            {"steps": [{"at": 0, "topic": "RadarInfoToClient",
                        "data": {"robots_info": [{"unknown": 1}]}}]},
        ]
        for document in bad_documents:
            with self.subTest(document=document):
                with self.assertRaises(mock.ScenarioValidationError):
                    mock.validate_scenario(document)

        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "bad.json"
            path.write_text("{not json", encoding="utf-8")
            with self.assertRaises(mock.ScenarioValidationError):
                mock.load_scenario(str(path))

            duplicate = Path(temp_dir) / "duplicate.json"
            duplicate.write_text('{"steps":[],"steps":[]}', encoding="utf-8")
            with self.assertRaises(mock.ScenarioValidationError):
                mock.load_scenario(str(duplicate))

        for repeat, speed in ((-1, 1.0), (1, 0), (1, -2), (1, float("nan"))):
            with self.assertRaises(mock.ScenarioValidationError):
                mock.ScenarioScript([], repeat=repeat, speed=speed)

    def test_invalid_scenario_exits_before_broker_listen(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "bad.json"
            path.write_text(json.dumps({"steps": [{
                "at": 0, "topic": "GameStatus", "data": {"unknown": 1},
            }]}), encoding="utf-8")
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
            result = subprocess.run(
                [sys.executable, "-B", str(ROOT / "tools" / "mock_rm_server.py"),
                 "--scenario", str(path), "--port", "0"],
                cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 2, msg=result.stderr)
        self.assertIn("非法场景", result.stderr)
        self.assertNotIn("监听", result.stdout)


class _RecordingBroker:
    def __init__(self):
        self.records = []

    def publish(self, topic, payload):
        self.records.append((time.monotonic(), topic))


class ScenarioScheduleTests(unittest.TestCase):
    def test_sorted_order_repeat_and_speed(self):
        steps = mock.validate_scenario({"steps": [
            {"at": 1.0, "topic": "Event", "data": {"event_id": 2}},
            {"at": 0.0, "topic": "GameStatus", "data": {"red_score": 1}},
            {"at": 0.5, "topic": "RobotDynamicStatus", "data": {"current_health": 300}},
        ]})
        script = mock.ScenarioScript(steps, repeat=2, speed=20.0)
        broker = _RecordingBroker()
        player = mock.ScenarioPlayer(broker, script)
        player.start()
        try:
            self.assertTrue(wait_until(lambda: len(broker.records) >= 6, timeout=3.0))
        finally:
            player.stop()
        topics = [topic for _now, topic in broker.records]
        self.assertEqual(topics, ["GameStatus", "RobotDynamicStatus", "Event"] * 2)
        first_time = broker.records[0][0]
        last_time = broker.records[-1][0]
        # 未加速时两轮至少约 2 秒；speed=20 后理论约 0.1 秒。上界留足 CI 抖动。
        self.assertLess(last_time - first_time, 0.9)
        self.assertEqual(player.sent, 6)


def _capture_record(timestamp_us, transport, direction, topic, payload, corrupt_crc=False):
    """构造一条 network_capture binary-v2 记录（含 CRC）。"""
    channel = topic.encode("utf-8")
    peer = b"127.0.0.1:3333"
    body = (struct.pack("<QBBHHI", timestamp_us, transport, direction,
                        len(channel), len(peer), len(payload))
            + channel + peer + payload)
    crc = binascii.crc32(body) & 0xFFFFFFFF
    if corrupt_crc:
        crc ^= 0xFFFFFFFF
    return b"REC2" + struct.pack("<II", len(body), crc) + body


class CaptureReplayTests(unittest.TestCase):
    def test_parse_filters_mqtt_rx_and_skips_bad_crc(self):
        data = b"RBNCAP1\n" + struct.pack("<II", 2, 0)
        data += _capture_record(1_000_000, 1, 1, "GameStatus", b"\x08\x04")
        # 上行不回放
        data += _capture_record(1_001_000, 1, 2, "KeyboardMouseControl", b"\x08\x01")
        # UDP 不回放
        data += _capture_record(1_002_000, 2, 1, "video-stream", b"\x00" * 8)
        # CRC 损坏
        data += _capture_record(1_003_000, 1, 1, "Event", b"\x08\x09", corrupt_crc=True)
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "capture.bin"
            path.write_bytes(data)
            records, flags, skipped = mock.read_capture_mqtt(str(path))

        self.assertEqual(flags, 0)
        self.assertEqual(skipped, 1)
        self.assertEqual(records, [(1_000_000, "GameStatus", b"\x08\x04")])

    def test_replay_publishes_in_timestamp_order_and_repeats(self):
        records = [(2_000_000, "Event", b"\x08\x01"),
                   (1_000_000, "GameStatus", b"\x08\x02")]
        broker = _RecordingBroker()
        replay = mock.CaptureReplay(broker, records, speed=1000.0, repeat=2)
        replay.run()
        self.assertEqual(len(broker.records), 4)
        self.assertEqual([topic for _now, topic in broker.records],
                         ["GameStatus", "Event", "GameStatus", "Event"])
        self.assertEqual(replay.sent, 4)

    def test_invalid_capture_header_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "bad.bin"
            path.write_bytes(b"NOTCAP\n" + b"\x00" * 16)
            with self.assertRaises(mock.ScenarioValidationError):
                mock.read_capture_mqtt(str(path))


class BrokerIdentityTests(unittest.TestCase):
    @staticmethod
    def _connect(client_id="3"):
        sock = socket.create_connection(("127.0.0.1", 0), timeout=2)
        return sock

    @staticmethod
    def _mqtt_connect(sock, client_id):
        cid = client_id.encode("utf-8")
        variable_header = b"\x00\x04MQTT\x04\x02\x00\x3c"
        body = variable_header + struct.pack(">H", len(cid)) + cid
        sock.sendall(b"\x10" + mock._encode_remaining_length(len(body)) + body)
        sock.settimeout(2)
        self_connack = mock._read_exact(sock, 4)
        if self_connack != b"\x20\x02\x00\x00":
            raise AssertionError("CONNACK 异常: %r" % self_connack)

    @staticmethod
    def _subscribe(sock):
        body = b"\x00\x07"
        for topic, qos in (("GameStatus", 1), ("Event", 0)):
            raw = topic.encode("utf-8")
            body += struct.pack(">H", len(raw)) + raw + bytes([qos])
        sock.sendall(b"\x82" + mock._encode_remaining_length(len(body)) + body)
        header = mock._read_exact(sock, 1)[0]
        length = mock._read_remaining_length(sock)
        payload = mock._read_exact(sock, length)
        if header != 0x90 or payload[-2:] != b"\x01\x00":
            # broker 按请求逐项授予 QoS：GameStatus 请求 1 -> 授予 1，Event 请求 0 -> 授予 0。
            raise AssertionError("SUBACK 异常: %02x %r" % (header, payload))

    def test_client_id_subscribe_qos_and_disconnect_log(self):
        broker = mock.MiniBroker("127.0.0.1", 0)
        broker.start()
        self.assertTrue(broker.wait_ready())
        sock = None
        logs = io.StringIO()
        try:
            with contextlib.redirect_stdout(logs):
                sock = socket.create_connection(("127.0.0.1", broker.port), timeout=2)
                self._mqtt_connect(sock, "3")
                self._subscribe(sock)
                self.assertTrue(wait_until(lambda: bool(broker.client_snapshot())))
                snapshot = broker.client_snapshot()
                self.assertEqual(snapshot[0]["client_id"], "3")
                self.assertEqual(
                    [(item["filter"], item["qos"])
                     for item in snapshot[0]["subscriptions"]],
                    [("GameStatus", 1), ("Event", 0)])
                # DISCONNECT
                sock.sendall(b"\xe0\x00")
                sock.close()
                sock = None
                self.assertTrue(wait_until(lambda: not broker.client_snapshot()))
            output = logs.getvalue()
            self.assertIn("CONNECT clientID=3", output)
            self.assertIn("topic=GameStatus QoS=1", output)
            self.assertIn("topic=Event QoS=0", output)
            self.assertIn("断开 clientID=3", output)
        finally:
            if sock is not None:
                sock.close()
            broker.stop()


class UdpProxyTests(unittest.TestCase):
    def setUp(self):
        self.sink = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sink.bind(("127.0.0.1", 0))
        self.sink.settimeout(0.1)
        self.addCleanup(self.sink.close)
        self.source = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(self.source.close)

    def start_proxy(self, **kwargs):
        target_port = self.sink.getsockname()[1]
        proxy = weaknet.WeaknetProxy(
            listen_host="127.0.0.1", listen_port=0,
            target_host="127.0.0.1", target_port=target_port,
            stats_interval=0, **kwargs)
        proxy.start()
        self.addCleanup(proxy.stop)
        self.assertTrue(proxy.wait_ready())
        return proxy

    def send_packets(self, proxy, count):
        packets = []
        for index in range(count):
            payload = b"payload-%d" % index
            packet = struct.pack(">HHI", index + 1, 0, 100 + index) + payload
            packets.append(packet)
            self.source.sendto(packet, ("127.0.0.1", proxy.bound_port))
        return packets

    def receive_packets(self, count, timeout=3.0):
        received = []
        deadline = time.monotonic() + timeout
        while len(received) < count and time.monotonic() < deadline:
            try:
                data, _addr = self.sink.recvfrom(65535)
                received.append(data)
            except socket.timeout:
                continue
        return received

    def test_normal_forward_is_byte_identical(self):
        proxy = self.start_proxy(seed=3)
        sent = self.send_packets(proxy, 5)
        received = self.receive_packets(5)
        self.assertEqual(received, sent)
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 5))
        self.assertEqual(proxy.stats, {
            "received": 5, "forwarded": 5, "dropped": 0, "duplicated": 0,
            "reordered": 0, "delayed": 0, "bad_length": 0, "frame_skip": 0,
        })

    def test_loss_drop_count(self):
        proxy = self.start_proxy(loss_rate=1.0)
        self.send_packets(proxy, 3)
        self.assertTrue(wait_until(lambda: proxy.stats["received"] == 3))
        self.assertTrue(wait_until(lambda: proxy.stats["dropped"] == 3))
        time.sleep(0.1)
        self.assertEqual(proxy.stats["forwarded"], 0)

    def test_burst_loss_and_delay_counters(self):
        proxy = self.start_proxy(delay_ms=5, seed=11)
        proxy._burst_remaining = 2
        self.send_packets(proxy, 4)
        received = self.receive_packets(2)
        self.assertEqual(len(received), 2)
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 2))
        self.assertEqual(proxy.stats["dropped"], 2)
        self.assertEqual(proxy.stats["delayed"], 2)

    def test_duplicate_count_and_payload(self):
        proxy = self.start_proxy(duplicate_rate=1.0)
        sent = self.send_packets(proxy, 3)
        received = self.receive_packets(6)
        self.assertEqual(len(received), 6)
        self.assertTrue(wait_until(lambda: proxy.stats["forwarded"] == 6))
        self.assertEqual(proxy.stats["duplicated"], 3)
        self.assertEqual(sorted(received), sorted(sent * 2))

    def test_bad_length_and_frame_skip_only_touch_headers(self):
        proxy = self.start_proxy(bad_length_rate=1.0, frame_skip_rate=1.0)
        original = self.send_packets(proxy, 1)[0]
        received = self.receive_packets(1)[0]
        self.assertTrue(wait_until(lambda: proxy.stats["bad_length"] == 1))
        self.assertTrue(wait_until(lambda: proxy.stats["frame_skip"] == 1))
        self.assertEqual(len(received), len(original))
        old_frame, old_shard, old_length = struct.unpack(">HHI", original[:8])
        new_frame, new_shard, new_length = struct.unpack(">HHI", received[:8])
        self.assertNotEqual(new_frame, old_frame)
        self.assertNotEqual(new_length, old_length)
        self.assertEqual(new_shard, old_shard)
        self.assertEqual(received[8:], original[8:])

    def test_reorder_delay_and_seed_reproducibility(self):
        proxy = self.start_proxy(reorder_window=4, seed=9)
        sent = self.send_packets(proxy, 4)
        received = self.receive_packets(4)
        self.assertEqual(len(received), 4)
        self.assertNotEqual([item[:2] for item in received], [item[:2] for item in sent])
        self.assertTrue(wait_until(lambda: proxy.stats["reordered"] >= 1))

        def mutated_with_seed(seed):
            instance = weaknet.WeaknetProxy(
                bad_length_rate=1.0, frame_skip_rate=1.0, seed=seed)
            packet = struct.pack(">HHI", 10, 2, 1234) + b"x"
            return instance._mutate(packet)[0]

        self.assertEqual(mutated_with_seed(42), mutated_with_seed(42))

    def test_cli_duration_emits_final_json_and_exits(self):
        target = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        target.bind(("127.0.0.1", 0))
        target_port = target.getsockname()[1]
        target.close()
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
        result = subprocess.run(
            [sys.executable, "-B", str(ROOT / "tools" / "udp_weaknet_proxy.py"),
             "--listen-port", "0", "--target-port", str(target_port),
             "--duration", "0.15", "--stats-interval", "0", "--seed", "7"],
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, msg=result.stderr)
        lines = [line for line in result.stdout.splitlines() if line.strip()]
        final = json.loads(lines[-1])
        self.assertEqual(final["event"], "final")
        for key in weaknet.STATS_KEYS:
            self.assertIn(key, final)


if __name__ == "__main__":
    unittest.main(verbosity=2)
