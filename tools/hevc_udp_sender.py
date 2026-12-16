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
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：命令行解析。
import argparse
# 标准库：JSON 输出。
import json
# 标准库：UDP 套接字。
import socket
# 标准库：二进制打包。
import struct
# 标准库：进程退出码。
import sys
# 标准库：限速睡眠。
import time
# 标准库：数据类与默认字段。
from dataclasses import dataclass, field
# 标准库：路径操作。
from pathlib import Path

# 分片头结构：帧号 uint16、分片号 uint16、总分片数 uint32。
HEADER = struct.Struct(">HHI")
# 默认单包负载 1392 字节（加 8 字节头共 1400）。
DEFAULT_SHARD_PAYLOAD = 1392


# 发送统计数据结构。
@dataclass
# 累计发送计数与最近错误列表。
class Stats:
    """累计发送计数与最近错误列表。

    Attributes:
        frames_sent: 已完成分片发送的帧数（含循环回放的重复帧）。
        packets_sent: 已调用 UDP 发送的数据报数，包含 8 字节协议头。
        bytes_sent: 已发送的总字节数，包含协议头与负载。
        loops: 完整播放完一轮文件的次数。
        errors: 预留的错误文本列表；输出时只保留最后 10 条。
    """

    # 已完成发送的帧数。
    frames_sent: int = 0
    # 已发送的数据报数。
    packets_sent: int = 0
    # 已发送的总字节数（含头）。
    bytes_sent: int = 0
    # 完整播放轮数。
    loops: int = 0
    # 最近错误文本列表。
    errors: list[str] = field(default_factory=list)

    # 生成可 JSON 序列化的统计快照。
    def as_dict(self) -> dict:
        """生成可直接 JSON 序列化的统计快照。

        Returns:
            包含全部计数和最近最多 10 条错误的新字典。
        """
        # 构造统计字典。
        return {
            # 统计输出字段：已发送帧数。
            "frames_sent": self.frames_sent,
            # 统计输出字段：已发送分片包数。
            "packets_sent": self.packets_sent,
            # 统计输出字段：已发送字节数。
            "bytes_sent": self.bytes_sent,
            # 统计输出字段：循环轮数。
            "loops": self.loops,
            # 统计输出字段：最近 10 条错误。
            "errors": self.errors[-10:],
        # 统计字典结束。
        }


# 按 Annex-B 起始码切分 NAL 单元并保留起始码。
def split_annex_b(data: bytes) -> list[bytes]:
    """按 Annex-B 三/四字节起始码切出 NAL 单元并保留起始码。

    Args:
        data: 完整或一段 Annex-B HEVC 码流。

    Returns:
        NAL 字节串列表；没有起始码时返回空列表。若首个起始码不在文件开头，
        会把 0 到首个起始码之间的前缀并入第一个 NAL，避免丢失前置数据。
    """
    # starts 记录每个起始码的绝对偏移。
    starts: list[int] = []
    # 扫描游标。
    i = 0
    # 数据总长度。
    n = len(data)
    # 至少要能容纳三字节起始码。
    while i + 3 <= n:
        # 优先识别 00 00 01；四字节形式会在下面额外检查前导 00。
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1:
            # 记录三字节起始码位置并跳过。
            starts.append(i)
            # 跳过三字节起始码。
            i += 3
        # 识别四字节起始码 00 00 00 01。
        elif i + 4 <= n and data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 0 and data[i + 3] == 1:
            # 记录四字节起始码位置。
            starts.append(i)
            # 跳过四字节起始码。
            i += 4
        # 当前位置不是起始码，继续扫描。
        else:
            # 逐字节扫描，防止漏掉非对齐起始码。
            i += 1
    # 没有任何起始码时返回空列表。
    if not starts:
        # 返回空列表。
        return []
    # 保留首个起始码之前可能存在的配置/填充字节。
    if starts[0] != 0:
        # 把首个起始码之前的前缀并入第一个 NAL。
        starts.insert(0, 0)
    # 收集切出的 NAL 单元。
    nals: list[bytes] = []
    # 逐个起始码确定 NAL 边界。
    for idx, begin in enumerate(starts):
        # 每个 NAL 截止于下一个起始码；最后一个截止到文件末尾。
        end = starts[idx + 1] if idx + 1 < len(starts) else n
        # 仅当区间非空时加入结果。
        if end > begin:
            # 追加该 NAL 单元字节。
            nals.append(data[begin:end])
    # 返回全部 NAL 单元。
    return nals


# 读取 HEVC NAL 头中的 6 位类型。
def nal_type(nal: bytes) -> int | None:
    """读取 HEVC NAL 头中的 6 位类型。

    Args:
        nal: 带三/四字节 Annex-B 起始码的 NAL 单元。

    Returns:
        NAL type（0~63）；不是受支持的 Annex-B 起始码或没有 NAL 头时返回 None。
    """
    # 最短需要起始码加一个 NAL 头字节。
    if len(nal) < 5:
        # 长度不足返回 None。
        return None
    # 三字节与四字节起始码分别跳过 3/4 字节；0 表示无法识别。
    start = 3 if nal[:3] == b"\x00\x00\x01" else 4 if nal[:4] == b"\x00\x00\x00\x01" else 0
    # 不是合法起始码或没有头字节返回 None。
    if start == 0 or len(nal) <= start:
        # 返回 None 表示无法识别。
        return None
    # HEVC NAL 头首字节的 bit1~bit6 为 nal_unit_type。
    return (nal[start] >> 1) & 0x3F


# 把 Annex-B 码流按访问单元切帧。
def split_frames(data: bytes) -> list[bytes]:
    """把 Annex-B 码流按访问单元切帧。

    规则：参数集（32/33/34）与 AUD（35）归入下一帧；遇到新的 VCL NAL
    （type 0..9 或 16..21）且当前帧已含 VCL NAL 时开始新帧。
    无法识别时退化为「整个文件作为一帧」，保证工具仍可用于连通性测试。

    Args:
        data: Annex-B HEVC 文件内容。

    Returns:
        按显示/发送顺序排列的帧字节串；空输入返回空列表，无起始码的非空
        输入返回仅含原始 data 的单帧列表。
    """
    # 先切出全部 NAL 单元。
    nals = split_annex_b(data)
    # 没有起始码时退化处理。
    if not nals:
        # 非 Annex-B 数据仍作为一个载荷发送，供接收端错误处理/连通性测试。
        return [data] if data else []
    # HEVC VCL NAL 类型：0~9 为普通切片，16~21 为参考/分层等切片。
    vcl_types = set(range(0, 10)) | set(range(16, 22))
    # 全部分帧结果与当前帧缓冲。
    frames: list[bytearray] = []
    # 当前正在累积的帧。
    current = bytearray()
    # 当前帧是否已含 VCL NAL。
    current_has_vcl = False
    # 逐个 NAL 归入对应访问单元。
    for nal in nals:
        # 读取 NAL 类型。
        t = nal_type(nal)
        # 判断是否为 VCL 切片。
        is_vcl = t in vcl_types
        # 新 VCL 且旧帧已有 VCL：说明上一访问单元结束；参数集/AUD 会随新帧走。
        if is_vcl and current_has_vcl:
            # 上一访问单元结束，收尾当前帧。
            frames.append(current)
            # 开启新帧缓冲。
            current = bytearray()
            # 新帧尚未包含 VCL。
            current_has_vcl = False
        # 把 NAL 追加到当前帧。
        current += nal
        # 若为 VCL 则标记当前帧已含切片。
        if is_vcl:
            # 记录当前帧包含 VCL。
            current_has_vcl = True
    # 最后一个访问单元没有“下一帧”触发切分，循环结束后补入。
    if current:
        # 补入最后一个访问单元。
        frames.append(current)
    # 转换为不可变 bytes 列表返回。
    return [bytes(f) for f in frames]


# 把一帧切分为带 8 字节头的 UDP 数据报列表。
def make_packets(frame: bytes, frame_id: int, shard_payload: int) -> list[bytes]:
    """把一帧切分成带 8 字节大端头的 UDP 数据报。

    Args:
        frame: 一整帧的字节内容，长度写入每个分片的 ``frame_total_bytes``。
        frame_id: 帧编号；打包前取低 16 位，调用方通常循环递增。
        shard_payload: 每个数据报允许携带的最大帧字节数，必须大于 0。

    Returns:
        按 shard_id 从 0 递增排列的 ``header + chunk`` 列表；空帧返回空列表。

    Raises:
        ValueError: ``shard_payload <= 0``，否则循环无法推进。
        struct.error: 帧总长或编号超出协议字段可打包范围时由 ``HEADER.pack`` 抛出。
    """
    # 分片负载必须为正数，否则循环无法推进。
    if shard_payload <= 0:
        # 校验分片负载上限为正数。
        raise ValueError("shard_payload 必须为正数")
    # 帧总长度。
    total = len(frame)
    # 保存输出数据报。
    packets: list[bytes] = []
    # 分片序号从 0 开始。
    shard_id = 0
    # 当前帧内偏移。
    offset = 0
    # 每次切下至多 shard_payload 字节；最后一片可以更短。
    while offset < total:
        # 切下当前分片（最后一片可更短）。
        chunk = frame[offset:offset + shard_payload]
        # >HHI：u16 frame_id、u16 shard_id、u32 整帧字节数，均为网络序。
        packets.append(HEADER.pack(frame_id & 0xFFFF, shard_id & 0xFFFF, total) + chunk)
        # 前进到下一分片。
        offset += len(chunk)
        # 分片序号递增。
        shard_id += 1
    # 返回全部数据报。
    return packets


# 读取码流并循环/限时发送 UDP 分片。
def run(args: argparse.Namespace) -> int:
    """读取码流、按帧分片并循环/限时发送 UDP 数据报。

    Args:
        args: build_parser() 解析出的文件、目标地址、帧率、时长和分片参数。

    Returns:
        0 表示正常发送结束；文件不存在或未切出帧返回 2。

    Note:
        无论正常结束、时长到期还是发送异常，finally 都会输出一行 final JSON
        并关闭 socket。UDP 不等待接收端 ACK，也不执行重传；异常向上抛出时
        仍会完成资源清理。
    """
    # 解析输入文件路径。
    path = Path(args.file)
    # 先给出机器可读错误，避免把路径异常 traceback 当成协议统计。
    if not path.exists():
        # 文件不存在时输出 JSON 错误并退出。
        print(json.dumps({"error": f"文件不存在: {path}"}, ensure_ascii=False))
        # 文件不存在返回 2。
        return 2
    # 读取全部码流字节。
    data = path.read_bytes()
    # 切分为发送帧。
    frames = split_frames(data)
    # 没有切出任何帧时报告错误。
    if not frames:
        # 未切出任何帧时输出 JSON 错误。
        print(json.dumps({"error": "未从文件中切出任何帧（不是 Annex-B 码流？）"}, ensure_ascii=False))
        # 返回 2 表示输入无效。
        return 2

    # SOCK_DGRAM 对应 UDP；src_port 非零时绑定本地源端口。
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # 指定源端口时绑定本地端口。
    if args.src_port:
        # 绑定本地 UDP 端口。
        sock.bind(("0.0.0.0", args.src_port))
    # 目标地址元组。
    target = (args.host, args.port)
    # 初始化统计计数。
    stats = Stats()
    # fps<=0 表示不主动限速；否则每发完一帧睡眠一个帧间隔。
    interval = 1.0 / args.fps if args.fps > 0 else 0.0
    # 记录单调时钟起点。
    start = time.monotonic()
    # 帧号从 0 开始递增。
    frame_id = 0
    # 保证无论成功、中断或异常都输出汇总并关闭套接字。
    try:
        # 持续发送直到满足退出条件。
        while True:
            # 遍历文件中的每一帧。
            for frame in frames:
                # duration>0 时在每一帧前检查截止时间，避免超时后继续发整轮。
                if args.duration > 0 and time.monotonic() - start >= args.duration:
                    # 超过时长立即结束本轮。
                    break
                # 同一帧的所有分片连续发出，分片间不额外 sleep。
                for packet in make_packets(frame, frame_id, args.shard_payload):
                    # 逐片调用 UDP sendto 发送。
                    sock.sendto(packet, target)
                    # 累计发送包数。
                    stats.packets_sent += 1
                    # 累计发送字节数。
                    stats.bytes_sent += len(packet)
                # 一帧全部分片发完，帧计数加一。
                stats.frames_sent += 1
                # 帧号按 u16 回绕，与接收端字段宽度一致。
                frame_id = (frame_id + 1) & 0xFFFF
                # 需要限速时按帧间隔休眠。
                if interval:
                    # 等待一个帧间隔。
                    time.sleep(interval)
            # 本轮结束后再次检查时长，防止恰好在最后一帧跨过截止时间仍进入循环。
            if args.duration > 0 and time.monotonic() - start >= args.duration:
                # 本轮结束后再次检查截止时间。
                break
            # 非循环模式发完一轮即退出。
            if not args.loop:
                # 跳出外层循环。
                break
            # 循环模式累计完成轮数。
            stats.loops += 1
    # 出口：输出 final JSON 并关闭套接字。
    finally:
        # final 是测试脚本判断发送数量与正常退出的主要依据。
        print(json.dumps({"event": "final", **stats.as_dict()}, ensure_ascii=False))
        # 关闭 UDP 套接字。
        sock.close()
    # 正常发送结束。
    return 0


# 构造命令行参数解析器。
def build_parser() -> argparse.ArgumentParser:
    """构造命令行参数解析器。

    Returns:
        已注册文件、网络、发送节奏、循环时长和分片大小选项的解析器；
        本函数不解析参数，也不启动发送。
    """
    # 创建命令行参数解析器。
    parser = argparse.ArgumentParser(description="HEVC 文件 -> RM2027 UDP 图传分片发送")
    # 参数：待发送的 Annex-B HEVC 文件。
    parser.add_argument("--file", required=True, help="Annex-B HEVC 文件（.h265/.hevc）")
    # 参数：接收端主机地址。
    parser.add_argument("--host", default="127.0.0.1", help="接收端地址")
    # 参数：接收端 UDP 端口。
    parser.add_argument("--port", type=int, default=3334, help="接收端 UDP 端口")
    # 参数：发送帧率（0 表示不等待）。
    parser.add_argument("--fps", type=float, default=30.0, help="发送帧率（0=不等待，全速）")
    # 参数：持续发送秒数（0 表示播完一次）。
    parser.add_argument("--duration", type=float, default=0.0, help="持续秒数；0=播完一次即退出（配合 --loop 则需 duration）")
    # 参数：是否循环发送。
    parser.add_argument("--loop", action="store_true", help="循环发送；建议同时给 --duration")
    # 参数：单包负载上限与帮助说明。
    parser.add_argument("--shard-payload", type=int, default=DEFAULT_SHARD_PAYLOAD,
                        # 参数续行：默认单包负载说明。
                        help="单包最大负载（默认 1392，含头 1400）")
    # 参数：绑定本地端口（0 表示随机）。
    parser.add_argument("--src-port", type=int, default=0, help="绑定本地端口（0=随机）")
    # 返回解析器供 main 使用。
    return parser


# 解析参数并做安全校验后执行发送。
def main(argv: list[str] | None = None) -> int:
    """解析参数并执行发送前的安全校验。

    Args:
        argv: 可选参数列表；None 表示使用 ``sys.argv[1:]``，便于测试直接调用。

    Returns:
        run() 的退出码；循环模式未指定正时长时返回 2，避免无限发送。
        argparse 的参数类型/必填项错误会抛出 SystemExit(2)。
    """
    # 解析命令行参数。
    args = build_parser().parse_args(argv)
    # 无截止时间的 loop 会一直占用网络与终端，因此在创建 socket 前拒绝。
    if args.loop and args.duration <= 0:
        # 循环模式必须配合正数时长。
        print(json.dumps({"error": "--loop 必须配合 --duration（>0）使用，避免无限发送"}, ensure_ascii=False))
        # 非法组合返回 2。
        return 2
    # 执行发送流程。
    return run(args)


# 直接运行脚本入口。
if __name__ == "__main__":
    # 以退出码结束进程。
    sys.exit(main())
