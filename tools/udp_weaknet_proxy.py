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

# 标准库：命令行解析。
import argparse
# 标准库：最小堆调度延迟队列。
import heapq
# 标准库：JSON 输出。
import json
# 标准库：浮点有限性判断。
import math
# 标准库：确定性随机源。
import random
# 标准库：select I/O 多路复用。
import select
# 标准库：信号注册。
import signal
# 标准库：UDP 套接字。
import socket
# 标准库：二进制头打包解包。
import struct
# 标准库：解释器路径与退出码。
import sys
# 标准库：后台线程与事件。
import threading
# 标准库：单调时钟与休眠。
import time


# 统计字典包含的全部计数器键。
STATS_KEYS = (
    # 统计字段续行：接收与转发计数。
    "received", "forwarded", "dropped", "duplicated", "reordered",
    # 统计字段续行：延迟与坏长度等计数。
    "delayed", "bad_length", "frame_skip",
# 统计键列表结束。
)


# argparse 类型转换器：校验概率是 0~1 的有限浮点。
def _probability(value):
    """argparse 类型转换器：校验概率必须是 0~1 的有限浮点数。

    Args:
        value: 命令行传入的字符串，也可由测试直接传入数值。

    Returns:
        转换后的 float 概率。

    Raises:
        argparse.ArgumentTypeError: 无法转换、为 NaN/Infinity 或超出 [0, 1]。
    """
    # 尝试把输入转换为浮点。
    try:
        # 先统一转 float，字符串 "0.2" 与数值 0.2 都可接受。
        value = float(value)
    # 转换失败时抛出 argparse 参数错误。
    except (TypeError, ValueError):
        # 概率参数校验失败异常。
        raise argparse.ArgumentTypeError("必须是 0~1 的数字")
    # NaN 比较均为 False，因此必须先用 isfinite 明确拒绝。
    if not math.isfinite(value) or not 0.0 <= value <= 1.0:
        # 概率必须为 0~1 的有限数。
        raise argparse.ArgumentTypeError("必须是 0~1 的有限数字")
    # 校验通过返回概率值。
    return value


# 接收 UDP 数据报并按配置注入弱网故障的代理类。
class WeaknetProxy:
    """接收 UDP 数据报，按配置注入丢包、重复、乱序、延迟和头字段损坏。

    代理在独立线程运行，原始数据报按接收顺序获得序号；随机决策均来自
    ``random.Random(seed)``。``stop()`` 可由信号处理函数或测试调用，
    线程退出时会排空尚未发送的乱序/延迟缓冲并输出最终统计。
    """

    # 构造函数参数：监听地址与端口。
    def __init__(self, listen_host="127.0.0.1", listen_port=3335,
                 # 构造参数：目标地址与端口。
                 target_host="127.0.0.1", target_port=3334,
                 # 构造函数参数续行：故障注入配置。
                 loss_rate=0.0, burst_loss=0.0, burst_length=3,
                 # 构造函数参数续行：采样与时长配置。
                 duplicate_rate=0.0, reorder_window=0, delay_ms=0,
                 # 构造函数参数续行：随机种子与统计间隔。
                 bad_length_rate=0.0, frame_skip_rate=0.0, seed=1,
                 # 构造函数参数续行：总运行时长。
                 stats_interval=1.0, duration=0.0):
        """校验全部参数并初始化代理状态（尚不创建 socket/线程）。

        Args:
            listen_host/listen_port: 本地监听地址与 UDP 端口，0 表示临时端口。
            target_host/target_port: 下游接收端地址与端口。
            loss_rate: 每个数据包的独立丢包概率，范围 [0, 1]。
            burst_loss: [0,1] 时表示每包触发连续丢包突发的概率；大于 1 的
                整数按兼容写法解释为固定突发长度，并将触发概率设为 1。
            burst_length: 每次突发连续丢弃的包数，至少为 1。
            duplicate_rate: 未丢弃包额外复制一份的概率，范围 [0, 1]。
            reorder_window: 乱序分组大小；0/1 关闭，大于 1 时组内随机旋转。
            delay_ms: 每个实际发送数据报（含复制包）的固定延迟毫秒数。
            bad_length_rate: 篡改视频头 [4:8] 整帧长度的概率。
            frame_skip_rate: 将视频头 [0:2] 帧号向前跳变的概率。
            seed: 确定性随机种子。
            stats_interval: 周期统计秒数；0 表示只输出最终统计。
            duration: 运行秒数；0 表示直到 stop()/信号才退出。

        Raises:
            ValueError: 端口、概率、突发长度、乱序窗口、延迟或统计间隔非法；
                duration 由命令行入口 main() 另行校验。
        """
        # 端口在转换为 int 后检查；实际 bind 错误由运行线程记录到 _bind_error。
        if not 0 <= int(listen_port) <= 65535 or not 0 <= int(target_port) <= 65535:
            # 校验端口范围。
            raise ValueError("端口必须在 0~65535 范围")
        # 遍历各概率参数做范围校验。
        for name, value in (("loss_rate", loss_rate),
                            # 概率参数：复制率。
                            ("duplicate_rate", duplicate_rate),
                            # 概率参数：坏长度率。
                            ("bad_length_rate", bad_length_rate),
                            # 概率参数：跳帧率。
                            ("frame_skip_rate", frame_skip_rate)):
            # 统一转换为浮点后校验概率区间。
            value = float(value)
            # 非有限值或越界均拒绝。
            if not math.isfinite(value) or not 0.0 <= value <= 1.0:
                # 概率参数非有限数时抛错。
                raise ValueError("%s 必须是 0~1 的有限数字" % name)
        # 规范化突发丢包概率。
        burst_loss = float(burst_loss)
        # 必须为非负有限数。
        if not math.isfinite(burst_loss) or burst_loss < 0:
            # burst_loss 必须非负有限。
            raise ValueError("burst_loss 必须是非负有限数字")
        # 大于 1 时兼容解释为固定突发长度。
        if burst_loss > 1.0:
            # 兼容把 --burst-loss N 直接当作连续丢包长度的用法。
            if not burst_loss.is_integer():
                # burst_loss 大于 1 时须为整数。
                raise ValueError("burst_loss >1 时必须是整数突发长度")
            # 记录兼容转换后的突发长度。
            burst_length = int(burst_loss)
            # 触发概率视为恒为 1。
            burst_loss = 1.0
        # 突发长度至少为 1。
        if int(burst_length) < 1:
            # burst_length 至少为 1。
            raise ValueError("burst_length 必须 >=1")
        # 乱序窗口不得为负。
        if int(reorder_window) < 0:
            # reorder_window 必须非负。
            raise ValueError("reorder_window 必须 >=0")
        # 延迟必须是非负有限数。
        if float(delay_ms) < 0 or not math.isfinite(float(delay_ms)):
            # delay_ms 必须非负有限。
            raise ValueError("delay_ms 必须是非负有限数字")
        # 统计间隔必须是非负有限数。
        if float(stats_interval) < 0 or not math.isfinite(float(stats_interval)):
            # stats_interval 必须非负有限。
            raise ValueError("stats_interval 必须是非负有限数字")

        # 保存监听地址。
        self.listen_host = listen_host
        # 保存监听端口（已转 int）。
        self.listen_port = int(listen_port)
        # 保存目标地址。
        self.target_host = target_host
        # 保存目标端口（已转 int）。
        self.target_port = int(target_port)
        # 保存独立丢包概率。
        self.loss_rate = float(loss_rate)
        # 保存突发丢包概率。
        self.burst_loss = float(burst_loss)
        # 保存突发长度。
        self.burst_length = int(burst_length)
        # 保存复制概率。
        self.duplicate_rate = float(duplicate_rate)
        # 保存乱序分组窗口。
        self.reorder_window = int(reorder_window)
        # 保存固定延迟毫秒数。
        self.delay_ms = float(delay_ms)
        # 保存长度篡改概率。
        self.bad_length_rate = float(bad_length_rate)
        # 保存帧号跳变概率。
        self.frame_skip_rate = float(frame_skip_rate)
        # 保存随机种子。
        self.seed = seed
        # 保存周期统计间隔。
        self.stats_interval = float(stats_interval)
        # 保存总运行时长。
        self.duration = float(duration)
        # 初始化确定性随机数发生器。
        self.rng = random.Random(seed)

        # 初始化全部统计计数器为 0。
        self.stats = {key: 0 for key in STATS_KEYS}
        # 当前连续丢包突发剩余名额。
        self._burst_remaining = 0
        # 乱序窗口缓冲。
        self._reorder_buffer = []
        # 延迟发送最小堆。
        self._delay_heap = []
        # 堆元素稳定序号。
        self._serial = 0
        # 原始接收序号计数。
        self._received_sequence = 0
        # 已发送的最大原始序号。
        self._max_sent_sequence = -1
        # 停止事件。
        self._stop = threading.Event()
        # 监听就绪事件。
        self._ready = threading.Event()
        # 后台代理线程句柄。
        self._thread = None
        # 接收 socket。
        self._rx = None
        # 发送 socket。
        self._tx = None
        # 绑定失败时保存的异常。
        self._bind_error = None

    # ---- 生命周期 ----

    def start(self):
        """启动后台代理线程。

        Returns:
            self，便于以 ``proxy = WeaknetProxy(...).start()`` 链式使用。
        """
        # daemon 防止调用方忘记 join 时阻止解释器退出；资源仍由 stop() 主动清理。
        self._thread = threading.Thread(target=self.run, name="udp-weaknet", daemon=True)
        # 启动后台代理线程。
        self._thread.start()
        # 返回 self 便于链式调用。
        return self

    # 等待监听 socket 完成绑定。
    def wait_ready(self, timeout=3.0):
        """等待监听 socket 完成绑定。

        Args:
            timeout: 最多等待秒数。

        Returns:
            True 表示已就绪且无 bind 错误；超时或绑定失败返回 False，
            具体异常保存在 ``_bind_error`` 并已由 run() 打印。
        """
        # 等待 ready 事件，最多 timeout 秒。
        self._ready.wait(timeout)
        # 超时仍未就绪。
        if not self._ready.is_set():
            # 返回 False 表示未就绪。
            return False
        # 就绪且无绑定错误才返回 True。
        return self._bind_error is None

    # 请求停止、唤醒接收循环并等待线程退出。
    def stop(self, timeout=3.0):
        """请求停止、唤醒阻塞中的接收循环并等待线程退出。

        Args:
            timeout: join 后台线程的最长秒数；超时后不强制杀死线程。

        Note:
            重复调用是安全的。先关闭接收 socket 使 select/recvfrom 尽快返回，
            线程的 finally 会排空队列、关闭发送 socket 并打印 final 统计；
            join 后再次关闭发送 socket，兜底处理线程尚未完成的情况。
        """
        # 置停止标志。
        self._stop.set()
        # 关闭接收 socket 以唤醒 select/recv。
        if self._rx is not None:
            # 尝试关闭接收 socket。
            try:
                # 关闭另一个线程正在 select/recv 的 socket 是这里使用的唤醒手段。
                self._rx.close()
            # 已关闭时忽略。
            except OSError:
                # 忽略 OSError。
                pass
        # 线程存在且仍在运行则 join。
        if self._thread is not None and self._thread.is_alive():
            # 等待线程退出。
            self._thread.join(timeout=timeout)
        # join 后兜底关闭发送 socket。
        if self._tx is not None:
            # 尝试关闭发送 socket。
            try:
                # 关闭发送 socket。
                self._tx.close()
            # 已关闭时忽略。
            except OSError:
                # 忽略 OSError。
                pass

    # 实际监听端口查询属性。
    @property
    # 返回实际监听端口。
    def bound_port(self):
        """返回实际监听端口；端口 0 时可在 wait_ready() 后取得内核分配值。"""
        # 尚未创建 socket：返回配置值。
        if self._rx is None:
            # 线程尚未创建 socket，只能返回配置值。
            return self.listen_port
        # 返回内核分配的端口。
        return self._rx.getsockname()[1]

    # 返回当前统计字典的浅拷贝。
    def snapshot(self):
        """返回当前统计字典的浅拷贝，避免调用方直接修改内部计数。"""
        # 复制字典避免外部修改内部计数。
        return dict(self.stats)

    # 以单行 JSON 打印当前统计。
    def print_stats(self, final=False):
        """以单行 JSON 打印当前统计。

        Args:
            final: True 时 event 为 ``final``，否则为周期性 ``stats``。
        """
        # 统计记录类型：final 或 stats。
        record = {"event": "final" if final else "stats"}
        # 写入全部计数器字段。
        record.update(self.stats)
        # flush 让重定向到日志文件的周期统计及时可见。
        print(json.dumps(record, sort_keys=True), flush=True)

    # ---- 数据报处理 ----

    def _mutate(self, packet):
        """按概率修改 8 字节视频头中的整帧长度和帧号。

        Args:
            packet: 原始 UDP 数据报；不足相应字段长度时跳过对应篡改。

        Returns:
            ``(新包字节串, 是否改了长度, 是否改了帧号)``。两个随机判定独立，
            因此同一包可能同时发生两种修改；未修改时也会复制并返回 bytes。
        """
        # 按概率篡改 8 字节视频头字段。
        data = bytearray(packet)
        # 标记是否篡改整帧长度。
        bad_length = False
        # 标记是否篡改帧号。
        frame_skip = False
        # [4:8] 是大端 uint32 frame_total_bytes，只在完整存在时篡改。
        if len(data) >= 8 and self.rng.random() < self.bad_length_rate:
            # 读取原负载中的整帧长度字段。
            old_length = struct.unpack(">I", data[4:8])[0]
            # 加 64KiB 以上的扰动并回绕，尽量产生明显但仍可解析的错误长度。
            new_length = (old_length + 0x10000 + self.rng.randrange(1, 256)) & 0xFFFFFFFF
            # 极端回绕时按位取反保证变化。
            if new_length == old_length:
                # 极端回绕兜底：按位取反，保证字段确实改变。
                new_length = old_length ^ 0xFFFFFFFF
            # 写回被篡改的整帧长度字段。
            data[4:8] = struct.pack(">I", new_length)
            # 标记长度已篡改。
            bad_length = True
        # [0:2] 是大端 uint16 frame_id；至少 4 字节才进入视频头判定。
        if len(data) >= 4 and self.rng.random() < self.frame_skip_rate:
            # 读取原负载中的帧号字段。
            old_frame = struct.unpack(">H", data[0:2])[0]
            # 随机跳变 1~255。
            jump = self.rng.randint(1, 255)
            # 按 u16 回绕得到新帧号。
            new_frame = (old_frame + jump) & 0xFFFF
            # 跳变后若与原值相同则兜底加 1。
            if new_frame == old_frame:
                # 与长度篡改相同，避免随机结果恰好无变化。
                new_frame = (old_frame + 1) & 0xFFFF
            # 写回被篡改的帧号字段。
            data[0:2] = struct.pack(">H", new_frame)
            # 标记帧号已篡改。
            frame_skip = True
        # 返回新包与两项篡改标记。
        return bytes(data), bad_length, frame_skip

    # 决定当前包是否丢弃（优先消耗突发）。
    def _should_drop(self):
        """决定当前包是否丢弃，优先消耗连续丢包突发。

        Returns:
            True=丢弃；False=继续走修改/调度流程。

        Note:
            突发进行中每个包都丢弃；非突发状态先按 burst_loss 决定是否开启
            新突发，未开启时再按 loss_rate 做独立丢包判定。
        """
        # 突发进行中：消耗名额并必丢。
        if self._burst_remaining > 0:
            # 已开启的突发：消耗一个剩余名额，本包必丢。
            self._burst_remaining -= 1
            # 返回 True 表示丢弃。
            return True
        # 非突发状态按概率开启新突发。
        if self.rng.random() < self.burst_loss:
            # 当前包作为突发第一个丢弃包，后续还需丢弃 burst_length-1 个。
            self._burst_remaining = self.burst_length - 1
            # 当前包作为突发首包丢弃。
            return True
        # 没有突发时执行独立随机丢包。
        return self.rng.random() < self.loss_rate

    # 把未丢弃包送入乱序窗口或延迟队列。
    def _schedule(self, packet, sequence):
        """把未丢弃包送入乱序窗口或直接进入延迟队列。

        Args:
            packet: 可能已篡改的数据报。
            sequence: 原始接收序号，复制包与原包共享同一序号。
        """
        # 开启乱序窗口时先缓存。
        if self.reorder_window > 1:
            # 先积累一个窗口，窗口满后整组旋转并进入延迟队列。
            self._reorder_buffer.append((packet, sequence))
            # 窗口满后刷新整组。
            if len(self._reorder_buffer) >= self.reorder_window:
                # 整组旋转后送入延迟队列。
                self._flush_reorder()
        # 关闭乱序时直接进入延迟队列。
        else:
            # 0/1 表示关闭乱序，不改变进入延迟堆的先后顺序。
            self._enqueue_delayed(packet, sequence)

    # 将当前乱序组随机旋转后送入延迟队列。
    def _flush_reorder(self):
        """将当前乱序组随机旋转后送入延迟队列；空组直接返回。"""
        # 空组直接返回。
        if not self._reorder_buffer:
            # 取出并清空原缓冲区。
            return
        # 取出并清空原缓冲区，后续新包从空组重新积累。
        batch = self._reorder_buffer
        # 回放完毕后缓冲区为空。
        self._reorder_buffer = []
        # 多元素才需要旋转。
        if len(batch) > 1:
            # 随机旋转而不是完全 shuffle：既保证顺序确实变化，又可由 seed 复现。
            offset = self.rng.randrange(1, len(batch))
            # 随机旋转并保持 seed 可复现。
            batch = batch[offset:] + batch[:offset]
        # 按旋转偏移重新排列。
        for packet, sequence in batch:
            # 逐包送入延迟队列。
            self._enqueue_delayed(packet, sequence)

    # 按固定延迟计算到期时间并放入最小堆。
    def _enqueue_delayed(self, packet, sequence):
        """按固定延迟计算到期时间并放入最小堆。

        Args:
            packet: 待发送数据报。
            sequence: 原始接收序号，仅用于乱序统计。
        """
        # serial 是同到期时间下的稳定 FIFO 次序，避免比较 packet 字节。
        self._serial += 1
        # 计算到期时间（monotonic 秒）。
        due = time.monotonic() + self.delay_ms / 1000.0
        # 配置了延迟才累计计数。
        if self.delay_ms > 0:
            # 统计：延迟发送包数。
            self.stats["delayed"] += 1
        # 堆元素：到期时间、入堆序号、数据报、原始接收序号。
        heapq.heappush(self._delay_heap, (due, self._serial, packet, sequence))

    # 向目标地址发送一个数据报。
    def _transmit(self, packet, sequence):
        """向目标地址发送一个数据报并更新转发/乱序计数。

        Args:
            packet: 已完成故障注入和调度的 UDP 负载。
            sequence: 原始接收序号；小于已发送最大序号时记为一次乱序。

        Note:
            单个 sendto 的 OSError 只打印警告，不终止代理主循环。
        """
        # 发送失败只告警，不终止代理循环。
        try:
            # 发送到目标地址。
            self._tx.sendto(packet, (self.target_host, self.target_port))
            # 统计：已转发包数。
            self.stats["forwarded"] += 1
            # 原始序号小于已发送最大值说明发生乱序。
            if sequence < self._max_sent_sequence:
                # 已有更大原始序号先发出，说明此包发生了重排/滞后。
                self.stats["reordered"] += 1
            # 记录新的最大原始序号。
            else:
                # 更新已发送最大序号。
                self._max_sent_sequence = sequence
        # 捕获发送异常。
        except OSError as exc:
            # 目标不可达等错误不能让后续所有测试包都停止转发。
            print("[udp-proxy] 转发失败: %s" % exc, file=sys.stderr, flush=True)

    # 发送延迟堆中所有到期数据报。
    def _send_due(self, now):
        """发送延迟堆中所有到期时间不晚于 now 的数据报。

        Args:
            now: 调用方取得的 monotonic 当前时间，单位秒。
        """
        # 堆顶是最早到期项；发送后继续检查新的堆顶。
        while self._delay_heap and self._delay_heap[0][0] <= now:
            # 弹出最早到期项。
            _, _, packet, sequence = heapq.heappop(self._delay_heap)
            # 转发该数据报并更新统计。
            self._transmit(packet, sequence)

    # 处理一个刚收到的 UDP 数据报。
    def _handle_packet(self, packet):
        """处理一个刚收到的 UDP 数据报：计数、丢包、篡改、复制与调度。

        Args:
            packet: ``recvfrom`` 返回的完整数据报，包含 8 字节视频头和负载。
        """
        # 统计：已接收包数。
        self.stats["received"] += 1
        # sequence 只按原始接收顺序递增，不受复制包数量影响。
        sequence = self._received_sequence
        # 为每个原始数据报分配递增序号。
        self._received_sequence += 1
        # 判断是否丢弃当前包。
        if self._should_drop():
            # 统计：丢包数。
            self.stats["dropped"] += 1
            # 丢包在字段篡改和复制之前发生，因此被丢包不增加后续计数。
            return
        # 按概率篡改字段。
        packet, bad_length, frame_skip = self._mutate(packet)
        # 累计长度篡改计数。
        if bad_length:
            # 统计：坏长度篡改包数。
            self.stats["bad_length"] += 1
        # 累计帧号跳变计数。
        if frame_skip:
            # 统计：跳帧包数。
            self.stats["frame_skip"] += 1
        # 原包先进入调度队列。
        self._schedule(packet, sequence)
        # 按概率复制一份。
        if self.rng.random() < self.duplicate_rate:
            # 统计：重复包数。
            self.stats["duplicated"] += 1
            # 复制包共享原包 seq，用于统计它是否晚于更靠后的数据包。
            self._schedule(packet, sequence)

    # ---- 主循环 ----

    def run(self):
        """运行接收/定时发送主循环，直到时长到期、stop() 或 socket 出错。

        Note:
            绑定失败会设置 ``_bind_error`` 与 ready 事件并直接返回。
            正常退出的 finally 会排空队列、关闭 rx/tx，并保证打印 final 统计；
            本方法在后台线程执行，不应由调用方再次 start 同一实例。
        """
        # rx 接收上游数据，tx 向目标转发；两者都是 IPv4 UDP socket。
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 创建接收与发送两个 UDP socket。
        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # 保存 socket 句柄供其他方法关闭。
        self._rx, self._tx = rx, tx
        # 绑定监听地址并处理失败。
        try:
            # 允许快速重启复用地址；是否真正可绑定仍由 bind 判定。
            rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            # 绑定本地监听地址。
            rx.bind((self.listen_host, self.listen_port))
        # 捕获绑定失败。
        except OSError as exc:
            # 保存异常供 wait_ready()/main() 判断，并唤醒等待者。
            self._bind_error = exc
            # 标记就绪并让等待者失败返回。
            self._ready.set()
            # 监听绑定失败时打印错误。
            print("[udp-proxy] 监听 %s:%d 失败: %s"
                  # 打印绑定失败错误。
                  % (self.listen_host, self.listen_port, exc), file=sys.stderr, flush=True)
            # 关闭接收 socket。
            rx.close()
            # 关闭发送 socket。
            tx.close()
            # 绑定失败直接返回。
            return
        # 端口为 0 时回写实际端口，bound_port 属性据此可查询。
        self.listen_port = rx.getsockname()[1]
        # 唤醒等待就绪的调用方。
        self._ready.set()
        # 输出监听就绪 JSON。
        print(json.dumps({"event": "listening", "listen": [self.listen_host, self.listen_port],
                          # JSON 续行：目标地址。
                          "target": [self.target_host, self.target_port],
                          # JSON 续行：随机种子。
                          "seed": self.seed}, sort_keys=True), flush=True)

        # 记录启动时刻。
        started = time.monotonic()
        # stats_interval=0 时不安排周期输出。
        next_stats = started + self.stats_interval if self.stats_interval > 0 else None
        # 主循环。
        try:
            # 直到收到停止请求。
            while not self._stop.is_set():
                # 读取当前单调时钟。
                now = time.monotonic()
                # duration>0 时到达截止时间，退出接收循环并进入清理。
                if self.duration > 0 and now - started >= self.duration:
                    # 到达总时长后退出循环。
                    break
                # 先发送到期包，再处理接收，避免延迟队列只依赖新包到达。
                self._send_due(now)
                # 到达统计周期则输出一行统计。
                if next_stats is not None and now >= next_stats:
                    # 输出周期性统计。
                    self.print_stats()
                    # 以当前时间安排下一次，避免单次卡顿后连续补打多行。
                    next_stats = now + self.stats_interval
                # select 最多等待 100ms，保证停止标志和周期任务能被检查。
                timeout = 0.1
                # 有延迟包时按最近到期时间收缩等待。
                if self._delay_heap:
                    # 计算最近到期包的剩余等待。
                    timeout = min(timeout, max(0.0, self._delay_heap[0][0] - now))
                # 有周期统计时同样收缩等待。
                if next_stats is not None:
                    # 计算到下次统计的剩余等待。
                    timeout = min(timeout, max(0.0, next_stats - now))
                # 有总时长时同样收缩等待。
                if self.duration > 0:
                    # 计算到总时长截止的剩余等待。
                    timeout = min(timeout, max(0.0, started + self.duration - now))
                # 非负且不超过 100ms，防止过去的到期时间让 select 无效等待。
                timeout = max(0.0, min(timeout, 0.1))
                # 监听 rx 可读性。
                try:
                    # 只监听 rx 可读性；发送由本线程主动完成。
                    readable, _, _ = select.select([rx], [], [], timeout)
                # 捕获关闭/中断异常并退出循环。
                except (OSError, ValueError):
                    # stop() 关闭 rx 或 select 被中断：结束循环。
                    break
                # rx 可读时接收一个数据报。
                if readable:
                    # 尝试接收。
                    try:
                        # 65535 足以接收最大 UDP 载荷；忽略上游地址。
                        packet, _addr = rx.recvfrom(65535)
                    # 接收失败（socket 已关闭等）退出循环。
                    except OSError:
                        # socket 被 stop() 关闭或发生接收错误。
                        break
                    # 处理收到的数据报。
                    self._handle_packet(packet)
        # 循环结束后的清理。
        finally:
            # 正常超时则按实际延迟排空；收到停止信号则立即尽力发送剩余包。
            self.drain()
            # 关闭接收 socket。
            rx.close()
            # 关闭发送 socket。
            tx.close()
            # 输出最终统计。
            self.print_stats(final=True)

    # 退出前排空乱序缓冲和延迟队列。
    def drain(self):
        """退出前立即排空乱序缓冲和尚未到期的延迟队列，避免静默丢包。

        Note:
            先把未满的乱序组整体送入延迟堆，再按入堆 serial 排序并立即发送；
            因此 drain 不再等待 delay_ms，也不保留堆状态。
        """
        # 先把未满乱序组送入延迟队列。
        self._flush_reorder()
        # serial 保存在堆项第 2 个位置；按它排序可保持原调度先后。
        pending = sorted(self._delay_heap, key=lambda item: item[1])
        # 清空延迟堆。
        self._delay_heap.clear()
        # 按调度次序依次立即转发。
        for _, _, packet, sequence in pending:
            # 发送剩余延迟包。
            self._transmit(packet, sequence)


# 解析命令行并运行代理。
def main(argv=None) -> int:
    """解析命令行并运行代理，直到超时、Ctrl-C/SIGTERM 或监听失败。

    Args:
        argv: 可选参数序列；None 使用 sys.argv[1:]，便于测试直接调用。

    Returns:
        0 表示正常停止；端口绑定失败返回 1。参数错误由 argparse 以
        SystemExit(2) 结束，构造参数 ValueError 通过 parser.error 转为退出码 2。

    Note:
        仅主线程安装 SIGINT/SIGTERM 处理器；作为库在非主线程测试时跳过。
        finally 中的 stop() 负责关闭 socket 并 join 后台线程。
    """
    # 创建命令行解析器。
    parser = argparse.ArgumentParser(description="确定性 UDP 视频分片弱网代理")
    # 参数：监听地址。
    parser.add_argument("--listen-host", default="127.0.0.1", help="监听地址，默认 127.0.0.1")
    # 参数：监听端口。
    parser.add_argument("--listen-port", type=int, default=3335, help="监听端口，默认 3335；0 表示临时端口")
    # 参数：目标地址。
    parser.add_argument("--target-host", default="127.0.0.1", help="目标地址，默认 127.0.0.1")
    # 参数：目标端口。
    parser.add_argument("--target-port", type=int, default=3334, help="目标端口，默认 3334")
    # 参数：独立丢包率。
    parser.add_argument("--loss-rate", type=_probability, default=0.0, help="独立丢包概率 0~1")
    # 参数：突发丢包配置。
    parser.add_argument("--burst-loss", type=float, default=0.0,
                        # 参数续行：突发丢包说明第一行。
                        help="0~1：每个包开启连续丢包突发的概率；>1 时视为固定突发长度"
                             # 参数续行：突发丢包说明第二行。
                             "（等价于触发概率 1 + 该 --burst-length）")
    # 参数：突发长度。
    parser.add_argument("--burst-length", type=int, default=3, help="每次突发丢弃的包数，默认 3")
    # 参数：复制概率。
    parser.add_argument("--duplicate-rate", type=_probability, default=0.0, help="复制概率 0~1")
    # 参数：乱序窗口大小。
    parser.add_argument("--reorder-window", type=int, default=0,
                        # 参数续行：乱序窗口说明。
                        help="按 N 个包一组随机旋转顺序；0/1 关闭，建议 4~8")
    # 参数：固定延迟毫秒。
    parser.add_argument("--delay-ms", type=float, default=0.0, help="固定转发延迟毫秒数")
    # 参数：坏长度篡改概率。
    parser.add_argument("--bad-length-rate", type=_probability, default=0.0,
                        # 参数续行：坏长度篡改说明。
                        help="篡改 UDP 8 字节头中 uint32 整帧长度 [4:8] 的概率")
    # 参数：跳帧概率。
    parser.add_argument("--frame-skip-rate", type=_probability, default=0.0,
                        # 参数续行：跳帧说明。
                        help="把 uint16 帧号 [0:2] 向前跳变 1~255 的概率")
    # 参数：随机种子。
    parser.add_argument("--seed", type=int, default=1, help="随机种子，默认 1")
    # 参数：运行时长。
    parser.add_argument("--duration", type=float, default=0.0,
                        # 参数续行：duration 说明。
                        help="运行秒数；默认 0 表示持续运行，退出前排空延迟包")
    # 参数：统计输出间隔。
    parser.add_argument("--stats-interval", type=float, default=1.0,
                        # 参数续行：统计间隔说明。
                        help="周期统计间隔秒数，默认 1.0；0 表示只输出退出统计")
    # 解析命令行参数。
    args = parser.parse_args(argv)
    # duration 必须非负有限。
    if args.duration < 0 or not math.isfinite(args.duration):
        # 校验 duration 为非负有限数。
        parser.error("--duration 必须是非负有限数字")

    # 构造代理并校验参数。
    try:
        # 按命令行选项创建代理实例。
        proxy = WeaknetProxy(
            # 传入监听地址与端口。
            listen_host=args.listen_host, listen_port=args.listen_port,
            # 传入目标地址与端口。
            target_host=args.target_host, target_port=args.target_port,
            # 传入丢包与突发配置。
            loss_rate=args.loss_rate, burst_loss=args.burst_loss,
            # 传入突发长度与复制概率。
            burst_length=args.burst_length, duplicate_rate=args.duplicate_rate,
            # 传入乱序窗口与延迟。
            reorder_window=args.reorder_window, delay_ms=args.delay_ms,
            # 传入长度篡改概率。
            bad_length_rate=args.bad_length_rate,
            # 传入帧号跳变概率与种子。
            frame_skip_rate=args.frame_skip_rate, seed=args.seed,
            # 传入统计间隔与总时长。
            stats_interval=args.stats_interval, duration=args.duration)
    # 参数非法时转为命令行错误。
    except ValueError as exc:
        # 以退出码 2 结束。
        parser.error(str(exc))

    # 信号回调：请求代理停止。
    def request_stop(_signum, _frame):
        """信号回调：请求代理停止并清理线程/socket。

        Args:
            _signum: 收到的信号编号（SIGINT 或 SIGTERM），本回调不区分。
            _frame: 信号发生时的 Python 栈帧，未使用。
        """
        # 停止代理并等待线程退出。
        proxy.stop()

    # 仅主线程能安装信号处理器；作为库被测试导入时跳过。
    if threading.current_thread() is threading.main_thread():
        # 注册 SIGINT 处理器。
        signal.signal(signal.SIGINT, request_stop)
        # 注册 SIGTERM 处理器。
        signal.signal(signal.SIGTERM, request_stop)
    # 启动后台线程。
    proxy.start()
    # 等待监听就绪。
    if not proxy.wait_ready():
        # 未就绪返回 1。
        return 1
    # 主线程轮询等待后台线程结束。
    try:
        # 线程仍存活。
        while proxy._thread is not None and proxy._thread.is_alive():
            # 分片 join 以便响应中断。
            proxy._thread.join(timeout=0.2)
    # 收到 Ctrl-C 时主动停止。
    except KeyboardInterrupt:
        # 停止代理。
        proxy.stop()
    # 无论何种退出路径都停止代理。
    finally:
        # 再次触发幂等停止。
        proxy.stop()
    # 正常退出。
    return 0


# 直接运行脚本入口。
if __name__ == "__main__":
    # 以退出码结束进程。
    sys.exit(main())
