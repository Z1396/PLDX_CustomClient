#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""确定性 UDP 弱网代理（仅使用 Python 标准库）。

视频分片协议头为 8 字节、网络序：
    uint16 frame_id | uint16 shard_id | uint32 frame_bytes | payload

用法示例：
    python3 tools/udp_weaknet_proxy.py --listen-port 3335 \
        --target-host 127.0.0.1 --target-port 3334 \
        --loss-rate 0.02 --duplicate-rate 0.01 --delay-ms 20 \
        --reorder-window 4 --seed 7

--loss-rate：每个数据包的独立丢弃概率。
--burst-loss：每个数据包开启一次连续丢包突发的概率。
--burst-length：每次突发连续丢弃的数据包数（默认 3）。
--duplicate-rate：未丢弃原始包额外复制一份的概率。
--reorder-window：按 N 个数据包为一组随机旋转发送顺序；0/1 关闭。
--delay-ms：每个实际发送的数据报（含复制包）固定延迟毫秒数。
--bad-length-rate：篡改 [4:8] 的整帧长度字段的概率。
--frame-skip-rate：把 [0:2] 的帧号向前跳变 1~255 的概率。
--duration：运行秒数，0 表示直到 Ctrl-C/SIGTERM；退出前排空延迟队列。

统计每秒以一行 JSON 输出，退出时再输出一行最终 JSON。所有随机决策使用
random.Random(seed)，相同输入顺序与 seed 可复现。
"""

import argparse
import heapq
import json
import math
import random
import select
import signal
import socket
import struct
import sys
import threading
import time


STATS_KEYS = (
    "received", "forwarded", "dropped", "duplicated", "reordered",
    "delayed", "bad_length", "frame_skip",
)


def _probability(value):
    try:
        value = float(value)
    except (TypeError, ValueError):
        raise argparse.ArgumentTypeError("必须是 0~1 的数字")
    if not math.isfinite(value) or not 0.0 <= value <= 1.0:
        raise argparse.ArgumentTypeError("必须是 0~1 的有限数字")
    return value


class WeaknetProxy:
    """接收 UDP 数据报，按配置注入故障后转发到目标。"""

    def __init__(self, listen_host="127.0.0.1", listen_port=3335,
                 target_host="127.0.0.1", target_port=3334,
                 loss_rate=0.0, burst_loss=0.0, burst_length=3,
                 duplicate_rate=0.0, reorder_window=0, delay_ms=0,
                 bad_length_rate=0.0, frame_skip_rate=0.0, seed=1,
                 stats_interval=1.0, duration=0.0):
        if not 0 <= int(listen_port) <= 65535 or not 0 <= int(target_port) <= 65535:
            raise ValueError("端口必须在 0~65535 范围")
        for name, value in (("loss_rate", loss_rate),
                            ("duplicate_rate", duplicate_rate),
                            ("bad_length_rate", bad_length_rate),
                            ("frame_skip_rate", frame_skip_rate)):
            value = float(value)
            if not math.isfinite(value) or not 0.0 <= value <= 1.0:
                raise ValueError("%s 必须是 0~1 的有限数字" % name)
        burst_loss = float(burst_loss)
        if not math.isfinite(burst_loss) or burst_loss < 0:
            raise ValueError("burst_loss 必须是非负有限数字")
        if burst_loss > 1.0:
            # 兼容把 --burst-loss N 直接当作连续丢包长度的用法。
            if not burst_loss.is_integer():
                raise ValueError("burst_loss >1 时必须是整数突发长度")
            burst_length = int(burst_loss)
            burst_loss = 1.0
        if int(burst_length) < 1:
            raise ValueError("burst_length 必须 >=1")
        if int(reorder_window) < 0:
            raise ValueError("reorder_window 必须 >=0")
        if float(delay_ms) < 0 or not math.isfinite(float(delay_ms)):
            raise ValueError("delay_ms 必须是非负有限数字")
        if float(stats_interval) < 0 or not math.isfinite(float(stats_interval)):
            raise ValueError("stats_interval 必须是非负有限数字")

        self.listen_host = listen_host
        self.listen_port = int(listen_port)
        self.target_host = target_host
        self.target_port = int(target_port)
        self.loss_rate = float(loss_rate)
        self.burst_loss = float(burst_loss)
        self.burst_length = int(burst_length)
        self.duplicate_rate = float(duplicate_rate)
        self.reorder_window = int(reorder_window)
        self.delay_ms = float(delay_ms)
        self.bad_length_rate = float(bad_length_rate)
        self.frame_skip_rate = float(frame_skip_rate)
        self.seed = seed
        self.stats_interval = float(stats_interval)
        self.duration = float(duration)
        self.rng = random.Random(seed)

        self.stats = {key: 0 for key in STATS_KEYS}
        self._burst_remaining = 0
        self._reorder_buffer = []
        self._delay_heap = []
        self._serial = 0
        self._received_sequence = 0
        self._max_sent_sequence = -1
        self._stop = threading.Event()
        self._ready = threading.Event()
        self._thread = None
        self._rx = None
        self._tx = None
        self._bind_error = None

    # ---- 生命周期 ----

    def start(self):
        self._thread = threading.Thread(target=self.run, name="udp-weaknet", daemon=True)
        self._thread.start()
        return self

    def wait_ready(self, timeout=3.0):
        self._ready.wait(timeout)
        if not self._ready.is_set():
            return False
        return self._bind_error is None

    def stop(self, timeout=3.0):
        self._stop.set()
        if self._rx is not None:
            try:
                self._rx.close()
            except OSError:
                pass
        if self._thread is not None and self._thread.is_alive():
            self._thread.join(timeout=timeout)
        if self._tx is not None:
            try:
                self._tx.close()
            except OSError:
                pass

    @property
    def bound_port(self):
        if self._rx is None:
            return self.listen_port
        return self._rx.getsockname()[1]

    def snapshot(self):
        return dict(self.stats)

    def print_stats(self, final=False):
        record = {"event": "final" if final else "stats"}
        record.update(self.stats)
        print(json.dumps(record, sort_keys=True), flush=True)

    # ---- 数据报处理 ----

    def _mutate(self, packet):
        """按概率修改 8 字节视频头；返回 (新包, bad_length, frame_skip)。"""
        data = bytearray(packet)
        bad_length = False
        frame_skip = False
        if len(data) >= 8 and self.rng.random() < self.bad_length_rate:
            old_length = struct.unpack(">I", data[4:8])[0]
            new_length = (old_length + 0x10000 + self.rng.randrange(1, 256)) & 0xFFFFFFFF
            if new_length == old_length:
                new_length = old_length ^ 0xFFFFFFFF
            data[4:8] = struct.pack(">I", new_length)
            bad_length = True
        if len(data) >= 4 and self.rng.random() < self.frame_skip_rate:
            old_frame = struct.unpack(">H", data[0:2])[0]
            jump = self.rng.randint(1, 255)
            new_frame = (old_frame + jump) & 0xFFFF
            if new_frame == old_frame:
                new_frame = (old_frame + 1) & 0xFFFF
            data[0:2] = struct.pack(">H", new_frame)
            frame_skip = True
        return bytes(data), bad_length, frame_skip

    def _should_drop(self):
        if self._burst_remaining > 0:
            self._burst_remaining -= 1
            return True
        if self.rng.random() < self.burst_loss:
            self._burst_remaining = self.burst_length - 1
            return True
        return self.rng.random() < self.loss_rate

    def _schedule(self, packet, sequence):
        if self.reorder_window > 1:
            self._reorder_buffer.append((packet, sequence))
            if len(self._reorder_buffer) >= self.reorder_window:
                self._flush_reorder()
        else:
            self._enqueue_delayed(packet, sequence)

    def _flush_reorder(self):
        if not self._reorder_buffer:
            return
        batch = self._reorder_buffer
        self._reorder_buffer = []
        if len(batch) > 1:
            # 随机旋转而不是完全 shuffle：既保证顺序确实变化，又可由 seed 复现。
            offset = self.rng.randrange(1, len(batch))
            batch = batch[offset:] + batch[:offset]
        for packet, sequence in batch:
            self._enqueue_delayed(packet, sequence)

    def _enqueue_delayed(self, packet, sequence):
        self._serial += 1
        due = time.monotonic() + self.delay_ms / 1000.0
        if self.delay_ms > 0:
            self.stats["delayed"] += 1
        heapq.heappush(self._delay_heap, (due, self._serial, packet, sequence))

    def _transmit(self, packet, sequence):
        try:
            self._tx.sendto(packet, (self.target_host, self.target_port))
            self.stats["forwarded"] += 1
            if sequence < self._max_sent_sequence:
                self.stats["reordered"] += 1
            else:
                self._max_sent_sequence = sequence
        except OSError as exc:
            print("[udp-proxy] 转发失败: %s" % exc, file=sys.stderr, flush=True)

    def _send_due(self, now):
        while self._delay_heap and self._delay_heap[0][0] <= now:
            _, _, packet, sequence = heapq.heappop(self._delay_heap)
            self._transmit(packet, sequence)

    def _handle_packet(self, packet):
        self.stats["received"] += 1
        sequence = self._received_sequence
        self._received_sequence += 1
        if self._should_drop():
            self.stats["dropped"] += 1
            return
        packet, bad_length, frame_skip = self._mutate(packet)
        if bad_length:
            self.stats["bad_length"] += 1
        if frame_skip:
            self.stats["frame_skip"] += 1
        self._schedule(packet, sequence)
        if self.rng.random() < self.duplicate_rate:
            self.stats["duplicated"] += 1
            # 复制包共享原包 seq，用于统计它是否晚于更靠后的数据包。
            self._schedule(packet, sequence)

    # ---- 主循环 ----

    def run(self):
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._rx, self._tx = rx, tx
        try:
            rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            rx.bind((self.listen_host, self.listen_port))
        except OSError as exc:
            self._bind_error = exc
            self._ready.set()
            print("[udp-proxy] 监听 %s:%d 失败: %s"
                  % (self.listen_host, self.listen_port, exc), file=sys.stderr, flush=True)
            rx.close()
            tx.close()
            return
        self.listen_port = rx.getsockname()[1]
        self._ready.set()
        print(json.dumps({"event": "listening", "listen": [self.listen_host, self.listen_port],
                          "target": [self.target_host, self.target_port],
                          "seed": self.seed}, sort_keys=True), flush=True)

        started = time.monotonic()
        next_stats = started + self.stats_interval if self.stats_interval > 0 else None
        try:
            while not self._stop.is_set():
                now = time.monotonic()
                if self.duration > 0 and now - started >= self.duration:
                    break
                self._send_due(now)
                if next_stats is not None and now >= next_stats:
                    self.print_stats()
                    next_stats = now + self.stats_interval
                timeout = 0.1
                if self._delay_heap:
                    timeout = min(timeout, max(0.0, self._delay_heap[0][0] - now))
                if next_stats is not None:
                    timeout = min(timeout, max(0.0, next_stats - now))
                if self.duration > 0:
                    timeout = min(timeout, max(0.0, started + self.duration - now))
                timeout = max(0.0, min(timeout, 0.1))
                try:
                    readable, _, _ = select.select([rx], [], [], timeout)
                except (OSError, ValueError):
                    break
                if readable:
                    try:
                        packet, _addr = rx.recvfrom(65535)
                    except OSError:
                        break
                    self._handle_packet(packet)
        finally:
            # 正常超时则按实际延迟排空；收到停止信号则立即尽力发送剩余包。
            self.drain()
            rx.close()
            tx.close()
            self.print_stats(final=True)

    def drain(self):
        """退出前立即排空乱序缓冲和尚未到期的延迟队列，避免静默丢包。"""
        self._flush_reorder()
        pending = sorted(self._delay_heap, key=lambda item: item[1])
        self._delay_heap.clear()
        for _, _, packet, sequence in pending:
            self._transmit(packet, sequence)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="确定性 UDP 视频分片弱网代理")
    parser.add_argument("--listen-host", default="127.0.0.1", help="监听地址，默认 127.0.0.1")
    parser.add_argument("--listen-port", type=int, default=3335, help="监听端口，默认 3335；0 表示临时端口")
    parser.add_argument("--target-host", default="127.0.0.1", help="目标地址，默认 127.0.0.1")
    parser.add_argument("--target-port", type=int, default=3334, help="目标端口，默认 3334")
    parser.add_argument("--loss-rate", type=_probability, default=0.0, help="独立丢包概率 0~1")
    parser.add_argument("--burst-loss", type=float, default=0.0,
                        help="0~1：每个包开启连续丢包突发的概率；>1 时视为固定突发长度"
                             "（等价于触发概率 1 + 该 --burst-length）")
    parser.add_argument("--burst-length", type=int, default=3, help="每次突发丢弃的包数，默认 3")
    parser.add_argument("--duplicate-rate", type=_probability, default=0.0, help="复制概率 0~1")
    parser.add_argument("--reorder-window", type=int, default=0,
                        help="按 N 个包一组随机旋转顺序；0/1 关闭，建议 4~8")
    parser.add_argument("--delay-ms", type=float, default=0.0, help="固定转发延迟毫秒数")
    parser.add_argument("--bad-length-rate", type=_probability, default=0.0,
                        help="篡改 UDP 8 字节头中 uint32 整帧长度 [4:8] 的概率")
    parser.add_argument("--frame-skip-rate", type=_probability, default=0.0,
                        help="把 uint16 帧号 [0:2] 向前跳变 1~255 的概率")
    parser.add_argument("--seed", type=int, default=1, help="随机种子，默认 1")
    parser.add_argument("--duration", type=float, default=0.0,
                        help="运行秒数；默认 0 表示持续运行，退出前排空延迟包")
    parser.add_argument("--stats-interval", type=float, default=1.0,
                        help="周期统计间隔秒数，默认 1.0；0 表示只输出退出统计")
    args = parser.parse_args(argv)
    if args.duration < 0 or not math.isfinite(args.duration):
        parser.error("--duration 必须是非负有限数字")

    try:
        proxy = WeaknetProxy(
            listen_host=args.listen_host, listen_port=args.listen_port,
            target_host=args.target_host, target_port=args.target_port,
            loss_rate=args.loss_rate, burst_loss=args.burst_loss,
            burst_length=args.burst_length, duplicate_rate=args.duplicate_rate,
            reorder_window=args.reorder_window, delay_ms=args.delay_ms,
            bad_length_rate=args.bad_length_rate,
            frame_skip_rate=args.frame_skip_rate, seed=args.seed,
            stats_interval=args.stats_interval, duration=args.duration)
    except ValueError as exc:
        parser.error(str(exc))

    def request_stop(_signum, _frame):
        proxy.stop()

    # 仅主线程能安装信号处理器；作为库被测试导入时跳过。
    if threading.current_thread() is threading.main_thread():
        signal.signal(signal.SIGINT, request_stop)
        signal.signal(signal.SIGTERM, request_stop)
    proxy.start()
    if not proxy.wait_ready():
        return 1
    try:
        while proxy._thread is not None and proxy._thread.is_alive():
            proxy._thread.join(timeout=0.2)
    except KeyboardInterrupt:
        proxy.stop()
    finally:
        proxy.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
