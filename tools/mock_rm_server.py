#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""RoboGo 本地假数据源 / 模拟裁判系统（2027 协议全量）。

用途
    RoboGo 是 MQTT 客户端，需要连一个 broker。本工具自带**最小 MQTT 3.1.1 broker**，
    并完整模拟裁判系统的两半：

    1) 下行（Package 2，23 条消息全量）：按协议频率下发
         50Hz CustomByteBlock / 10Hz RobotDynamicStatus / 5Hz GameStatus /
         1Hz 其余定频消息 / 触发式 Event、PenaltyInfo、MapClickInfo、RadarInfoToClient、
         RobotPathPlanInfo、SentryCtrlResult、Buff。
    2) 上行（Package 1，9 类指令闭环）：解析客户端发来的 PUBLISH，按语义改变比赛状态，
         并立刻回推对应下行消息与回执。例如
         CommonCommand(兑换发弹量) -> 扣金币/加弹药 -> GlobalLogisticsStatus；
         AssemblyCommand -> 推进装配流程 -> TechCoreMotionStateSync + Event15/16；
         DartCommand(确认发射) -> 飞镖命中 Event9 + 对方机器人扣血；
         SentryCtrlCommand -> 改哨兵姿态 + SentryCtrlResult 回执；
         MapClickCmd -> 原样回推 MapClickInfo。

    不需要任何第三方库：protobuf 编码/解码、MQTT broker 全部手写。

用法
    python tools/mock_rm_server.py                    # 默认 127.0.0.1:3333、3 号步兵
    python tools/mock_rm_server.py --robot-id 1       # 以重装身份登录
    python tools/mock_rm_server.py --port 3334        # 换端口（记得在客户端改地址）
    python tools/mock_rm_server.py --no-custom-byte   # 关闭 50Hz 自定义数据流（调试视频时）
    python tools/mock_rm_server.py --selftest         # 自检：握手/订阅/全量编码/指令闭环
    python tools/mock_rm_server.py --replay logs/xxx/network_capture.bin
                                                       # 回放抓包中的 MQTT 下行（不再跑模拟数据）

    RoboGo 侧：服务器地址填 127.0.0.1:3333，选任意机器人登录即可连接。
    界面上的按钮会真的改变这个"裁判系统"的状态（金币、装配、飞镖、哨兵…），
    按 l 可查看收到过的上行指令，按 h 打印当前比赛状态。

交互键（在运行本工具的终端里按，输入后回车）
    b / n   己方 / 对方基地 -1000 血
    d       飞镖命中事件            k  击杀事件        a  装配成功事件
    e       轮换 Event 1~16        s  轮换阵地控制状态
    p / r / o  黄牌 / 红牌 / 超热量判罚
    c       己方控制度 +300        u  加一个攻击 Buff  g  加"补给区" Buff(type=6)
    j       切换战亡待复活
    v       触发全局特殊机制      w  激活能量机关    x  轮换哨兵姿态
    z       切换飞镖闸门          m  下发地图标记
    h       打印当前状态          l  打印上行指令日志
    1~9     手动模拟一条上行指令（1键鼠 2自定义 3地图 4装配 5性能 6常用 7机关 8飞镖 9哨兵），
             不需要启动客户端也能验证指令闭环
    q       退出
"""

# 标准库：命令行解析。
import argparse
# 标准库：base64 解码场景 bytes 字段。
import base64
# 标准库：CRC32 计算。
import binascii
# 标准库：JSON 场景与抓包文件解析。
import json
# 标准库：数值范围与有限性判断。
import math
# 标准库：路径与文件读写。
import os
# 标准库：确定性随机源。
import random
# 标准库：proto 文本正则清洗。
import re
# 标准库：MQTT broker 与 UDP 套接字。
import socket
# 标准库：二进制协议头打包。
import struct
# 标准库：解释器路径与输出。
import sys
# 标准库：后台场景播放线程。
import threading
# 标准库：时间控制。
import time

# ---------------------------------------------------------------------------
# 一、最小 protobuf 编码器
#    只需要 varint / 定长 32 位 / 长度前缀三种 wire type，足以覆盖本项目所有字段。
# ---------------------------------------------------------------------------


def _varint(value: int) -> bytes:
    """@brief 把整数编码成 protobuf varint（负数按 64 位补码处理）。

    @param value 待编码的值；类型注解 int；用于 `if value < 0:`
    @return bytes
    @note 负数先加 1<<64 转成无符号 64 位补码，否则会编码出 10 字节异常值。
    @note 本函数是全部 protobuf 编码的最底层原语，_tag / pb_uint / pb_string 都依赖它。
    """
    # 负数按 64 位补码转换。
    if value < 0:
        # 加 2^64 转为无符号表示。
        value += 1 << 64
    # 输出字节缓冲。
    out = bytearray()
    # 循环每次取低 7 位。
    while True:
        # 取低 7 位数据。
        byte = value & 0x7F
        # 右移 7 位继续处理。
        value >>= 7
        # 仍有剩余位时附加续位标志。
        if value:
            # 追加带最高位 1 的字节。
            out.append(byte | 0x80)
        # 最后一段无续位。
        else:
            # 写入最后一个字节。
            out.append(byte)
            # 返回完整 varint 的 bytes。
            return bytes(out)


# 生成 protobuf 字段头（字段号 + wire type）。
def _tag(field: int, wire_type: int) -> bytes:
    """@brief 字段头：field_number << 3 | wire_type。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _varint((field << 3) | wire_type)`
    @param wire_type protobuf wire type（0=varint / 2=长度前缀 / 5=定长 32 位）；类型注解 int；用于 `return _varint((field << 3) | wire_type)`
    @return bytes
    @note 编码/解析调用链：_varint。
    @note 字段头用 varint 编码，因此字段号 >15 时会占 2 字节，改字段号必须同步 proto/messages.proto。
    """
    # 编码并返回字段头字节。
    return _varint((field << 3) | wire_type)


# 编码 uint32/int32/bool 标量字段。
def pb_uint(field: int, value: int) -> bytes:
    """@brief uint32/int32/bool 字段（wire type 0）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 0) + _varint(int(value))`
    @param value 待编码的值；类型注解 int；用于 `return _tag(field, 0) + _varint(int(value))`
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    @note uint32 / int32 / bool 共用 wire type 0；bool 直接按 0/1 写入。
    """
    # 拼接字段头与 varint 值。
    return _tag(field, 0) + _varint(int(value))


# 编码 float 标量字段（wire type 5）。
def pb_float(field: int, value: float) -> bytes:
    """@brief float 字段（wire type 5，固定 4 字节小端）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 5) + struct.pack("<f", float(value))`
    @param value 待编码的值；类型注解 float；用于 `return _tag(field, 5) + struct.pack("<f", float(value))`
    @return bytes
    @note 编码/解析调用链：_tag。
    @note 固定 4 字节小端，与 proto 的 float（不是 double）对应。
    """
    # 打包小端 float 为 4 字节。
    return _tag(field, 5) + struct.pack("<f", float(value))


# 编码 string 字段（wire type 2）。
def pb_string(field: int, value: str) -> bytes:
    """@brief string 字段（wire type 2）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 2) + _varint(len(raw)) + raw`
    @param value 待编码的值；类型注解 str；用于 `raw = value.encode("utf-8")`
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    """
    # 计算并赋值 raw：UTF-8 字节编码。
    raw = value.encode("utf-8")
    # 拼接字段头、长度与 UTF-8 字节。
    return _tag(field, 2) + _varint(len(raw)) + raw


# 编码 packed repeated uint32 字段。
def pb_packed_uint(field: int, values) -> bytes:
    """@brief repeated uint32（默认 packed 编码）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 2) + _varint(len(body)) + body`
    @param values 可迭代数值序列，逐项编码后按 packed 规则拼接；用于 `body = b"".join(_varint(int(v)) for v in values)`
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    @note repeated uint32 默认 packed：整段 body 先拼好，再用一次长度前缀包住。
    """
    # 计算并赋值 body：拼接字节片段。
    body = b"".join(_varint(int(v)) for v in values)
    # 拼接字段头、长度与打包内容。
    return _tag(field, 2) + _varint(len(body)) + body


# 拼接全部非空字段编码结果。
def _concat(*parts) -> bytes:
    """@brief 把多个已编码字段拼成一条消息（空字段直接跳过）。

    @return bytes
    @note 实现要点：`return b"".join(p for p in parts if p)`。
    """
    # 返回结果：b"".join(p for p in parts if p)。
    return b"".join(p for p in parts if p)


# 编码 bytes 字段（wire type 2）。
def pb_bytes(field: int, value: bytes) -> bytes:
    """@brief bytes 字段（wire type 2）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 2) + _varint(len(value)) + bytes(valu`
    @param value 待编码的值；类型注解 bytes；用于 `return _tag(field, 2) + _varint(len(value)) + bytes(valu`
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    """
    # 拼接字段头、长度与字节内容。
    return _tag(field, 2) + _varint(len(value)) + bytes(value)


# 编码 packed repeated int32 字段。
def pb_packed_int32(field: int, values) -> bytes:
    """@brief repeated int32（packed）；负数按 64 位补码 varint，与 int32 编码一致。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 2) + _varint(len(body)) + body`
    @param values 可迭代数值序列，逐项编码后按 packed 规则拼接；用于 `body = b"".join(_varint(int(v) & ((1 << 64) - 1)) for v `
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    @note 负数按 64 位补码再取 varint，与 protobuf 的 int32 编码规则一致。
    """
    # 计算并赋值 body：拼接字节片段。
    body = b"".join(_varint(int(v) & ((1 << 64) - 1)) for v in values)
    # 拼接字段头、长度与打包内容。
    return _tag(field, 2) + _varint(len(body)) + body


# 编码嵌套 message 字段（wire type 2）。
def pb_message(field: int, payload: bytes) -> bytes:
    """@brief 嵌套 message 字段（wire type 2，内容即子消息的序列化字节）。

    @param field protobuf 字段号，参与 (field << 3 | wire_type) 生成字段头；类型注解 int；用于 `return _tag(field, 2) + _varint(len(payload)) + payload`
    @param payload 消息体字节串（protobuf 序列化结果或私有二进制包）；类型注解 bytes；用于 `return _tag(field, 2) + _varint(len(payload)) + payload`
    @return bytes
    @note 编码/解析调用链：_tag / _varint。
    @note 嵌套消息的 payload 本身已是完整序列化结果，外层只加字段头 + 长度。
    """
    # 拼接字段头、长度与子消息字节。
    return _tag(field, 2) + _varint(len(payload)) + payload


# ---------------------------------------------------------------------------
# 一(c)、JSON 场景字段表与编码
#   直接读取本仓库 proto/messages.proto 的字段名/编号/类型，避免维护第二份映射。
# ---------------------------------------------------------------------------


class ScenarioValidationError(ValueError):
    """场景 JSON、topic、字段名、字段类型或取值范围非法。"""


# 返回 proto/messages.proto 的绝对路径。
def _proto_path():
    """返回仓库内 ``proto/messages.proto`` 的绝对路径。

    Returns:
        由本文件位置推导的路径，不依赖启动时的当前工作目录。
    """
    # tools/ 的上一级即仓库根目录。
    return os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        # 路径续行：proto 目录下的 messages.proto。
                        "proto", "messages.proto")


# 解析 proto 并返回字段模式与顶层 topic 集合。
def _load_proto_schema():
    """返回 {message: {field: (number, proto_type, repeated)}} 与顶层 topic 集合。"""
    # 打开 proto 文件读取全文。
    try:
        # 上下文资源管理：open(_proto_path(), "r", encoding="utf-8。
        with open(_proto_path(), "r", encoding="utf-8") as handle:
            # 读取文件内容。
            text = handle.read()
    # 读取失败转为场景校验错误。
    except OSError as exc:
        # 校验失败：抛出 ScenarioValidationError（无法读取 proto/messages.proto: %s）。
        raise ScenarioValidationError("无法读取 proto/messages.proto: %s" % exc)
    # 计算并赋值 text：正则替换去除文本。
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    # 准备结果字典与顶层消息集合。
    messages = {}
    # 顶层消息集合。
    top_level = set()
    # 循环遍历：for match in re.finditer(r"(?m)^\s*message\s+([A-Za-z_]\w*)\。
    for match in re.finditer(r"(?m)^\s*message\s+([A-Za-z_]\w*)\s*\{", text):
        # 提取消息名。
        name = match.group(1)
        # 条件判断：if match.start() == 0 or text[text.rfind("\n", 0, match.start()) +。
        if match.start() == 0 or text[text.rfind("\n", 0, match.start()) + 1:match.start()].strip() == "":
            # 行首只有空白；结合上一条非空白字符判断是否为嵌套定义。
            prefix = text[:match.start()]
            # 计算并赋值 depth：prefix.count("{") - prefix.count("。
            depth = prefix.count("{") - prefix.count("}")
            # 计算当前所在花括号深度以区分顶层/嵌套。
            if depth == 0:
                # 深度为 0 时计入顶层消息。
                top_level.add(name)
        # 记录顶层消息名。
        depth = 1
        # 从消息体起始位置扫描匹配花括号。
        pos = match.end()
        # 当前花括号深度从 1 开始。
        while depth and pos < len(text):
            # 计算并赋值 next_open：查找子串位置。
            next_open = text.find("{", pos)
            # 计算并赋值 next_close：查找子串位置。
            next_close = text.find("}", pos)
            # 找不到闭合花括号则终止扫描。
            if next_close < 0:
                # 花括号不配对。
                break
            # 下一个开括号在闭括号之前：进入嵌套层。
            if 0 <= next_open < next_close:
                # 深度加一。
                depth += 1
                # 游标移动到开括号之后。
                pos = next_open + 1
            # 否则遇到闭合括号。
            else:
                # 深度减一。
                depth -= 1
                # 游标移动到闭括号之后。
                pos = next_close + 1
        # 扫描结束仍不配对则报错。
        if depth:
            # 校验失败：抛出 ScenarioValidationError（proto 中 %s 的花括号不配对）。
            raise ScenarioValidationError("proto 中 %s 的花括号不配对" % name)
        # 截取消息体文本。
        body = text[match.end():next_close]
        # 收集当前消息直接字段。
        fields = {}
        # 跳过嵌套消息内部字段的深度计数。
        nested_depth = 0
        # 字段声明正则：标签 类型 名称 = 编号;
        field_pattern = re.compile(
            # 正则续行：^\s*(repeated|optional|required)\s+。
            r"^\s*(repeated|optional|required)\s+"
            # 正则续行：([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*)\s+。
            r"([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*)\s+"
            # 正则续行：([A-Za-z_]\w*)\s*=\s*(\d+)\s*(?:\[[^\]]*。
            r"([A-Za-z_]\w*)\s*=\s*(\d+)\s*(?:\[[^\]]*\])?\s*;")
        # 逐行扫描消息体。
        for line in body.splitlines():
            # 只收集当前 message 直接包含的字段，跳过嵌套 message 的字段。
            if nested_depth == 0:
                # 尝试匹配字段声明。
                field_match = field_pattern.match(line)
                # 匹配成功时提取各组。
                if field_match:
                    # 拆出标签、类型、名称与编号。
                    label, field_type, field_name, number = field_match.groups()
                    # 记录字段元数据。
                    fields[field_name] = (int(number), field_type, label == "repeated")
            # 根据本行花括号更新嵌套深度。
            nested_depth += line.count("{") - line.count("}")
        # 未解析出任何字段则报错。
        if not fields:
            # 校验失败：抛出 ScenarioValidationError（proto 消息 %s 未解析出字段）。
            raise ScenarioValidationError("proto 消息 %s 未解析出字段" % name)
        # 保存当前消息字段表。
        messages[name] = fields
    # 整个文件未解析出消息则报错。
    if not messages:
        # 校验失败：抛出 ScenarioValidationError（proto/messages.proto 未解析出 message）。
        raise ScenarioValidationError("proto/messages.proto 未解析出 message")
    # 收集作为其他消息字段类型出现的消息名。
    referenced = {proto_type for fields in messages.values()
                  # 遍历全部消息的字段。
                  for _number, proto_type, _repeated in fields.values()
                  # 仅保留确实是消息类型的引用。
                  if proto_type in messages}
    # RadarSingleRobotInfo 只作为 RadarInfoToClient 的嵌套元素，不是独立 MQTT topic。
    # 顶层 topic = 全部消息 - 仅嵌套使用的消息。
    return messages, top_level - referenced


# 懒加载的 proto 字段模式缓存。
_PROTO_SCHEMA = None
# 懒加载的顶层 topic 集合缓存。
_SCENARIO_TOPICS = None


# 懒加载并缓存 proto 字段模式。
def _schema():
    """懒加载并缓存 proto 字段模式与顶层 topic 集合。

    Returns:
        ``{message: {field: (number, proto_type, repeated)}}`` 映射。
        顶层 topic 集合同时缓存在模块变量 ``_SCENARIO_TOPICS`` 中。

    Raises:
        ScenarioValidationError: 首次读取或解析 proto 失败。
    """
    # 声明需要写入的模块级缓存变量。
    global _PROTO_SCHEMA, _SCENARIO_TOPICS
    # 首次校验场景时读取一次；进程内 proto 不变，避免每步重复解析。
    if _PROTO_SCHEMA is None:
        # 首次调用时解析并缓存。
        _PROTO_SCHEMA, _SCENARIO_TOPICS = _load_proto_schema()
    # 返回缓存的字段模式。
    return _PROTO_SCHEMA


# JSON object_pairs_hook：拒绝重复键。
def _reject_duplicate_json_keys(pairs):
    """JSON object_pairs_hook：拒绝同一对象中的重复键。

    Args:
        pairs: json 模块按出现顺序给出的 ``(key, value)`` 列表。

    Returns:
        无重复键时构造的普通 dict。

    Raises:
        ScenarioValidationError: 任一键重复，避免后者静默覆盖前者。
    """
    # 构造结果字典。
    obj = {}
    # 遍历键值对。
    for key, value in pairs:
        # 检查键是否重复。
        if key in obj:
            # 校验失败：抛出 ScenarioValidationError（JSON 中存在重复键 %r）。
            raise ScenarioValidationError("JSON 中存在重复键 %r" % key)
        # 无重复键则存入。
        obj[key] = value
    # 返回完整字典。
    return obj


# JSON parse_constant 回调：拒绝 NaN/Infinity。
def _reject_json_constant(text):
    """JSON parse_constant 回调：拒绝 NaN、Infinity 等非标准常量。

    Args:
        text: json 模块识别到的常量原文。

    Raises:
        ScenarioValidationError: 总是抛出，确保场景数值保持有限且可编码。
    """
    # 校验失败：抛出 ScenarioValidationError（JSON 不允许 NaN/Infinity 常量: %s）。
    raise ScenarioValidationError("JSON 不允许 NaN/Infinity 常量: %s" % text)


# 校验标量值并返回适合编码器的值。
def _validate_scalar(value, proto_type, context):
    """校验标量并返回适合现有编码器的值。"""
    # 条件判断：if proto_type == "bool"。
    if proto_type == "bool":
        # bool 字段必须提供真正的 bool。
        if not isinstance(value, bool):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是 bool）。
            raise ScenarioValidationError("%s 必须是 bool" % context)
        # 返回原始 bool。
        return value
    # 各整数类型的合法取值范围表。
    integer_ranges = {
        # 映射/范围条目：uint32。
        "uint32": (0, 0xFFFFFFFF), "fixed32": (0, 0xFFFFFFFF),
        # 映射/范围条目：int32。
        "int32": (-0x80000000, 0x7FFFFFFF), "sint32": (-0x80000000, 0x7FFFFFFF),
        # 映射项 sfixed32：(-0x80000000, 0x7FFFFFFF)。
        "sfixed32": (-0x80000000, 0x7FFFFFFF),
        # 映射/范围条目：uint64。
        "uint64": (0, 0xFFFFFFFFFFFFFFFF), "fixed64": (0, 0xFFFFFFFFFFFFFFFF),
        # 映射项 int64：(-0x8000000000000000, 0x7FFFFFFFFFFFFFFF。
        "int64": (-0x8000000000000000, 0x7FFFFFFFFFFFFFFF),
        # 映射项 sint64：(-0x8000000000000000, 0x7FFFFFFFFFFFFFFF。
        "sint64": (-0x8000000000000000, 0x7FFFFFFFFFFFFFFF),
        # 映射项 sfixed64：(-0x8000000000000000, 0x7FFFFFFFFFFFFFFF。
        "sfixed64": (-0x8000000000000000, 0x7FFFFFFFFFFFFFFF),
    # 取值范围表结束。
    }
    # 判断是否属于整数类型。
    if proto_type in integer_ranges:
        # 拒绝 bool 与非整数。
        if isinstance(value, bool) or not isinstance(value, int):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是整数）。
            raise ScenarioValidationError("%s 必须是整数" % context)
        # 取出该类型的上下限。
        low, high = integer_ranges[proto_type]
        # 越界则报错。
        if not low <= value <= high:
            # 校验失败：抛出 ScenarioValidationError（%s 超出 %s 范围 [%d,%d]）。
            raise ScenarioValidationError("%s 超出 %s 范围 [%d,%d]"
                                          # 继续构造错误信息。
                                          % (context, proto_type, low, high))
        # 返回合法整数。
        return value
    # 处理 float/double 类型。
    if proto_type in ("float", "double"):
        # 拒绝 bool 与非数字。
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是数字）。
            raise ScenarioValidationError("%s 必须是数字" % context)
        # 转为浮点数。
        value = float(value)
        # 必须是有限值。
        if not math.isfinite(value):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是有限数字）。
            raise ScenarioValidationError("%s 必须是有限数字" % context)
        # float 还需检查 32 位范围。
        if proto_type == "float" and not -3.4028235e38 <= value <= 3.4028235e38:
            # 校验失败：抛出 ScenarioValidationError（%s 超出 float 范围）。
            raise ScenarioValidationError("%s 超出 float 范围" % context)
        # 返回转换后的浮点值。
        return value
    # 条件判断：if proto_type == "string"。
    if proto_type == "string":
        # string 必须是 str。
        if not isinstance(value, str):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是字符串）。
            raise ScenarioValidationError("%s 必须是字符串" % context)
        # 返回原始字符串。
        return value
    # 条件判断：if proto_type == "bytes"。
    if proto_type == "bytes":
        # bytes 允许 base64 字符串。
        if isinstance(value, str):
            # 尝试 base64 解码。
            try:
                # 严格校验 base64 后解码。
                return base64.b64decode(value, validate=True)
            # 捕获解码错误。
            except (binascii.Error, ValueError) as exc:
                # 包装为场景校验错误。
                raise ScenarioValidationError(
                    # 文本续行：%s 必须是 base64 字符串或 0~255 整数数组: %s。
                    "%s 必须是 base64 字符串或 0~255 整数数组: %s" % (context, exc))
        # 非字符串时要求整数数组。
        if not isinstance(value, list):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是 base64 字符串或整数数组）。
            raise ScenarioValidationError("%s 必须是 base64 字符串或整数数组" % context)
        # 构造字节数组结果。
        out = bytearray()
        # 逐个校验数组元素。
        for index, item in enumerate(value):
            # 元素必须是 0~255 整数。
            if isinstance(item, bool) or not isinstance(item, int) or not 0 <= item <= 255:
                # 校验失败：抛出 ScenarioValidationError（%s[%d] 必须是 0~255 整数）。
                raise ScenarioValidationError("%s[%d] 必须是 0~255 整数" % (context, index))
            # 追加一个字节。
            out.append(item)
        # 返回字节串。
        return bytes(out)
    # 其他类型不支持。
    raise ScenarioValidationError("不支持的 proto 字段类型 %r（%s）" % (proto_type, context))


# 定义函数 _encode_scenario_fields。
def _encode_scenario_fields(message_name, data, path="data", ancestry=()):
    """按 proto 模式把场景 JSON 对象递归编码为 protobuf 字节串。

    Args:
        message_name: 当前消息类型，必须已从 messages.proto 解析到。
        data: 字段名或十进制字段号为键的 JSON object；未提供的字段不编码。
        path: 错误信息使用的 JSON 路径，如 ``data.robots_info[0]``。
        ancestry: 当前递归链上的消息名，用于拒绝循环嵌套定义。

    Returns:
        该消息所有已提供字段拼接后的序列化字节；空 object 返回空字节串。

    Raises:
        ScenarioValidationError: 未知消息/字段、字段号写法不规范、值类型或
            范围错误、repeated 不是数组、嵌套循环，或暂不支持的 packed 类型。
    """
    # 获取缓存的 proto 字段模式。
    schema = _schema()
    # 先确认消息存在，再检查 JSON 容器类型，避免后续 KeyError。
    if message_name not in schema:
        # 校验失败：抛出 ScenarioValidationError（未知消息类型 %r）。
        raise ScenarioValidationError("未知消息类型 %r" % message_name)
    # 数据必须是 JSON object。
    if not isinstance(data, dict):
        # 校验失败：抛出 ScenarioValidationError（%s 必须是 JSON object）。
        raise ScenarioValidationError("%s 必须是 JSON object" % path)
    # proto 消息可以有限递归引用，但场景 JSON 必须能在有限深度展开。
    if message_name in ancestry:
        # 校验失败：抛出 ScenarioValidationError（嵌套消息存在循环: %s）。
        raise ScenarioValidationError("嵌套消息存在循环: %s" % message_name)
    # 取出当前消息字段表。
    fields = schema[message_name]
    # 支持以字段号作为 JSON 键，方便直接对照协议抓包构造场景。
    by_number = {number: (name, proto_type, repeated)
                 # 构造字段号到元数据的反查表。
                 for name, (number, proto_type, repeated) in fields.items()}
    # 反查表用于把数字字段号键映射回字段名。
    # 收集编码后的字段片段。
    parts = []
    # 遍历 JSON 对象的全部键值。
    for key, value in data.items():
        # 常规键为 proto 字段名。
        if key in fields:
            # 常规写法：键是 proto 字段名。
            name = key
        # 否则尝试按十进制字段号解析。
        else:
            # 兼容写法：键必须是规范的十进制字段号字符串。
            try:
                # 尝试把键解析为整数编号。
                number = int(key)
            # 非数字键视为未知字段。
            except (TypeError, ValueError):
                # 构造未知字段错误。
                raise ScenarioValidationError(
                    # 文本续行：%s 存在未知字段 %r（%s）。
                    "%s 存在未知字段 %r（%s）" % (path, key, message_name))
            # 编号不存在或写法不规范均拒绝。
            if number not in by_number or str(number) != str(key):
                # 构造未知字段号错误。
                raise ScenarioValidationError(
                    # 文本续行：%s 存在未知字段号 %r（%s）。
                    "%s 存在未知字段号 %r（%s）" % (path, key, message_name))
            # 映射回字段名。
            name = by_number[number][0]
        # 取出字段编号、类型与 repeated 标记。
        number, proto_type, repeated = fields[name]
        # 计算并赋值 context："%s.%s" % (path, name)。
        context = "%s.%s" % (path, name)
        # repeated 字段在 JSON 中统一用数组表示，单值不会自动包装。
        if repeated and not isinstance(value, list):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是数组）。
            raise ScenarioValidationError("%s 必须是数组" % context)
        # 非 repeated 字段包装为单元素列表。
        values = value if repeated else [value]
        # 判断字段类型是否为嵌套消息。
        if proto_type in _schema():
            # 字段类型是另一个 message：逐项递归编码，再套外层字段头和长度。
            for index, item in enumerate(values):
                # 计算并赋值 item_path：三元条件取值。
                item_path = "%s[%d]" % (context, index) if repeated else context
                # 递归编码嵌套消息体。
                payload = _encode_scenario_fields(
                    # 继续传入祖先链用于循环检测。
                    proto_type, item, item_path, ancestry + (message_name,))
                # 追加嵌套字段编码。
                parts.append(pb_message(number, payload))
            # 跳过标量编码流程。
            continue
        # 保存标量字段的编码片段。
        encoded = []
        # 遍历字段值列表。
        for index, item in enumerate(values):
            # 为每个值构造错误路径。
            item_context = "%s[%d]" % (context, index) if repeated else context
            # 标量校验同时完成 bytes 的 base64/数组转换和 float 转 float。
            # 校验并转换标量值。
            item = _validate_scalar(item, proto_type, item_context)
            # 条件判断：if proto_type in ("string",)。
            if proto_type in ("string",):
                # string 字段编码。
                encoded.append(pb_string(number, item))
            # 条件判断：elif proto_type == "bytes"。
            elif proto_type == "bytes":
                # bytes 字段编码。
                encoded.append(pb_bytes(number, item))
            # 条件判断：elif proto_type in ("float", "fixed32", "sfixed32")。
            elif proto_type in ("float", "fixed32", "sfixed32"):
                # 条件判断：if proto_type == "float"。
                if proto_type == "float":
                    # float 字段使用 wire type 5 的 4 字节小端编码。
                    encoded.append(pb_float(number, item))
                # fixed32/sfixed32 与 float 同属 wire type 5，但按整数打包。
                else:
                    # fixed32/sfixed32 都是 wire type 5、4 字节小端。
                    encoded.append(_tag(number, 5) + struct.pack("<I", item))
            # 条件判断：elif proto_type == "double"。
            elif proto_type == "double":
                # double 是 wire type 1、8 字节小端。
                encoded.append(_tag(number, 1) + struct.pack("<d", item))
            # 其余整数与 bool 使用 varint。
            else:
                # 其余整数及 bool 共用 varint/wire type 0。
                encoded.append(pb_uint(number, item))
        # 条件判断：if repeated and proto_type not in ("string", "bytes")。
        if repeated and proto_type not in ("string", "bytes"):
            # 数值 repeated 字段按 proto3 packed 规则合并为一个长度前缀字段。
            if proto_type in ("int32", "sint32", "int64", "sint64"):
                # int32 族按 packed int32 编码。
                parts.append(pb_packed_int32(number, values))
            # 条件判断：elif proto_type in ("float", "fixed32", "sfixed32", "double")。
            elif proto_type in ("float", "fixed32", "sfixed32", "double"):
                # 本项目 repeated 字段均为整数；保留明确错误，避免错误 packed 编码。
                raise ScenarioValidationError("%s 暂不支持 repeated %s" % (context, proto_type))
            # fixed32 等暂不支持 repeated。
            else:
                # 其余数值按 packed uint 编码。
                parts.append(pb_packed_uint(number, values))
        # string/bytes 或非 repeated 标量逐个编码。
        else:
            # string/bytes 及非 repeated 标量逐个写字段头。
            parts.extend(encoded)
    # 按 JSON 对象顺序拼接；protobuf 字段顺序不影响语义。
    return _concat(*parts)


# 校验并编码场景脚本。
def parse_scenario(document):
    """校验已解析 JSON，返回按 at 稳定排序的 [(at, topic, payload), ...]。"""
    # 获取 proto 字段模式。
    schema = _schema()
    # 顶层必须是 JSON object。
    if not isinstance(document, dict):
        # 校验失败：抛出 ScenarioValidationError（场景顶层必须是 JSON object）。
        raise ScenarioValidationError("场景顶层必须是 JSON object")
    # 条件判断：if "steps" not in document。
    if "steps" not in document:
        # 校验失败：抛出 ScenarioValidationError（场景缺少 steps）。
        raise ScenarioValidationError("场景缺少 steps")
    # 计算并赋值 steps：document["steps"]。
    steps = document["steps"]
    # steps 必须是数组。
    if not isinstance(steps, list):
        # 校验失败：抛出 ScenarioValidationError（steps 必须是数组）。
        raise ScenarioValidationError("steps 必须是数组")
    # 保存已编码步骤。
    prepared = []
    # 遍历每个步骤。
    for index, step in enumerate(steps):
        # 计算并赋值 path："steps[%d]" % index。
        path = "steps[%d]" % index
        # 步骤必须是 object。
        if not isinstance(step, dict):
            # 校验失败：抛出 ScenarioValidationError（%s 必须是 object）。
            raise ScenarioValidationError("%s 必须是 object" % path)
        # 循环遍历：for required in ("at", "topic", "data")。
        for required in ("at", "topic", "data"):
            # 缺少必填键时拒绝。
            if required not in step:
                # 校验失败：抛出 ScenarioValidationError（%s 缺少 %s）。
                raise ScenarioValidationError("%s 缺少 %s" % (path, required))
        # 计算并赋值 at：step["at"]。
        at = step["at"]
        # at 必须是数字（bool 除外）。
        if isinstance(at, bool) or not isinstance(at, (int, float)):
            # 校验失败：抛出 ScenarioValidationError（%s.at 必须是数字）。
            raise ScenarioValidationError("%s.at 必须是数字" % path)
        # 转为 float。
        at = float(at)
        # 必须是有限非负秒数。
        if not math.isfinite(at) or at < 0:
            # 校验失败：抛出 ScenarioValidationError（%s.at 必须是有限非负秒数）。
            raise ScenarioValidationError("%s.at 必须是有限非负秒数" % path)
        # 计算并赋值 topic：step["topic"]。
        topic = step["topic"]
        # topic 必须是顶层消息名。
        if not isinstance(topic, str) or topic not in schema or topic not in _SCENARIO_TOPICS:
            # 校验失败：抛出 ScenarioValidationError（%s.topic 未知或不是顶层消息: %r）。
            raise ScenarioValidationError("%s.topic 未知或不是顶层消息: %r" % (path, topic))
        # 计算并赋值 payload：_encode_scenario_fields(topic, ste。
        payload = _encode_scenario_fields(topic, step["data"], path + ".data")
        # 编码步骤 payload 并加入结果。
        prepared.append((at, topic, payload))
    # 按时间稳定排序。
    prepared.sort(key=lambda item: item[0])
    # 返回预处理结果。
    return prepared


# 场景脚本类。
class ScenarioScript:
    """已编码并校验的场景；repeat=0 表示无限循环。"""

    # 初始化场景脚本。
    def __init__(self, steps, repeat=1, speed=1.0):
        """保存已编码场景并计算一轮的时间长度。

        Args:
            steps: parse_scenario() 返回的 ``(at, topic, payload)`` 列表。
            repeat: 循环次数；0 表示无限循环，必须为非负整数。
            speed: 回放速度倍率，必须为大于 0 的有限数字。

        Raises:
            ScenarioValidationError: repeat 或 speed 类型/范围非法。
        """
        # repeat 必须是非负整数（排除 bool）。
        if isinstance(repeat, bool) or not isinstance(repeat, int) or repeat < 0:
            # 校验失败：抛出 ScenarioValidationError（repeat 必须是 >=0 的整数）。
            raise ScenarioValidationError("repeat 必须是 >=0 的整数")
        # speed 必须是数字（排除 bool）。
        if isinstance(speed, bool) or not isinstance(speed, (int, float)):
            # 校验失败：抛出 ScenarioValidationError（speed 必须是数字）。
            raise ScenarioValidationError("speed 必须是数字")
        # 转为 float 后校验其范围。
        speed = float(speed)
        # speed 必须是大于 0 的有限数字。
        if not math.isfinite(speed) or speed <= 0:
            # 校验失败：抛出 ScenarioValidationError（speed 必须是 >0 的有限数字）。
            raise ScenarioValidationError("speed 必须是 >0 的有限数字")
        # 保存已编码步骤。
        self.steps = steps
        # 保存循环次数（0 表示无限）。
        self.repeat = repeat
        # 保存回放倍率。
        self.speed = speed
        # 一轮场景时长取最后一步的时间戳。
        self.duration = steps[-1][0] if steps else 0.0


# 读取并完整校验场景文件。
def load_scenario(path, repeat=1, speed=1.0):
    """读取并完整校验场景；任何错误都在 broker 监听前抛出。"""
    # 尝试读取并解析 JSON。
    try:
        # 上下文资源管理：open(path, "r", encoding="utf-8") as han。
        with open(path, "r", encoding="utf-8") as handle:
            # 解析 JSON 时拒绝重复键与 NaN/Infinity。
            document = json.load(handle, object_pairs_hook=_reject_duplicate_json_keys,
                                 # parse_constant 拦截非标准常量。
                                 parse_constant=_reject_json_constant)
    # 场景校验错误直接向上抛出。
    except ScenarioValidationError:
        # 重新抛出校验错误。
        raise
    # 其他读取/语法错误统一转为校验错误。
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        # 校验失败：抛出 ScenarioValidationError（无法读取场景 %s: %s）。
        raise ScenarioValidationError("无法读取场景 %s: %s" % (path, exc))
    # 校验并构造场景脚本对象。
    return ScenarioScript(parse_scenario(document), repeat=repeat, speed=speed)


# 显式校验入口。
def validate_scenario(document):
    """显式校验入口，返回编码后的步骤。"""
    # 返回编码后的步骤列表。
    return parse_scenario(document)


# 独立线程按时间发布场景步骤。
class ScenarioPlayer:
    """独立线程按 at/speed 发布场景，不参与 MQTT accept/收包循环。"""

    # 初始化发布线程所需状态。
    def __init__(self, broker, script):
        """绑定发布目标与已校验脚本，初始化停止事件和发送计数。

        Args:
            broker: 提供 ``publish(topic, payload)`` 的 MiniBroker。
            script: ScenarioScript 实例；步骤在启动前已完成编码。
        """
        # 保存 broker 引用。
        self.broker = broker
        # 保存场景脚本。
        self.script = script
        # 停止事件。
        self._stop = threading.Event()
        # 后台线程句柄。
        self._thread = None
        # 已发送步骤计数。
        self.sent = 0

    # 启动场景发布线程。
    def start(self):
        """启动场景发布线程。

        Returns:
            self，便于链式调用；线程为 daemon，不阻止主进程退出。
        """
        # 初始化对象内部字段 _thread。
        self._thread = threading.Thread(target=self.run, name="scenario-player", daemon=True)
        # 启动 daemon 线程。
        self._thread.start()
        # 返回 self 便于链式调用。
        return self

    # 场景发布主循环。
    def run(self):
        """按每步 at 时间和 speed 倍率发布场景，直到完成 repeat 或 stop()。

        Note:
            每轮以首轮起点和 duration 推算 cycle_start，避免逐步累计 sleep
            漂移。等待使用 ``Event.wait``，因此 stop() 可立即唤醒；空脚本
            直接返回。无限循环且 duration=0 时以 10ms 间隔空转等待停止。
        """
        # 取出场景脚本。
        script = self.script
        # 空脚本直接返回。
        if not script.steps:
            # 无步骤可发布。
            return
        # 记录启动时刻。
        started = time.monotonic()
        # 当前循环轮次。
        cycle = 0
        # 未停止且未达到循环上限时持续运行。
        while not self._stop.is_set() and (script.repeat == 0 or cycle < script.repeat):
            # 第 cycle 轮的理论起点；at 与 duration 都除以 speed 缩放。
            cycle_start = started + cycle * script.duration / script.speed
            # 按时间顺序遍历场景步骤。
            for at, topic, payload in script.steps:
                # 计算距离应发送时刻的等待时间。
                delay = cycle_start + at / script.speed - time.monotonic()
                # 只在未来时间等待；落后于计划时立即补发，避免永久卡死。
                if delay > 0 and self._stop.wait(delay):
                    # 等待期间收到停止请求。
                    return
                # 等待结束后再次检查停止标志。
                if self._stop.is_set():
                    # 收到停止请求立即退出。
                    return
                # 发布该步骤消息。
                self.broker.publish(topic, payload)
                # 累计已发送条数。
                self.sent += 1
            # 进入下一轮。
            cycle += 1
            # 空场景没有 duration，无限 repeat 时主动让出 CPU。
            if script.duration == 0 and script.repeat == 0:
                # 空时长无限循环：等待 10ms 让出 CPU。
                if self._stop.wait(0.01):
                    # 等待期间收到停止请求。
                    return
        # 打印输出：[scenario] 回放结束（已发送 %d 条）。
        print("[scenario] 回放结束（已发送 %d 条）" % self.sent)

    # 请求停止并等待线程退出。
    def stop(self):
        """请求停止并最多等待发布线程 1 秒；可重复调用。"""
        # 置停止事件。
        self._stop.set()
        # 线程存活时 join。
        if self._thread is not None and self._thread.is_alive():
            # 最多等待 1 秒。
            self._thread.join(timeout=1.0)


# ---------------------------------------------------------------------------
# 抓包回放：读取 RoboGo 的 network_capture.bin（binary-v2），把 MQTT 下行
# 按原始时间间隔重新发布到内置 broker。图传 UDP 分片不回放（体积大且与本工具无关）。
# ---------------------------------------------------------------------------

_CAPTURE_MAGIC = b"RBNCAP1\n"
# 当前支持的抓包版本号。
_CAPTURE_VERSION = 2
# 记录文件魔数（REC2）。
_RECORD_MAGIC = b"REC2"
# transport=MQTT 的枚举值。
_CAPTURE_TRANSPORT_MQTT = 1
# direction=下行接收的枚举值。
_CAPTURE_DIRECTION_RX = 1
# ts_us / transport / direction / ch / peer / payload
_CAPTURE_BODY_HEADER = struct.Struct("<QBBHHI")


# 读取抓包文件并筛选 MQTT 下行记录。
def read_capture_mqtt(path):
    """读取抓包文件，返回 (MQTT 下行记录列表, flags, 跳过条数)。

    记录格式（小端）：[REC2][u32 body_size][u32 crc32][body]
    body：[u64 ts_us][u8 transport][u8 direction][u16 channel_len][u16 peer_len]
          [u32 payload_len][channel][peer][payload]
    """
    # 尝试读取整个抓包文件。
    try:
        # 上下文资源管理：open(path, "rb") as handle:。
        with open(path, "rb") as handle:
            # 读取文件全部字节。
            data = handle.read()
    # 读取失败转为场景校验错误。
    except OSError as exc:
        # 校验失败：抛出 ScenarioValidationError（无法读取抓包文件 %s: %s）。
        raise ScenarioValidationError("无法读取抓包文件 %s: %s" % (path, exc))

    # 校验文件头魔数与最小长度。
    if len(data) < 16 or data[:8] != _CAPTURE_MAGIC:
        # 校验失败：抛出 ScenarioValidationError（不是 network_capture 文件（文件头不匹配））。
        raise ScenarioValidationError("不是 network_capture 文件（文件头不匹配）")
    # 解包两个小端 uint32。
    version, flags = struct.unpack_from("<II", data, 8)
    # 校验抓包版本。
    if version != _CAPTURE_VERSION:
        # 校验失败：抛出 ScenarioValidationError（不支持的抓包版本 %d（需要 %d））。
        raise ScenarioValidationError("不支持的抓包版本 %d（需要 %d）" % (version, _CAPTURE_VERSION))

    # 从文件头之后开始解析记录。
    offset = 16
    # 保存筛选出的记录。
    records = []
    # 记录因损坏被跳过的条数。
    skipped = 0
    # 逐条解析记录直到文件末尾。
    while offset < len(data):
        # 检查记录头完整且魔数正确。
        if len(data) - offset < 12 or data[offset:offset + 4] != _RECORD_MAGIC:
            # 校验失败：抛出 ScenarioValidationError（抓包记录边界损坏（offset=%d））。
            raise ScenarioValidationError("抓包记录边界损坏（offset=%d）" % offset)
        # 解包两个小端 uint32。
        body_size, body_crc = struct.unpack_from("<II", data, offset + 4)
        # 跳过 12 字节记录头。
        offset += 12
        # 截取正文。
        body = data[offset:offset + body_size]
        # 正文长度不足说明文件被截断。
        if len(body) != body_size:
            # 校验失败：抛出 ScenarioValidationError（抓包记录被截断（offset=%d））。
            raise ScenarioValidationError("抓包记录被截断（offset=%d）" % offset)
        # 前进到正文之后的偏移。
        offset += body_size
        # 校验 CRC32，不匹配则跳过。
        if (binascii.crc32(body) & 0xFFFFFFFF) != body_crc:
            # 跳过坏记录计数加一。
            skipped += 1
            # 继续下一条记录。
            continue
        # 正文小于固定头长度则跳过。
        if body_size < _CAPTURE_BODY_HEADER.size:
            # 跳过不完整记录。
            skipped += 1
            # 继续下一条记录。
            continue
        # 解包固定头字段。
        (timestamp_us, transport, direction, channel_len, peer_len,
         # 解出时间戳、传输、方向与长度字段。
         payload_len) = _CAPTURE_BODY_HEADER.unpack_from(body, 0)
        # 正文当前解析位置。
        pos = _CAPTURE_BODY_HEADER.size
        # 变长字段越界则跳过。
        if pos + channel_len + peer_len + payload_len > len(body):
            # 跳过损坏记录。
            skipped += 1
            # 继续下一条记录。
            continue
        # 计算并赋值 channel：按编码解码为字符串。
        channel = body[pos:pos + channel_len].decode("utf-8", "replace")
        # 跳过 channel 与 peer 字符串。
        pos += channel_len + peer_len
        # 取出 payload 字节。
        payload = body[pos:pos + payload_len]
        # 仅保留 MQTT 下行且具有负载的记录。
        if transport == _CAPTURE_TRANSPORT_MQTT and direction == _CAPTURE_DIRECTION_RX and payload:
            # 加入筛选结果。
            records.append((timestamp_us, channel, payload))

    # 抓包是单调时钟？不是：timestamp_us 来自 system_clock，理论上可能回拨；
    # 回放前按时间戳稳定排序，配合“间隔为负则立即发送”保证不卡死。
    records.sort(key=lambda item: item[0])
    # 返回记录列表、flags 与跳过条数。
    return records, flags, skipped


# 按抓包时间间隔回放记录的类。
class CaptureReplay:
    """独立线程按抓包时间间隔发布 MQTT 下行；repeat=0 表示无限循环。"""

    # 初始化抓包回放器。
    def __init__(self, broker, records, speed=1.0, repeat=1):
        """初始化抓包回放器并按时间戳排序记录。

        Args:
            broker: 用于发布原始 MQTT topic/payload 的 MiniBroker。
            records: ``(timestamp_us, topic, payload)`` 列表，时间戳单位微秒。
            speed: 回放速度倍率，必须为大于 0 的有限数字。
            repeat: 循环次数；0 表示无限循环，必须为非负整数。

        Raises:
            ScenarioValidationError: speed/repeat 非法。
        """
        # replay-repeat 必须是非负整数。
        if isinstance(repeat, bool) or not isinstance(repeat, int) or repeat < 0:
            # 校验失败：抛出 ScenarioValidationError（replay-repeat 必须是 >=0 的整数）。
            raise ScenarioValidationError("replay-repeat 必须是 >=0 的整数")
        # replay-speed 必须是数字。
        if isinstance(speed, bool) or not isinstance(speed, (int, float)):
            # 校验失败：抛出 ScenarioValidationError（replay-speed 必须是数字）。
            raise ScenarioValidationError("replay-speed 必须是数字")
        # 转为 float 后校验。
        speed = float(speed)
        # replay-speed 必须是大于 0 的有限值。
        if not math.isfinite(speed) or speed <= 0:
            # 校验失败：抛出 ScenarioValidationError（replay-speed 必须是 >0 的有限数字）。
            raise ScenarioValidationError("replay-speed 必须是 >0 的有限数字")
        # 保存 broker 引用。
        self.broker = broker
        # 再排一次序：CaptureReplay 也可能被测试/其它工具直接构造，不能依赖调用方顺序。
        self.records = sorted(records, key=lambda item: item[0])
        # 保存回放倍率。
        self.speed = speed
        # 保存循环次数。
        self.repeat = repeat
        # 回放总时长取首尾时间戳差值（秒）。
        self.duration = ((self.records[-1][0] - self.records[0][0]) / 1_000_000.0
                         # 无记录时时长记为 0。
                         if self.records else 0.0)
        # 已发送记录计数。
        self.sent = 0
        # 停止事件。
        self._stop = threading.Event()
        # 后台线程句柄。
        self._thread = None

    # 启动回放线程。
    def start(self):
        """启动抓包回放线程。

        Returns:
            self，便于链式调用；线程为 daemon，不阻止主进程退出。
        """
        # 初始化对象内部字段 _thread。
        self._thread = threading.Thread(target=self.run, name="capture-replay", daemon=True)
        # 启动 daemon 线程。
        self._thread.start()
        # 返回 self 便于链式调用。
        return self

    # 回放主循环。
    def run(self):
        """按原始时间戳间隔和 speed 倍率发布记录，直到 repeat 完成或 stop()。

        Note:
            第一条记录的时间戳作为每轮基准，微秒差值除以 1e6 转为秒；
            落后于计划时立即发送。空记录直接返回，零时长无限循环时每 10ms
            检查一次停止事件。
        """
        # 无记录直接返回。
        if not self.records:
            # 无需回放。
            return
        # 基准时间戳。
        base_ts = self.records[0][0]
        # 记录启动时刻。
        started = time.monotonic()
        # 当前循环轮次。
        cycle = 0
        # 未停止且未达到循环上限时持续运行。
        while not self._stop.is_set() and (self.repeat == 0 or cycle < self.repeat):
            # duration 已由首尾时间戳换算为秒，这里按循环轮次安排理论起点。
            cycle_start = started + cycle * self.duration / self.speed
            # 按时间顺序遍历记录。
            for timestamp_us, topic, payload in self.records:
                # 本轮内的相对偏移 = (timestamp_us-base_ts)/1e6/speed。
                delay = (cycle_start + (timestamp_us - base_ts) / 1_000_000.0 / self.speed
                         # 计算距离计划发送时刻的等待时间。
                         - time.monotonic())
                # 未来时间则等待，收到停止请求即退出。
                if delay > 0 and self._stop.wait(delay):
                    # 等待期间收到停止请求。
                    return
                # 等待结束后再次检查停止标志。
                if self._stop.is_set():
                    # 收到停止请求立即退出。
                    return
                # 发布该记录。
                self.broker.publish(topic, payload)
                # 累计已发送条数。
                self.sent += 1
            # 进入下一轮。
            cycle += 1
            # 单条或同时间戳记录的 duration=0，无限循环时避免忙等。
            if self.duration == 0 and self.repeat == 0:
                # 零时长无限循环：等待 10ms 让出 CPU。
                if self._stop.wait(0.01):
                    # 等待期间收到停止请求。
                    return
        # 打印输出：[replay] 回放结束（已发送 %d 条）。
        print("[replay] 回放结束（已发送 %d 条）" % self.sent)

    # 请求停止并等待线程退出。
    def stop(self):
        """请求停止并最多等待回放线程 1 秒；可重复调用。"""
        # 置停止事件。
        self._stop.set()
        # 线程存活时 join。
        if self._thread is not None and self._thread.is_alive():
            # 最多等待 1 秒。
            self._thread.join(timeout=1.0)


# 回放模式主线程控制循环。
def _replay_control_loop(replay):
    """回放模式的主线程：交互终端按 q 退出；非交互（CI/重定向）则等待线程结束。"""
    # 打印输出：[replay] 回放中……按 q 退出。
    print("[replay] 回放中……按 q 退出")
    # 捕获 Ctrl-C 与 EOF。
    try:
        # 非交互终端：等待回放线程结束。
        if not sys.stdin.isatty():
            # 线程仍存活时持续轮询。
            while replay._thread is not None and replay._thread.is_alive():
                # 每 0.2 秒检查一次。
                time.sleep(0.2)
            # 线程结束后返回。
            return
        # 交互终端：轮询输入退出命令。
        while replay._thread is not None and replay._thread.is_alive():
            # 读取一行输入。
            line = sys.stdin.readline()
            # 条件判断：if line.strip().lower() in ("q", "quit", "exit")。
            if line.strip().lower() in ("q", "quit", "exit"):
                # 输入 q/quit/exit 即退出。
                return
    # 捕获 Ctrl-C 与 EOF。
    except (KeyboardInterrupt, EOFError):
        # 忽略中断，正常结束。
        pass


# ---------------------------------------------------------------------------
# 一(b)、最小 protobuf 解码器 —— 用于解析客户端发来的上行指令
# ---------------------------------------------------------------------------


def _read_varint(data: bytes, pos: int):
    """@brief 从 data[pos:] 读一个 varint，返回 (值, 新位置)。

    @param data protobuf 二进制原始字节串；类型注解 bytes；用于 `while pos < len(data):`
    @param pos data 中的起始读取偏移；类型注解 int；用于 `while pos < len(data):`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 实现要点：`result = 0`。
    """
    # 累加结果初值 0。
    result = 0
    # 当前移位位数。
    shift = 0
    # 逐字节读取直到结束。
    while pos < len(data):
        # 取当前字节。
        byte = data[pos]
        # 移动游标到下一个字节。
        pos += 1
        # 把低 7 位按移位拼入结果。
        result |= (byte & 0x7F) << shift
        # 最高位为 0 表示 varint 结束。
        if not (byte & 0x80):
            # 返回解析值与新偏移。
            return result, pos
        # 继续移 7 位。
        shift += 7
    # 校验失败：抛出 ValueError（varint 被截断）。
    raise ValueError("varint 被截断")


# 把 protobuf 消息解码为字段号到值列表的映射。
def parse_fields(data: bytes) -> dict:
    """@brief 把一条 protobuf 消息解成 {字段号: [值, ...]}。 wire type 0 -> varint（bool/uint32/int32 统一按无符号读出，调用方按需转）； wire type 2 -> bytes（string / bytes / packed repeated / 嵌套 message 都先原样保留）； wire type 5 -> float（4 字节小端）； wire type 1 -> double（8 字节小端，本项目用不到但顺手支持）。

    @param data protobuf 二进制原始字节串；类型注解 bytes；用于 `while pos < len(data):`
    @return dict
    @note 编码/解析调用链：_read_varint。
    @note 手写解码器，只覆盖本项目上行指令用到的三种 wire type；未知类型按长度跳过。
    @note 上行指令解析全部走这里，不依赖 protoc 生成的 Python 代码。
    """
    # 输出字典。
    out = {}
    # 解析游标。
    pos = 0
    # 逐字段解析直到数据结束。
    while pos < len(data):
        # 读取字段头 varint。
        tag, pos = _read_varint(data, pos)
        # 拆分字段号与 wire type。
        field, wire_type = tag >> 3, tag & 0x07
        # wire type 0：varint 值。
        if wire_type == 0:
            # 读取 varint 值。
            value, pos = _read_varint(data, pos)
        # wire type 2：长度前缀字段。
        elif wire_type == 2:
            # 读取长度。
            size, pos = _read_varint(data, pos)
            # 切片取出内容字节。
            value = data[pos:pos + size]
            # 前进到内容之后。
            pos += size
        # wire type 5：固定 4 字节 float。
        elif wire_type == 5:
            # 解包小端 float。
            value = struct.unpack("<f", data[pos:pos + 4])[0]
            # 前进 4 字节。
            pos += 4
        # wire type 1：固定 8 字节 double。
        elif wire_type == 1:
            # 解包小端 double。
            value = struct.unpack("<d", data[pos:pos + 8])[0]
            # 前进 8 字节。
            pos += 8
        # 其余 wire type 不支持。
        else:
            # 校验失败：抛出 ValueError（不支持的 wire type %d）。
            raise ValueError("不支持的 wire type %d" % wire_type)
        # 按字段号追加到值列表。
        out.setdefault(field, []).append(value)
    # 返回解析结果。
    return out


# 读取无符号整数字段（兼容有符号 64 位编码）。
def field_u(fields: dict, number: int, default=0):
    """@brief 取标量字段（varint）；int32 负数会被读成大整数，这里转回有符号。

    @param fields parse_fields() 得到的 {字段号: 值} 映射；类型注解 dict；用于 `values = fields.get(number)`
    @param number 要取出的字段号；类型注解 int；用于 `values = fields.get(number)`
    @param default 字段缺失或类型不符时返回的兜底值；用于 `return default`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 字段类型不符或不存在时返回 default，让上行指令的缺字段不至于抛异常。
    """
    # 取出该字段所有值。
    values = fields.get(number)
    # 无值时返回默认值。
    if not values:
        # 返回默认值。
        return default
    # 取最后出现的值。
    value = values[-1]
    # protobuf 负数按 64 位补码编码需还原。
    if isinstance(value, int) and value >= (1 << 63):
        # 转换回有符号 64 位值。
        value -= 1 << 64
    # 返回整数值。
    return value


# 定义函数 field_b。
def field_b(fields: dict, number: int, default=b""):
    """@brief 取长度前缀字段（bytes / string / packed / 嵌套 message）。

    @param fields parse_fields() 得到的 {字段号: 值} 映射；类型注解 dict；用于 `values = fields.get(number)`
    @param number 要取出的字段号；类型注解 int；用于 `values = fields.get(number)`
    @param default 字段缺失或类型不符时返回的兜底值；用于 `return values[-1] if values else default`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 实现要点：`values = fields.get(number)`。
    """
    # 取出该字段所有值。
    values = fields.get(number)
    # 返回最后一个值或默认值。
    return values[-1] if values else default


# 读取 float 字段（wire type 5）。
def field_f(fields: dict, number: int, default=0.0):
    """@brief 取 float 字段。

    @param fields parse_fields() 得到的 {字段号: 值} 映射；类型注解 dict；用于 `values = fields.get(number)`
    @param number 要取出的字段号；类型注解 int；用于 `values = fields.get(number)`
    @param default 字段缺失或类型不符时返回的兜底值；用于 `return values[-1] if values else default`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 实现要点：`values = fields.get(number)`。
    """
    # 取出该字段所有值。
    values = fields.get(number)
    # 返回最后一个值或默认值。
    return values[-1] if values else default


# 解码 packed repeated uint32。
def parse_packed_uint(data: bytes):
    """@brief 解析 packed repeated uint32/int32 的字节串。

    @param data protobuf 二进制原始字节串；类型注解 bytes；用于 `while pos < len(data):`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 编码/解析调用链：_read_varint。
    @note RobotPosition / 路径消息里的 repeated 字段走这里还原成整数列表。
    """
    # 输出整数列表。
    out = []
    # 解析游标。
    pos = 0
    # 逐个 varint 解析直到结束。
    while pos < len(data):
        # 读取一个 varint 值。
        value, pos = _read_varint(data, pos)
        # 追加到结果列表。
        out.append(value)
    # 返回全部值。
    return out


# ---------------------------------------------------------------------------
# 二、各消息的构造
# ---------------------------------------------------------------------------


def msg_game_status(stage: int, countdown: int, elapsed: int, red: int, blue: int) -> bytes:
    """@brief 2.2.3 GameStatus：比赛阶段 / 倒计时 / 比分。

    @param stage 比赛阶段码（4=倒计时 / 5=比赛中）；类型注解 int；用于 `pb_uint(5, stage), # current_stage 4=比赛中`
    @param countdown 当前阶段剩余秒数；类型注解 int；用于 `pb_uint(6, countdown), # stage_countdown_sec`
    @param elapsed 本阶段已进行秒数；类型注解 int；用于 `pb_uint(7, elapsed), # stage_elapsed_sec`
    @param red 红方比分；类型注解 int；用于 `pb_uint(3, red), # red_score`
    @param blue 蓝方比分；类型注解 int；用于 `pb_uint(4, blue), # blue_score`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 对应 proto 的 GameStatus；由 Scenario._publish_game_status() 以 5Hz 下发。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 组装下行消息字段。
    return _concat(
        # current_round 当前局号
        pb_uint(1, 1),
        # total_rounds 总局数
        pb_uint(2, 1),
        # red_score
        pb_uint(3, red),
        # blue_score
        pb_uint(4, blue),
        # current_stage 4=比赛中
        pb_uint(5, stage),
        # stage_countdown_sec
        pb_uint(6, countdown),
        # stage_elapsed_sec
        pb_uint(7, elapsed),
        # is_paused = false
        pb_uint(8, 0),
        # game_result 非结算阶段为 255
        pb_uint(9, 255),
        # end_reason 非结算阶段为 255
        pb_uint(10, 255),
    # 嵌套字段列表结束。
    )


# 计算双方基地控制点速率。
def cp_rates(sim: dict) -> tuple:
    """@brief 按阵地控制状态推算每秒控制度增量：完全控制的前哨 +1/秒、基地 +3/秒。 客户端只收到 total_CP 一个总数，前哨/基地的拆分是它自己按这个模型反推的； 模拟器这边也用同一套模型产生总量，两边才对得上（否则分项之和会与总数打架）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `ally_outpost = (sim["outpost_r_status"] in (1, 2)) + (si`
    @return tuple
    @note 读取 sim 字段：base_ally_ctrl, base_enemy_ctrl, outpost_b_status, outpost_r_status（含义见 _new_sim()）。
    @note 控制度增速由双方基地控制度差决定，属本地模拟规则，不是协议字段。
    """
    # 计算并赋值 ally_outpost：读取模拟状态字段 红方前哨状态。
    ally_outpost = (sim["outpost_r_status"] in (1, 2)) + (sim["outpost_b_status"] in (1, 2))
    # 计算并赋值 ally_base：读取模拟状态字段 己方基地控制权。
    ally_base = (sim["base_ally_ctrl"] == 1) + (sim["base_enemy_ctrl"] == 2)
    # 计算并赋值 enemy_outpost：读取模拟状态字段 红方前哨状态。
    enemy_outpost = (sim["outpost_r_status"] in (3, 4)) + (sim["outpost_b_status"] in (3, 4))
    # 计算并赋值 enemy_base：读取模拟状态字段 己方基地控制权。
    enemy_base = (sim["base_ally_ctrl"] == 2) + (sim["base_enemy_ctrl"] == 1)
    # 返回双方速率（前哨 1 分、基地 3 分）。
    return ally_outpost * 1 + ally_base * 3, enemy_outpost * 1 + enemy_base * 3


# 编码全局单位状态消息。
def msg_global_unit_status(sim: dict) -> bytes:
    """@brief 2.2.4 GlobalUnitStatus：基地/前哨血量、阵地控制状态、8 台机器人血量、累计控制度与伤害。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(1, sim["base_ally"]), # 己方基地血量（2027 上限 10000）`
    @return bytes
    @note 编码/解析调用链：_concat / pb_packed_uint / pb_uint。
    @note 读取 sim 字段：base_ally, base_ally_ctrl, base_ally_status, base_enemy, base_enemy_ctrl, base_enemy_status, cp_ally, cp_enemy, damage_ally, damage_enemy（含义见 _new_sim()）。
            等
    @note robot_health 用 packed repeated，顺序为「己方 + 对方」，客户端 CustomControl 正是按对半切分取敌方血量。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接全部字段。
    return _concat(
        # 己方基地血量（2027 上限 10000）
        pb_uint(1, sim["base_ally"]),
        # 己方基地状态：0 有 100% 防御增益
        pb_uint(2, sim["base_ally_status"]),
        # 己方基地阵地控制状态（1 己方完全 / 2 对方临时）
        pb_uint(3, sim["base_ally_ctrl"]),
        # R 前哨站血量（2027 上限 1000）
        pb_uint(4, sim["outpost_r"]),
        # R 前哨阵地控制状态
        pb_uint(5, sim["outpost_r_status"]),
        # 对方基地血量
        pb_uint(6, sim["base_enemy"]),
        # 对方基地状态
        pb_uint(7, sim["base_enemy_status"]),
        # 对方基地阵地控制状态（1 对方完全 / 2 己方临时）
        pb_uint(8, sim["base_enemy_ctrl"]),
        # B 前哨站血量
        pb_uint(9, sim["outpost_b"]),
        # B 前哨阵地控制状态
        pb_uint(10, sim["outpost_b_status"]),
        # 己方 1/3/4/7 + 对方 1/3/4/7
        pb_packed_uint(11, sim["robot_health"]),
        # 己方各机器人剩余发弹量
        pb_packed_uint(12, sim["robot_bullets"]),
        # 己方累计总伤害
        pb_uint(13, sim["damage_ally"]),
        # 对方累计总伤害
        pb_uint(14, sim["damage_enemy"]),
        # 己方累计控制度（2027 新增）
        pb_uint(15, sim["cp_ally"]),
        # 对方累计控制度（2027 新增）
        pb_uint(16, sim["cp_enemy"]),
    # 全局单位状态字段结束。
    )


# 编码全局物流状态消息。
def msg_global_logistics(sim: dict) -> bytes:
    """@brief 2.2.5 GlobalLogisticsStatus：经济 / 科技等级 / 加密等级。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(1, sim["economy"]), # 剩余经济`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：economy, economy_total, encryption_level, tech_level（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接全部字段。
    return _concat(
        # 剩余经济
        pb_uint(1, sim["economy"]),
        # 累计总经济
        pb_uint(2, sim["economy_total"]),
        # 科技等级（装配成功后提升）
        pb_uint(3, sim["tech_level"]),
        # 加密等级
        pb_uint(4, sim["encryption_level"]),
    # 全局物流字段结束。
    )


# 编码机器人静态状态消息。
def msg_robot_static(sim: dict) -> bytes:
    """@brief 2.2.10 RobotStaticStatus：本机编号/类型/最大血量等（header 靠 robot_id 判红蓝）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(4, sim["robot_id"]), # robot_id（<100 红方，
            >=100 蓝方`
    @return bytes
    @note 编码/解析调用链：_concat / pb_float / pb_uint。
    @note 读取 sim 字段：max_health, performance, robot_id, robot_type（含义见 _new_sim()）。
    @note 1Hz 下发；max_heat / max_health 决定客户端热量环与血条的分档量程。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接全部字段。
    return _concat(
        # connection_state 已连接
        pb_uint(1, 1),
        # field_state 已上场
        pb_uint(2, 0),
        # alive_state 存活
        pb_uint(3, 1),
        # robot_id（<100 红方，>=100 蓝方）
        pb_uint(4, sim["robot_id"]),
        # robot_type
        pb_uint(5, sim["robot_type"]),
        # 发射机构性能体系（响应上行指令）
        pb_uint(6, sim["performance"]["shooter"]),
        # 底盘性能体系（响应上行指令）
        pb_uint(7, sim["performance"]["chassis"]),
        # 等级
        pb_uint(8, 3),
        # 最大血量
        pb_uint(9, sim["max_health"]),
        # 最大热量
        pb_uint(10, 400),
        # 热量冷却速率
        pb_float(11, 40.0),
        # 最大功率
        pb_uint(12, 80),
        # 最大缓冲能量
        pb_uint(13, 60),
        # 最大底盘能量（2027 保留）
        pb_uint(14, 0),
    # 机器人静态字段结束。
    )


# 编码机器人动态状态消息。
def msg_robot_dynamic(sim: dict) -> bytes:
    """@brief 2.2.11 RobotDynamicStatus：10Hz 实时血量/热量/经验/发弹量。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(1, sim["health"]),`
    @return bytes
    @note 编码/解析调用链：_concat / pb_float / pb_uint。
    @note 读取 sim 字段：ammo, buffer_energy, fired, health, heat（含义见 _new_sim()）。
    @note 10Hz 下发；heat / heat_cooldown_rate / buffer_energy 是准星热量环与冷却显示的数据源。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接全部字段。
    return _concat(
        # 编码 protobuf 字段号 1（pb_uint）：当前血量。
        pb_uint(1, sim["health"]),
        # 编码 protobuf 字段号 2（pb_float）：当前热量。
        pb_float(2, sim["heat"]),
        # 上次弹丸射速
        pb_float(3, 18.5),
        # reserved（2027 保留位）
        pb_uint(4, 0),
        # 编码 protobuf 字段号 5（pb_uint）：缓冲能量。
        pb_uint(5, sim["buffer_energy"]),
        # 当前经验
        pb_uint(6, 320),
        # 升级所需经验
        pb_uint(7, 500),
        # 编码 protobuf 字段号 8（pb_uint）：累计发射数。
        pb_uint(8, sim["fired"]),
        # 编码 protobuf 字段号 9（pb_uint）：剩余弹药。
        pb_uint(9, sim["ammo"]),
        # 是否脱战
        pb_uint(10, 0),
        # 脱战倒计时
        pb_uint(11, 0),
        # 可远程补血
        pb_uint(12, 1),
        # 可远程补弹
        pb_uint(13, 1),
    # 机器人动态字段结束。
    )


# 编码机器人模块状态消息。
def msg_robot_module(sim: dict) -> bytes:
    """@brief 2.2.12 RobotModuleStatus：11 个模块在线状态 + 模块化 42mm 装配权限。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(11, sim["modular_42mm"]), # 模块化 42mm 装配权限`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：modular_42mm（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接全部字段。
    return _concat(
        # 电源管理
        pb_uint(1, 1),
        # RFID
        pb_uint(2, 1),
        # 灯条
        pb_uint(3, 1),
        # 17mm 测速
        pb_uint(4, 1),
        # 42mm 测速（重装没装时为 0）
        pb_uint(5, 0),
        # 定位
        pb_uint(6, 1),
        # 装甲：2 = 安装不规范（用来验证角标区分）
        pb_uint(7, 2),
        # 图传
        pb_uint(8, 1),
        # 电容
        pb_uint(9, 1),
        # 主控
        pb_uint(10, 1),
        # 模块化 42mm 装配权限
        pb_uint(11, sim["modular_42mm"]),
    # 拼接结束。
    )


# 编码 PenaltyInfo 判罚消息。
def msg_penalty(penalty_type: int, effect_sec: int, total_num: int = 1) -> bytes:
    """@brief 2.2.15 PenaltyInfo：判罚类型、持续秒数、累计判罚数。

    @param penalty_type 判罚类型（黄牌 / 红牌 / 超热量）；类型注解 int；用于 `pb_uint(1, penalty_type),`
    @param effect_sec 判罚持续秒数；类型注解 int；用于 `pb_uint(2, effect_sec),`
    @param total_num 累计判罚次数；类型注解 int；用于 `pb_uint(3, total_num),`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接三个字段。
    return _concat(
        # 字段 1：判罚类型。
        pb_uint(1, penalty_type),
        # 字段 2：持续秒数。
        pb_uint(2, effect_sec),
        # 字段 3：累计判罚次数。
        pb_uint(3, total_num),
    # 拼接结束。
    )


# 定义函数 msg_event。
def msg_event(event_id: int, param: str = "") -> bytes:
    """@brief 2.2.7 Event：事件号 + 参数串。

    @param event_id 事件编号（1~16）；类型注解 int；用于 `pb_uint(1, event_id),`
    @param param 事件附带参数；类型注解 str；用于 `pb_string(2, param) if param else b"",`
    @return bytes
    @note 编码/解析调用链：_concat / pb_string / pb_uint。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接字段。
    return _concat(
        # 字段 1：事件编号。
        pb_uint(1, event_id),
        # 编码 protobuf 字段号 2（pb_string）：param) if param else b""。
        pb_string(2, param) if param else b"",
    # 拼接结束。
    )


# 编码 TechCoreMotionStateSync 装配核心状态。
def msg_tech_core(sim: dict) -> bytes:
    """@brief 2.2.22 TechCoreMotionStateSync：装配核心状态（用于验证装配面板的禁用逻辑与倒计时）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `pb_uint(2, sim["core_state"]), # 1 初始位 / 2 运动中 / 3 已到位`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：core_move, core_putin, core_remain_all, core_remain_step, core_rotate, core_state（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接字段。
    return _concat(
        # 最高可选难度
        pb_uint(1, 4),
        # 1 初始位 / 2 运动中 / 3 已到位
        pb_uint(2, sim["core_state"]),
        # 编码 protobuf 字段号 3（pb_uint）：核心投入计数。
        pb_uint(3, sim["core_putin"]),
        # 编码 protobuf 字段号 4（pb_uint）：核心移动计数。
        pb_uint(4, sim["core_move"]),
        # 编码 protobuf 字段号 5（pb_uint）：核心旋转计数。
        pb_uint(5, sim["core_rotate"]),
        # 对方核心状态
        pb_uint(6, 0),
        # 四级装配总剩余
        pb_uint(7, sim["core_remain_all"]),
        # 编码 protobuf 字段号 8（pb_uint）：核心单步剩余时间。
        pb_uint(8, sim["core_remain_step"]),
    # 拼接结束。
    )


# ---- 2027 补齐的下行消息（原版只实现了 9 条，下面 14 条覆盖协议 Package 2 全量）----


def msg_global_special_mechanism(sim: dict) -> bytes:
    """@brief 2.2.6 正在生效的全局特殊机制（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `mechanisms = sim.get("mechanisms", [])`
    @return bytes
    @note 编码/解析调用链：_concat / pb_packed_int32 / pb_packed_uint。
    @note 读取 sim 字段：mechanisms（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 mechanisms：读取字段（带默认值）。
    mechanisms = sim.get("mechanisms", [])
    # 取出机构 id 列表。
    ids = [m[0] for m in mechanisms]
    # 取出机构剩余时间列表。
    times = [m[1] for m in mechanisms]
    # 打包两个 repeated 字段。
    return _concat(pb_packed_uint(1, ids), pb_packed_int32(2, times))


# 编码受伤统计消息。
def msg_robot_injury_stat(sim: dict) -> bytes:
    """@brief 2.2.8 一次存活期间累计受伤统计（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `i = sim["injury"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：injury（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 i：读取模拟状态字段 伤害统计。
    i = sim["injury"]
    # 编码 protobuf 字段号 1（pb_uint）：i["total"]), pb_uint(2, i["col。
    return _concat(pb_uint(1, i["total"]), pb_uint(2, i["collision"]),
                   # 编码 protobuf 字段号 3（pb_uint）：i["small"]), pb_uint(4, i["lar。
                   pb_uint(3, i["small"]), pb_uint(4, i["large"]),
                   # 编码 protobuf 字段号 5（pb_uint）：i["dart"]), pb_uint(6, i["modu。
                   pb_uint(5, i["dart"]), pb_uint(6, i["module"]),
                   # 编码 protobuf 字段号 7（pb_uint）：i["offline"]), pb_uint(8, i["p。
                   pb_uint(7, i["offline"]), pb_uint(8, i["penalty"]),
                   # 编码 protobuf 字段号 9（pb_uint）：i["server"]), pb_uint(10, i["k。
                   pb_uint(9, i["server"]), pb_uint(10, i["killer_id"]))


# 编码复活状态消息。
def msg_robot_respawn_status(sim: dict) -> bytes:
    """@brief 2.2.9 复活状态（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `r = sim["respawn"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：respawn（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 r：读取模拟状态字段 复活状态。
    r = sim["respawn"]
    # 编码 protobuf 字段号 1（pb_uint）：1 if r["pending"] else 0), pb_。
    return _concat(pb_uint(1, 1 if r["pending"] else 0), pb_uint(2, r["total"]),
                   # 编码 protobuf 字段号 3（pb_uint）：r["progress"]), pb_uint(4, 1 i。
                   pb_uint(3, r["progress"]), pb_uint(4, 1 if r["free"] else 0),
                   # 编码 protobuf 字段号 5（pb_uint）：r["cost"]), pb_uint(6, 1 if r[。
                   pb_uint(5, r["cost"]), pb_uint(6, 1 if r["can_pay"] else 0))


# 编码机器人位置消息。
def msg_robot_position(sim: dict) -> bytes:
    """@brief 2.2.13 机器人空间坐标和朝向（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `p = sim["position"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_float / pb_uint。
    @note 读取 sim 字段：position, robot_id（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 p：读取模拟状态字段 机器人位置。
    p = sim["position"]
    # 编码 protobuf 字段号 1（pb_float）：p["x"]), pb_float(2, p["y"]), 。
    return _concat(pb_float(1, p["x"]), pb_float(2, p["y"]), pb_float(3, p["z"]),
                   # 编码 protobuf 字段号 4（pb_float）：机器人编号。
                   pb_float(4, p["yaw"]), pb_uint(5, sim["robot_id"]))


# 编码 Buff 消息。
def msg_buff(buff: tuple) -> bytes:
    """@brief 2.2.14 Buff（获得时触发，此后 1Hz 定频直到失效）。buff=(robot_id,type,level,max,left)。

    @param buff Buff 元组，含类型、robot_id、剩余时间；类型注解 tuple；用于 `robot_id, buff_type, level, max_time, left_time = buff`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note Buff type=6 是客户端「兑换允许发弹量」按钮解锁的唯一依据，按 g 键触发时会下发。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 解包 Buff 元组的五个字段。
    robot_id, buff_type, level, max_time, left_time = buff
    # 按字段号依次编码 robot_id 与 buff 信息。
    return _concat(pb_uint(1, robot_id), pb_uint(2, buff_type), pb_uint(3, level),
                   # 继续编码剩余时间字段。
                   pb_uint(4, max_time), pb_uint(5, left_time))


# 在折线上按弧长等距采样整数坐标。
def _sample_polyline(waypoints, points):
    """@brief 把折线航点按弧长等距采样成 points+1 个整数坐标点。

    @param waypoints 巡逻路径折线的控制点；用于 `for i in range(len(waypoints) - 1):`
    @param points 采样后的路径点数；用于 `for k in range(points + 1):`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 实现要点：`import math`。
    """
    # 延迟导入 math（仅采样时用到）。
    import math
    # 累计弧长表：cum[i] = 到第 i 个航点的距离
    cum = [0.0]
    # 预计算每个航点的累计弧长。
    for i in range(len(waypoints) - 1):
        # 追加下一航点到当前航点的距离。
        cum.append(cum[-1] + math.hypot(waypoints[i + 1][0] - waypoints[i][0],
                                        # 欧氏距离平方根即线段长度。
                                        waypoints[i + 1][1] - waypoints[i][1]))
    # 折线总弧长。
    total = cum[-1]
    # 输出采样点列表。
    out = []
    # 生成 points+1 个等距采样点。
    for k in range(points + 1):
        # 目标弧长位置
        d = total * k / points
        # 当前所在线段下标。
        seg = 0
        # 找到包含当前弧长 d 的线段。
        while seg < len(cum) - 2 and cum[seg + 1] < d:
            # 线段下标加一。
            seg += 1
        # 该线段长度。
        seg_len = cum[seg + 1] - cum[seg]
        # 线段内插值比例（线段长为 0 时取起点）。
        t = 0.0 if seg_len <= 0 else (d - cum[seg]) / seg_len
        # 线段起点坐标。
        x1, y1 = waypoints[seg]
        # 线段终点坐标。
        x2, y2 = waypoints[seg + 1]
        # 线性插值并四舍五入为整数点。
        out.append((int(round(x1 + (x2 - x1) * t)), int(round(y1 + (y2 - y1) * t))))
    # 返回采样点列表。
    return out


# 构造默认巡逻路径采样数据。
def make_patrol_path(waypoints=None, points=50):
    """@brief 生成一条沿高地巡逻的哨兵轨迹（起点 + 49 段相对偏移）。 之前这里是随机抖动（每段 ±20 的伪随机数），累加 49 次后所有点挤在起点附近， 客户端画出来就是地图左上角一坨乱线；改成标准圆环又太像"UI 画错了个圈"。 这里用一条带直道和拐角的折线（贴近真实下发的规划路线）： 从高地下方出发 -> 沿左侧上 -> 顶边横移 -> 右侧斜下 -> 底边回 -> 闭合。 返回 (start_x, start_y, offset_x, offset_y)，偏移按整数累计，末点回到起点。

    @param waypoints 巡逻路径折线的控制点；用于 `if waypoints is None:`
    @param points 采样后的路径点数；用于 `positions = _sample_polyline(waypoints, points)`
    @return 见函数体 return 语句；具体类型由调用方约定。
    @note 实现要点：`if waypoints is None:`。
    """
    # 未提供航点时使用默认矩形巡逻折线。
    if waypoints is None:
        # 默认航点序列（与地图坐标一致）。
        waypoints = [(112, 104), (112, 52), (150, 40), (192, 66),
                     # 默认航点续行。
                     (168, 104), (112, 104)]
    # 按弧长等距采样。
    positions = _sample_polyline(waypoints, points)
    # 起点坐标。
    start_x, start_y = positions[0]
    # 每段 X 方向增量。
    offset_x = [positions[i + 1][0] - positions[i][0] for i in range(points)]
    # 每段 Y 方向增量。
    offset_y = [positions[i + 1][1] - positions[i][1] for i in range(points)]
    # 返回起点及每段增量供路径消息使用。
    return start_x, start_y, offset_x, offset_y


# 模块加载时预计算默认巡逻路径采样。
_PATROL_START_X, _PATROL_START_Y, _PATROL_OFFSET_X, _PATROL_OFFSET_Y = make_patrol_path()


# 编码机器人路径规划消息。
def msg_robot_path_plan_info(sim: dict) -> bytes:
    """@brief 2.2.16 哨兵轨迹规划（触发式）：49 段相对增量。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `p = sim["path_plan"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_packed_int32 / pb_uint。
    @note 读取 sim 字段：path_plan（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 p：读取模拟状态字段 路径规划状态。
    p = sim["path_plan"]
    # 编码 protobuf 字段号 1（pb_uint）：p["intention"]), pb_uint(2, p[。
    return _concat(pb_uint(1, p["intention"]), pb_uint(2, p["start_x"]),
                   # 编码 protobuf 字段号 3（pb_uint）：p["start_y"]), pb_packed_int32。
                   pb_uint(3, p["start_y"]), pb_packed_int32(4, p["offset_x"]),
                   # 编码 protobuf 字段号 5（pb_packed_int32）：p["offset_y"]), pb_uint(6, p["。
                   pb_packed_int32(5, p["offset_y"]), pb_uint(6, p["sender_id"]))


# 编码地图点击信息消息。
def msg_map_click_info(click: dict) -> bytes:
    """@brief 2.2.17 地图标记同步（触发式，由 MapClickCmd 原样回推）。

    @param click 地图打点信息 dict；类型注解 dict；用于 `return _concat(pb_uint(1, click["is_send_all"]), pb_byte`
    @return bytes
    @note 编码/解析调用链：_concat / pb_bytes / pb_float / pb_uint。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 编码 protobuf 字段号 1（pb_uint）：click["is_send_all"]), pb_byte。
    return _concat(pb_uint(1, click["is_send_all"]), pb_bytes(2, click["robot_id"]),
                   # 编码 protobuf 字段号 3（pb_uint）：click["mode"]), pb_uint(4, cli。
                   pb_uint(3, click["mode"]), pb_uint(4, click["enemy_id"]),
                   # 编码 protobuf 字段号 5（pb_uint）：click["ascii"]), pb_uint(6, cl。
                   pb_uint(5, click["ascii"]), pb_uint(6, click["type"]),
                   # 编码 protobuf 字段号 7（pb_float）：click["map_x"]), pb_float(8, c。
                   pb_float(7, click["map_x"]), pb_float(8, click["map_y"]))


# 编码雷达信息消息。
def msg_radar_info_to_client(sim: dict) -> bytes:
    """@brief 2.2.19 雷达位置（触发式）：8 个嵌套 RadarSingleRobotInfo（对方 1/3/4/7 + 己方 1/3/4/7）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `for x, y, highlight in sim["radar"]:`
    @return bytes
    @note 编码/解析调用链：_concat / pb_message / pb_uint。
    @note 读取 sim 字段：radar（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 保存各嵌套字段字节。
    parts = []
    # 循环遍历：for x, y, highlight in sim["radar"]。
    for x, y, highlight in sim["radar"]:
        # 组装单台机器人紧凑消息。
        sub = _concat(pb_uint(1, x), pb_uint(2, y), pb_uint(3, highlight))
        # 以字段 1 嵌套编码。
        parts.append(pb_message(1, sub))
    # 拼接全部嵌套字段。
    return _concat(*parts)


# 编码自定义字节块消息。
def msg_custom_byte_block(sim: dict) -> bytes:
    """@brief 2.2.20 机器人自定义数据流（50Hz，对应 0x0310，上限 300 字节）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `counter = sim["custom_byte_counter"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_bytes。
    @note 读取 sim 字段：custom_byte_counter（含义见 _new_sim()）。
    @note 50Hz 高频自定义数据流，可用 --no-custom-byte 关闭，避免调试视频时占用带宽。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 counter：读取模拟状态字段 自定义字节块计数器。
    counter = sim["custom_byte_counter"]
    # 计算并赋值 payload：二进制编码构造。
    payload = bytes([counter & 0xFF]) + b"MOCK-CUSTOM-BLOCK" + bytes([(counter >> 8) & 0xFF])
    # 仅包含字段 1 的字节负载。
    return _concat(pb_bytes(1, payload))


# 编码性能选择同步消息。
def msg_robot_performance_selection_sync(sim: dict) -> bytes:
    """@brief 2.2.24 性能体系状态同步（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `p = sim["performance"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：performance（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 p：读取模拟状态字段 性能体系选择。
    p = sim["performance"]
    # 编码 protobuf 字段号 1（pb_uint）：p["shooter"]), pb_uint(2, p["c。
    return _concat(pb_uint(1, p["shooter"]), pb_uint(2, p["chassis"]),
                   # 编码 protobuf 字段号 3（pb_uint）：p["sentry_control"]。
                   pb_uint(3, p["sentry_control"]))


# 编码符文状态同步消息。
def msg_rune_status_sync(sim: dict) -> bytes:
    """@brief 2.2.27 能量机关状态（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `r = sim["rune"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_float / pb_uint。
    @note 读取 sim 字段：rune（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 r：读取模拟状态字段 符文状态。
    r = sim["rune"]
    # 编码 protobuf 字段号 1（pb_uint）：r["status"]), pb_uint(2, r["ar。
    return _concat(pb_uint(1, r["status"]), pb_uint(2, r["arms"]),
                   # 编码 protobuf 字段号 3（pb_float）：r["avg_rings"]。
                   pb_float(3, r["avg_rings"]))


# 编码前哨状态同步消息。
def msg_sentry_status_sync(sim: dict) -> bytes:
    """@brief 2.2.28 哨兵姿态（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `t = sim["sentry"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：sentry（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 t：读取模拟状态字段 哨兵状态。
    t = sim["sentry"]
    # 编码 protobuf 字段号 1（pb_uint）：t["posture"]), pb_uint(2, 1 if。
    return _concat(pb_uint(1, t["posture"]), pb_uint(2, 1 if t["weakened"] else 0),
                   # 编码 protobuf 字段号 3（pb_uint）：1 if t["powered"] else 0。
                   pb_uint(3, 1 if t["powered"] else 0))


# 编码飞镖选择目标状态同步消息。
def msg_dart_select_target_status_sync(sim: dict) -> bytes:
    """@brief 2.2.30 飞镖目标选择状态（1Hz）。

    @param sim 全局模拟状态 dict，字段定义见 _new_sim()；类型注解 dict；用于 `d = sim["dart"]`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 读取 sim 字段：dart（含义见 _new_sim()）。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 计算并赋值 d：读取模拟状态字段 飞镖状态。
    d = sim["dart"]
    # 编码 protobuf 字段号 1（pb_uint）：d["target"]), pb_uint(2, d["op。
    return _concat(pb_uint(1, d["target"]), pb_uint(2, d["open"]))


# 编码前哨控制结果消息。
def msg_sentry_ctrl_result(command_id: int, result_code: int) -> bytes:
    """@brief 2.2.32 哨兵控制指令回执（触发式）。

    @param command_id 上行指令编号，用于回执配对；类型注解 int；用于 `return _concat(pb_uint(1, command_id), pb_uint(2, result`
    @param result_code 回执结果码，0 表示成功；类型注解 int；用于 `return _concat(pb_uint(1, command_id), pb_uint(2, result`
    @return bytes
    @note 编码/解析调用链：_concat / pb_uint。
    @note 手写的 protobuf 编码器：字段号必须与 proto/messages.proto 一致，改动后跑 python tools/mock_rm_server.py --selftest 验证。
    """
    # 拼接命令号与结果码字段。
    return _concat(pb_uint(1, command_id), pb_uint(2, result_code))


# ---------------------------------------------------------------------------
# 三、最小 MQTT 3.1.1 broker
# ---------------------------------------------------------------------------


def _read_exact(sock: socket.socket, size: int) -> bytes:
    """@brief 从 socket 精确读取 size 字节；对端关闭则抛 ConnectionError。

    @param sock 已建立连接的 socket；类型注解 socket.socket；用于 `chunk = sock.recv(size - len(buf))`
    @param size 必须精确读满的字节数；类型注解 int；用于 `while len(buf) < size:`
    @return bytes
    @note socket.recv 不保证一次收满，必须循环拼到 size 字节；连接断开返回空字节时抛错。
    """
    # 输出接收缓冲。
    buf = bytearray()
    # 循环直到读满指定字节数。
    while len(buf) < size:
        # 读取剩余部分。
        chunk = sock.recv(size - len(buf))
        # 对端关闭连接时抛错。
        if not chunk:
            # 校验失败：抛出 ConnectionError（peer closed）。
            raise ConnectionError("peer closed")
        # 追加已读字节。
        buf.extend(chunk)
    # 返回完整字节串。
    return bytes(buf)


# 读取 MQTT 剩余长度变长编码。
def _read_remaining_length(sock: socket.socket) -> int:
    """@brief 读取 MQTT 可变长度字段（每字节 7 位，最高位为续读标志）。

    @param sock 已建立连接的 socket；类型注解 socket.socket；用于 `byte = _read_exact(sock, 1)[0]`
    @return int
    @note 编码/解析调用链：_read_exact。
    @note MQTT 剩余长度是 1~4 字节变长整数，最高位表示后续还有字节。
    """
    # 长度乘数从 1 开始。
    multiplier = 1
    # 累积长度值。
    value = 0
    # 最多读取 4 字节变长长度。
    while True:
        # 读取一个字节。
        byte = _read_exact(sock, 1)[0]
        # 累加低 7 位贡献。
        value += (byte & 0x7F) * multiplier
        # 最高位为 0 表示结束。
        if not byte & 0x80:
            # 返回解码后的长度。
            return value
        # 乘数每次乘以 128。
        multiplier *= 128
        # 超过 4 字节仍无结束位则非法。
        if multiplier > 128 ** 3:
            # 校验失败：抛出 ValueError（malformed remaining length）。
            raise ValueError("malformed remaining length")


# 编码 MQTT 剩余长度变长字段。
def _encode_remaining_length(length: int) -> bytes:
    """@brief 把长度编码成 MQTT 可变长度字段。

    @param length MQTT 固定头之后的剩余长度；类型注解 int；用于 `byte = length % 128`
    @return bytes
    @note 与 _read_remaining_length 互为逆运算，乘数按 128 递进。
    """
    # 输出缓冲。
    out = bytearray()
    # 每次输出一个字节。
    while True:
        # 取低 7 位。
        byte = length % 128
        length //= 128
        # 还有后续字节时置续位。
        if length:
            # 追加带续位字节。
            out.append(byte | 0x80)
        # 最后一个字节。
        else:
            # 追加无续位字节并返回。
            out.append(byte)
            # 返回编码后的剩余长度字节串。
            return bytes(out)


# 轻量 MQTT broker 实现。
class MiniBroker:
    """够用就好的 MQTT broker：接受连接、回 CONNACK/SUBACK/PINGRESP、并向订阅者推送 PUBLISH。"""

    # 初始化 broker 参数。
    def __init__(self, host: str, port: int, on_uplink=None):
        """@brief 初始化 broker：保存监听地址，准备客户端列表/锁/停止事件，并登记上行指令回调。

        @param host broker 监听地址；类型注解 str；用于 `self.host = host`
        @param port broker 监听端口；类型注解 int；用于 `self.port = port`
        @param on_uplink 收到客户端 PUBLISH 时触发的回调（Scenario.handle_uplink）；用于 `self.on_uplink = on_uplink`
        @note 只在本文件内实现一个最小 MQTT 3.1.1 broker，不引入 paho / mosquitto。
        """
        # 保存监听地址。
        self.host = host
        # 保存监听端口（0 表示自动分配）。
        self.port = port
        # 所有已连接客户端 socket
        self._clients = []
        # socket -> {addr, client_id, subscriptions, send_lock}
        self._client_info = {}
        # 保护客户端集合的互斥锁。
        self._lock = threading.Lock()
        # 停止事件。
        self._stop = threading.Event()
        # 监听就绪事件。
        self._ready = threading.Event()
        # 监听 socket 句柄。
        self._server = None
        # 绑定失败时保存的异常。
        self._bind_error = None
        # 上行指令回调：收到客户端 PUBLISH 时调用 on_uplink(topic, payload)。
        # 由外层的 Scenario.handle_uplink 实现"裁判系统响应指令"的闭环。
        self.on_uplink = on_uplink

    # ---- 对外接口 ----

    def start(self):
        """@brief 启动监听线程（daemon，主线程退出即结束）。

        @note 实现要点：`thread = threading.Thread(target=self._accept_loop, daemon=True)`。
        """
        # 创建并启动接受连接线程。
        thread = threading.Thread(target=self._accept_loop, daemon=True)
        # 启动 daemon 线程。
        thread.start()

    # 向所有订阅客户端发布消息。
    def publish(self, topic: str, payload: bytes):
        """@brief 向所有已连接客户端推送一条 QoS0 PUBLISH。

        @param topic MQTT 话题名，取值即 proto/messages.proto 里的消息类型名；类型注解 str；用于 `topic_bytes = topic.encode("utf-8")`
        @param payload 消息体字节串（protobuf 序列化结果或私有二进制包）；类型注解 bytes；用于 `body = struct.pack(">H", len(topic_bytes)) + topic_bytes`
        @note 编码/解析调用链：_encode_remaining_length。
        @note 对已订阅的客户端逐个发 PUBLISH；topic 名直接作为协议消息类型。
        """
        # 计算并赋值 topic_bytes：UTF-8 字节编码。
        topic_bytes = topic.encode("utf-8")
        # MQTT 的 topic 长度是 2 字节大端（不是 varint），这里容易写错。
        body = struct.pack(">H", len(topic_bytes)) + topic_bytes + payload
        # 计算并赋值 packet：b"\x30" + _encode_remaining_length。
        packet = b"\x30" + _encode_remaining_length(len(body)) + body
        # 加锁复制客户端集合快照。
        with self._lock:
            # 复制客户端列表。
            clients = list(self._clients)
            # 复制每个客户端的订阅信息。
            infos = {client: self._client_info.get(client) for client in clients}
        # 逐个客户端发送。
        for client in clients:
            # 保持原 mock 行为：向所有连接推送。订阅列表用于日志/状态展示，
            # 不在此引入过滤，以免已有“先收后订阅”的联调脚本行为变化。
            try:
                # 发送 PUBLISH 报文。
                self._send_locked(client, packet, infos.get(client))
            # 发送失败视为连接失效。
            except OSError:
                # 移除失效客户端。
                self._drop(client)

    # 线程安全地发送报文。
    @staticmethod
    # 静态方法：向单个客户端发送完整报文。
    def _send_locked(client, packet, info=None):
        """向单个 MQTT 客户端完整发送一个控制包。

        Args:
            client: 目标 socket。
            packet: 已编码的 MQTT 控制包字节串。
            info: 该连接的信息字典；存在 ``send_lock`` 时用它串行化发送。

        Note:
            broker 的多个场景线程可能同时 publish；同一 socket 的 sendall
            必须由每连接锁保护，避免不同 MQTT 包的字节相互穿插。
            本函数不吞掉 OSError，由 publish/_serve 的调用方负责断连清理。
        """
        # 计算并赋值 send_lock：读取字段（带默认值）。
        send_lock = (info or {}).get("send_lock")
        # 客户端没有写锁时直接发送。
        if send_lock is None:
            # 测试或尚未登记锁的连接直接发送。
            client.sendall(packet)
        # 有写锁则加锁后发送。
        else:
            # 持有连接级锁直到整个 packet 发送完毕。
            with send_lock:
                # 发送全部字节。
                client.sendall(packet)

    # 静态方法：MQTT 通配符主题匹配。
    @staticmethod
    # 判断 topic 是否匹配 topic_filter。
    def _topic_matches(topic: str, topic_filter: str) -> bool:
        """最小 MQTT +/# 通配匹配；普通 topic 精确比较。"""
        # 计算并赋值 levels：字符串切分。
        levels = topic.split("/")
        # 计算并赋值 filters：字符串切分。
        filters = topic_filter.split("/")
        # 逐级比较主题过滤串。
        for index, pattern in enumerate(filters):
            # 条件判断：if pattern == "#"。
            if pattern == "#":
                # 过滤器以 # 结尾时匹配剩余全部层级。
                return index == len(filters) - 1
            # 层级不足直接不匹配。
            if index >= len(levels):
                # 过滤器层级多于 topic 层级，不匹配。
                return False
            # 条件判断：if pattern != "+" and pattern != levels[index]。
            if pattern != "+" and pattern != levels[index]:
                # 层级不相等且非 + 通配则不匹配。
                return False
        # 层级数必须完全一致。
        return len(levels) == len(filters)

    # 返回当前已连接客户端快照。
    def client_snapshot(self):
        """返回当前客户端身份、地址与订阅的可打印快照。"""
        # 加锁读取客户端信息。
        with self._lock:
            # 返回结果：[{"client_id": info.get("client_id"),。
            return [{"client_id": info.get("client_id"),
                     # 映射项 address：address。
                     "address": info.get("address"),
                     # 映射项 subscriptions：subscriptions。
                     "subscriptions": [dict(item) for item in info.get("subscriptions", [])]}
                    # 组装 client_id 与订阅列表快照。
                    for info in self._client_info.values()]

    # 等待监听就绪。
    def wait_ready(self, timeout=3.0):
        """等待监听 socket 完成 bind/listen；返回是否成功。"""
        # 等待 ready 事件。
        self._ready.wait(timeout)
        # 成功就绪且无绑定错误才返回 True。
        return self._bind_error is None and self._ready.is_set()

    # 请求停止 broker 并关闭资源。
    def stop(self):
        """停止 accept 线程并关闭监听端及所有客户端连接。"""
        # 置停止标志。
        self._stop.set()
        # 取出监听 socket。
        server = self._server
        # 存在监听 socket 时关闭。
        if server is not None:
            # 尝试关闭监听 socket。
            try:
                # 关闭监听 socket 以唤醒 accept。
                server.close()
            # 关闭失败忽略。
            except OSError:
                # 忽略 OSError。
                pass
        # 加锁复制客户端列表。
        with self._lock:
            # 复制客户端列表。
            clients = list(self._clients)
        # 逐个断开客户端。
        for client in clients:
            # 移除并关闭客户端。
            self._drop(client)

    # ---- 内部实现 ----

    def _drop(self, client: socket.socket):
        """@brief 把断开的客户端从列表里移除。

        @param client 单个已 accept 的客户端 socket；类型注解 socket.socket；用于 `if client in self._clients:`
        @note 实现要点：`with self._lock:`。
        """
        # 加锁后从集合移除客户端。
        with self._lock:
            # 客户端仍在集合中。
            if client in self._clients:
                # 从集合移除。
                self._clients.remove(client)
            # 取出并移除客户端订阅信息。
            info = self._client_info.pop(client, None)
        # 有订阅信息时输出断开日志。
        if info is not None:
            # 打印输出：[broker] 断开 clientID=%s addr=%s:%s。
            print("[broker] 断开 clientID=%s addr=%s:%s"
                  # 日志格式化参数续行：(info.get("client_id") or "<unknown>",。
                  % (info.get("client_id") or "<unknown>",
                     # 日志参数续行：客户端地址。
                     info["address"][0], info["address"][1]))
        # 关闭客户端 socket。
        try:
            # 关闭连接。
            client.close()
        # 关闭失败忽略。
        except OSError:
            # 忽略 OSError。
            pass

    # 接受连接主循环。
    def _accept_loop(self):
        """@brief 接受连接；每个连接起一个线程处理 MQTT 控制包。

        @note 实现要点：`server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)`。
        """
        # 创建 TCP 监听 socket。
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        # Linux 下 SO_REUSEADDR 允许 broker 在 TIME_WAIT 后快速重启；
        # 端口已被真正监听时 bind 仍会报 EADDRINUSE，避免两个 broker 互抢客户端。
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        # 保存监听 socket 句柄。
        self._server = server
        # 尝试绑定并监听。
        try:
            # 绑定监听地址。
            server.bind((self.host, self.port))
            # 开始监听，队列长度 8。
            server.listen(8)
        # 捕获绑定异常。
        except OSError as exc:
            # 保存绑定错误供 wait_ready 报告。
            self._bind_error = exc
            # 标记就绪事件（虽失败也置位）。
            self._ready.set()
            # 打印输出：[broker] 端口 {self.host}:{self.port} 绑定失败（{exc}）。。
            print(f"[broker] 端口 {self.host}:{self.port} 绑定失败（{exc}）。"
                  # 文本续行：可能已有另一个 mock 在跑，请先结束它。。
                  f"可能已有另一个 mock 在跑，请先结束它。")
            # 绑定失败时关闭 socket。
            server.close()
            # 结束接受循环。
            return
        # 端口为 0 时读取内核分配的端口。
        if self.port == 0:
            # 记录实际监听端口。
            self.port = server.getsockname()[1]
        # 标记监听就绪。
        self._ready.set()
        # 打印输出：[broker] 监听 {self.host}:{self.port}，等 RoboGo 连接……。
        print(f"[broker] 监听 {self.host}:{self.port}，等 RoboGo 连接……")
        # 循环接受连接直到停止。
        while not self._stop.is_set():
            # 尝试接受一个客户端连接。
            try:
                # 阻塞接受新连接。
                client, addr = server.accept()
            # 监听 socket 关闭时退出循环。
            except OSError:
                # 退出接受循环。
                break
            # 打印输出：[broker] TCP 接入 {addr[0]}:{addr[1]}（等待 CONNECT）。
            print(f"[broker] TCP 接入 {addr[0]}:{addr[1]}（等待 CONNECT）")
            # 设置客户端读写超时。
            client.settimeout(10.0)
            # 加锁登记新客户端。
            with self._lock:
                # 加入客户端列表。
                self._clients.append(client)
                # 初始化客户端订阅信息字典。
                self._client_info[client] = {
                    # 映射/范围条目：address。
                    "address": addr, "client_id": None, "subscriptions": [],
                    # 映射项 send_lock：threading.Lock()。
                    "send_lock": threading.Lock(),
                # 订阅信息字典结束。
                }
            # 启动客户端处理线程。
            threading.Thread(target=self._serve, args=(client,), daemon=True).start()
        # 循环结束：关闭监听 socket。
        try:
            # 关闭监听 socket。
            server.close()
        # 关闭失败忽略。
        except OSError:
            # 忽略 OSError。
            pass

    # 单个客户端会话处理。
    def _serve(self, client: socket.socket):
        """@brief 处理单个客户端的控制包，直到断开。

        @param client 单个已 accept 的客户端 socket；类型注解 socket.socket；用于 `header = _read_exact(client, 1)[0]`
        @note 编码/解析调用链：_encode_remaining_length / _read_exact / _read_remaining_length。
        @note 按固定头首字节区分 CONNECT / SUBSCRIBE / PUBLISH / PINGREQ / DISCONNECT；收到 PUBLISH 时回调 on_uplink 让 Scenario 改比赛状态。
        """
        # 加锁读取客户端订阅信息。
        with self._lock:
            # 返回该客户端的订阅信息字典。
            info = self._client_info.get(client)
        # 进入报文处理循环。
        try:
            # 直到 broker 停止。
            while not self._stop.is_set():
                # 读取首字节（报文类型与标志）。
                header = _read_exact(client, 1)[0]
                # 高 4 位为报文类型。
                packet_type = header >> 4
                # 读取剩余长度。
                length = _read_remaining_length(client)
                # 计算并赋值 body：三元条件取值。
                body = _read_exact(client, length) if length else b""
                # CONNECT
                if packet_type == 1:
                    # 计算并赋值 client_id：""。
                    client_id = ""
                    # 处理 CONNECT 报文。
                    try:
                        # 读取可变头前两个字节的协议名长度。
                        if len(body) >= 2:
                            # 解析网络字节序 uint16。
                            protocol_len = struct.unpack(">H", body[:2])[0]
                            # 跳过协议名与协议级别 4 字节。
                            payload_pos = 2 + protocol_len + 4
                            # 解析网络字节序 uint16。
                            cid_len = struct.unpack(">H", body[payload_pos:payload_pos + 2])[0]
                            # 读取 client_id 字符串（容错解码）。
                            client_id = body[payload_pos + 2:payload_pos + 2 + cid_len].decode(
                                # 文本续行：utf-8。
                                "utf-8", "replace")
                    # 捕获长度不足或解码异常。
                    except (struct.error, UnicodeError):
                        # 计算并赋值 client_id："<malformed>"。
                        client_id = "<malformed>"
                    # 加锁更新该连接的 client_id。
                    with self._lock:
                        # 取出客户端信息。
                        info = self._client_info.get(client)
                        # 存在记录则写入 client_id。
                        if info is not None:
                            # 计算并赋值 info["client_id"]：client_id。
                            info["client_id"] = client_id
                    # CONNACK 接受
                    self._send_locked(client, b"\x20\x02\x00\x00", info)
                    # CONNECT 后取消临时读取超时。
                    client.settimeout(None)
                    # 打印输出：[broker] CONNECT clientID=%s -> CONNACK。
                    print("[broker] CONNECT clientID=%s -> CONNACK" % (client_id or "<empty>"))
                # SUBSCRIBE
                elif packet_type == 8:
                    # SUBSCRIBE 前两字节为报文标识符。
                    packet_id = body[:2]
                    # 保存主题过滤器列表。
                    filters = []
                    # 保存订阅项（过滤器 + QoS）。
                    subscriptions = []
                    # 从报文标识符之后开始解析。
                    pos = 2
                    # 循环解析每个 topic filter。
                    while pos + 3 <= len(body):
                        # 解析网络字节序 uint16。
                        topic_len = struct.unpack(">H", body[pos:pos + 2])[0]
                        # 跳过 topic 长度两字节。
                        pos += 2
                        # 长度越界说明 SUBSCRIBE 被截断。
                        if pos + topic_len + 1 > len(body):
                            # 校验失败：抛出 ValueError（SUBSCRIBE topic/QoS 被截断）。
                            raise ValueError("SUBSCRIBE topic/QoS 被截断")
                        # 计算并赋值 topic_filter：按编码解码为字符串。
                        topic_filter = body[pos:pos + topic_len].decode("utf-8", "replace")
                        # 取请求 QoS 的低 2 位。
                        qos = body[pos + topic_len] & 0x03
                        # 记录过滤器字符串。
                        filters.append(topic_filter)
                        # 向列表追加元素。
                        subscriptions.append({"filter": topic_filter, "qos": qos})
                        # 跳过 topic 与 QoS 字节
                        pos += topic_len + 1
                    # 加锁合并订阅表。
                    with self._lock:
                        # 取出客户端信息。
                        info = self._client_info.get(client)
                        # 存在记录则合并。
                        if info is not None:
                            # 计算并赋值 known：{item["filter"]: item for item in 。
                            known = {item["filter"]: item for item in info["subscriptions"]}
                            # 逐个合并订阅项。
                            for item in subscriptions:
                                # 计算并赋值 known[item["filter"]]：item。
                                known[item["filter"]] = item
                            # 计算并赋值 info["subscriptions"]：list(known.values())。
                            info["subscriptions"] = list(known.values())
                            # 计算并赋值 client_id：读取字段（带默认值）。
                            client_id = info.get("client_id")
                        # 客户端无信息时记空 id。
                        else:
                            # 无记录时 client_id 置空。
                            client_id = None
                    # 输出每条订阅日志。
                    for item in subscriptions:
                        # 打印输出：[broker] SUBSCRIBE clientID=%s topic=%s QoS=%d。
                        print("[broker] SUBSCRIBE clientID=%s topic=%s QoS=%d"
                              # 日志格式化参数续行：(client_id or "<unknown>", item["filter"], item["q。
                              % (client_id or "<unknown>", item["filter"], item["qos"]))
                    # 按请求 QoS 授予（本 broker 最多支持 QoS1）；真实 broker 也是逐项返回 granted QoS。
                    granted = bytes(min(item["qos"], 1) for item in subscriptions)
                    # 计算并赋值 suback：b"\x90" + _encode_remaining_length。
                    suback = b"\x90" + _encode_remaining_length(2 + len(filters)) + packet_id + granted
                    # SUBACK 逐项回显授予的 QoS
                    self._send_locked(client, suback, info)
                    # 打印输出：[broker] SUBSCRIBE clientID=%s 共 %d 项 -> SUBACK(granted=%s)。
                    print("[broker] SUBSCRIBE clientID=%s 共 %d 项 -> SUBACK(granted=%s)"
                          # 日志格式化参数续行：(client_id or "<unknown>", len(filters), list(gran。
                          % (client_id or "<unknown>", len(filters), list(granted)))
                # PINGREQ
                elif packet_type == 12:
                    # 调用方法 self._send_locked。
                    self._send_locked(client, b"\xd0\x00", info)
                # 客户端上行 PUBLISH（9 类控制指令）
                elif packet_type == 3:
                    # 取 PUBLISH 的 QoS 标志。
                    qos = (header >> 1) & 0x03
                    # 至少包含主题长度字段。
                    if len(body) >= 2:
                        # 解析网络字节序 uint16。
                        topic_len = struct.unpack(">H", body[:2])[0]
                        # 计算并赋值 topic：按编码解码为字符串。
                        topic = body[2:2 + topic_len].decode("utf-8", "replace")
                        # 跳过 topic 字符串后的位置。
                        pos = 2 + topic_len
                        # QoS1 且带报文标识符时读取。
                        if qos == 1 and len(body) >= pos + 2:
                            # 取出 packet_id。
                            packet_id = body[pos:pos + 2]
                            # 跳过 packet_id 两字节。
                            pos += 2
                            # PUBACK
                            self._send_locked(client, b"\x40\x02" + packet_id, info)
                        # 剩余部分即 payload。
                        payload = body[pos:]
                        # 有回调且负载非空则转发处理。
                        if self.on_uplink is not None and payload:
                            # 保护回调避免异常中断会话。
                            try:
                                # 调用上行指令处理回调。
                                self.on_uplink(topic, payload)
                            # 单条指令解析失败不能拖垮 broker
                            except Exception as exc:
                                # 打印输出：[broker] 上行指令处理异常 topic=%s: %s。
                                print("[broker] 上行指令处理异常 topic=%s: %s" % (topic, exc))
                # DISCONNECT
                elif packet_type == 14:
                    # 收到 DISCONNECT 结束会话。
                    break
        # 连接异常或协议错误结束会话。
        except (ConnectionError, OSError, ValueError):
            # 忽略异常，进入清理。
            pass
        # 无论何种结束都清理客户端。
        finally:
            # 从 broker 移除并关闭客户端。
            self._drop(client)


# ---------------------------------------------------------------------------
# 四、模拟数据与场景
# ---------------------------------------------------------------------------


def _new_sim(robot_id: int) -> dict:
    """@brief 初始化一份假比赛状态（默认值贴近 2027 规则：基地 10000、前哨 1000）。

    @param robot_id 本机登录的机器人编号；类型注解 int；用于 `is_red = robot_id < 100`
    @return dict
    @note 整个模拟裁判系统的初始状态都集中在这里，改初始值比在各 msg_* 里改更可靠。
    """
    # robot_id < 100 判定为红方。
    is_red = robot_id < 100
    # 返回模拟状态字典。
    return {
        # 映射项 robot_id：robot_id。
        "robot_id": robot_id,
        # 映射项 robot_type：1 if robot_id % 100 == 1 else (7 if robo。
        "robot_type": 1 if robot_id % 100 == 1 else (7 if robot_id % 100 == 7 else 3),
        # 映射项 max_health：400。
        "max_health": 400,
        # 映射项 health：400。
        "health": 400,
        # 映射项 heat：0.0。
        "heat": 0.0,
        # 映射项 ammo：100。
        "ammo": 100,
        # 映射项 fired：0。
        "fired": 0,
        # 映射项 buffer_energy：60。
        "buffer_energy": 60,
        # 映射项 economy：1200。
        "economy": 1200,
        # 映射项 economy_total：2600。
        "economy_total": 2600,
        # 映射项 base_ally：10000。
        "base_ally": 10000,
        # 映射项 base_enemy：10000。
        "base_enemy": 10000,
        # 0 = 拥有 100% 防御增益
        "base_ally_status": 0,
        # 映射项 base_enemy_status：0。
        "base_enemy_status": 0,
        # 1 = 己方完全控制
        "base_ally_ctrl": 1,
        # 2 = 己方临时控制对方基地（故意做不对称，方便看控制度拆分）
        "base_enemy_ctrl": 2,
        # 映射项 outpost_r：1000。
        "outpost_r": 1000,
        # 映射项 outpost_b：1000。
        "outpost_b": 1000,
        # 1 己方完全 / 2 己方临时 / 3 对方临时 / 4 对方完全
        "outpost_r_status": 1,
        # 映射项 outpost_b_status：4。
        "outpost_b_status": 4,
        # 己方 1/3/4/7 + 对方 1/3/4/7
        "robot_health": [400, 400, 400, 400, 400, 400, 400, 400],
        # 映射项 robot_bullets：[100, 100, 100, 100]。
        "robot_bullets": [100, 100, 100, 100],
        # 映射项 damage_ally：0。
        "damage_ally": 0,
        # 映射项 damage_enemy：0。
        "damage_enemy": 0,
        # 映射项 cp_ally：0。
        "cp_ally": 0,
        # 映射项 cp_enemy：0。
        "cp_enemy": 0,
        # 映射项 modular_42mm：0。
        "modular_42mm": 0,
        # 映射项 core_state：1。
        "core_state": 1,
        # 映射项 core_putin：0。
        "core_putin": 0,
        # 映射项 core_move：0。
        "core_move": 0,
        # 映射项 core_rotate：0。
        "core_rotate": 0,
        # 映射项 core_remain_all：0。
        "core_remain_all": 0,
        # 映射项 core_remain_step：0。
        "core_remain_step": 0,
        # 映射项 countdown：420。
        "countdown": 420,
        # 映射项 red_score：0。
        "red_score": 0,
        # 映射项 blue_score：0。
        "blue_score": 0,
        # 映射项 _is_red：is_red。
        "_is_red": is_red,
        # ---- 以下为「全量数据 + 指令闭环」新增的状态 ----
        "tech_level": 0,
        # 映射项 encryption_level：0。
        "encryption_level": 0,
        # 映射项 penalty_count：0。
        "penalty_count": 0,
        # [(机制ID, 剩余秒)]，2.2.6
        "mechanisms": [],
        # 映射/范围条目：injury。
        "injury": {"total": 0, "collision": 0, "small": 0, "large": 0, "dart": 0,
                   # 映射/范围条目：module。
                   "module": 0, "offline": 0, "penalty": 0, "server": 0, "killer_id": 0},
        # 映射/范围条目：respawn。
        "respawn": {"pending": False, "total": 100, "progress": 0,
                    # 映射/范围条目：free。
                    "free": True, "cost": 0, "can_pay": False},
        # 映射/范围条目：position。
        "position": {"x": 5.0, "y": 12.0, "z": 0.0, "yaw": 90.0},
        # [(robot_id, type, level, max_time, left_time)]
        "buffs": [],
        # 映射/范围条目：path_plan。
        "path_plan": {"intention": 1, "start_x": _PATROL_START_X, "start_y": _PATROL_START_Y,
                      # 映射/范围条目：offset_x。
                      "offset_x": list(_PATROL_OFFSET_X), "offset_y": list(_PATROL_OFFSET_Y),
                      # 映射项 sender_id：7}。
                      "sender_id": 7},
        # 映射/范围条目：last_map_click。
        "last_map_click": {"is_send_all": 2, "robot_id": bytes([1, 3, 4, 7, 0, 0, 0]),
                           # 映射/范围条目：mode。
                           "mode": 1, "enemy_id": 0, "ascii": 0, "type": 1,
                           # 映射/范围条目：map_x。
                           "map_x": 12.5, "map_y": 8.0},
        # 8 槽位顺序（2027 协议 2.2.19）：对方 1/3/4/7 + 己方 1/3/4/7；坐标单位是 dm（场地 280×150）。
        # 默认雷达初始坐标表（8 个槽位，格式为 x, y, highlight）。
        "radar": [(246, 116, 0), (214, 96, 0), (198, 110, 0), (188, 100, 0),
                  (34, 34, 0), (62, 46, 0), (78, 72, 0), (86, 40, 0)],
        # 映射项 custom_byte_counter：0。
        "custom_byte_counter": 0,
        # 映射/范围条目：performance。
        "performance": {"shooter": 1, "chassis": 1, "sentry_control": 0},
        # 映射/范围条目：rune。
        "rune": {"status": 1, "arms": 0, "avg_rings": 0.0},
        # 映射/范围条目：sentry。
        "sentry": {"posture": 1, "weakened": False, "powered": False},
        # 映射/范围条目：dart。
        "dart": {"target": 1, "open": 0},
        # 映射/范围条目：assembly。
        "assembly": {"active": False, "difficulty": 0, "elapsed": 0},
        # 触发式消息待发队列 [(topic, bytes)]
        "pending_messages": [],
        # 最近收到的上行指令（最多 50 条）
        "uplink_log": [],
    # 模拟状态字典结束。
    }


# 模拟比赛场景：周期发布状态并处理上行指令。
class Scenario:
    """按固定频率下发假数据，并响应键盘指令。"""

    # 初始化场景状态。
    def __init__(self, broker: MiniBroker, robot_id: int, send_custom_byte: bool = True):
        """@brief 初始化场景：按 robot_id 建比赛状态快照，并准备跨线程待发队列的互斥锁。

        @param broker MiniBroker 实例，所有下行消息经它 publish；类型注解 MiniBroker；用于 `self.broker = broker`
        @param robot_id 本机登录的机器人编号；类型注解 int；用于 `self.sim = _new_sim(robot_id)`
        @param send_custom_byte 是否启用 50Hz CustomByteBlock 数据流；类型注解 bool；用于 `self.send_custom_byte = send_custom_byte`
        @note 实现要点：`self.broker = broker`。
        """
        # 保存 broker 引用。
        self.broker = broker
        # 初始化初始模拟状态。
        self.sim = _new_sim(robot_id)
        # 停止事件。
        self._stop = threading.Event()
        # 是否周期性下发自定义字节块。
        self.send_custom_byte = send_custom_byte
        # 上行回调运行在 broker 的客户端线程，主循环运行在场景线程；
        # 待发队列会被两边同时访问，必须加锁，否则 _flush_pending 换列表时会丢消息。
        self._queue_lock = threading.Lock()

    # ---- 主循环 ----

    def run(self):
        """@brief 主循环：按协议频率分档下发 —— 50Hz / 10Hz / 5Hz / 1Hz + 触发式队列。

        @note 编码/解析调用链：msg_custom_byte_block / msg_robot_dynamic。
        @note 读取 sim 字段：custom_byte_counter（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：CustomByteBlock / RobotDynamicStatus。
        @note 四档频率 50Hz / 10Hz / 5Hz / 1Hz 用各自独立时间戳判断，避免某一档阻塞时拖垮其它档；每轮末尾 sleep(0.01) 让出 CPU。
        """
        # 主循环计次。
        tick = 0
        # 上次 1Hz 发送时刻。
        last_1hz = time.time()
        # 上次 5Hz 发送时刻。
        last_5hz = time.time()
        # 上次 10Hz 发送时刻。
        last_10hz = time.time()
        # 上次 50Hz 发送时刻。
        last_50hz = time.time()
        # 直到收到停止请求。
        while not self._stop.is_set():
            # 当前时刻。
            now = time.time()
            # 50Hz：机器人自定义数据流（可用 --no-custom-byte 关闭，避免干扰视频解码调试）
            if self.send_custom_byte and now - last_50hz >= 0.02:
                # 刷新 50Hz 计时。
                last_50hz = now
                # 累加更新 self.sim["custom_byte_counter"]：1。
                self.sim["custom_byte_counter"] += 1
                # 调用 self.broker.publish 完成操作。
                self.broker.publish("CustomByteBlock", msg_custom_byte_block(self.sim))
            # 10Hz：机器人实时数据
            if now - last_10hz >= 0.1:
                # 刷新 10Hz 计时。
                last_10hz = now
                # 调用 self.broker.publish 完成操作。
                self.broker.publish("RobotDynamicStatus", msg_robot_dynamic(self.sim))
            # 5Hz：比赛全局状态
            if now - last_5hz >= 0.2:
                # 刷新 5Hz 计时。
                last_5hz = now
                # 5Hz 发布比赛状态。
                self._publish_game_status()
            # 1Hz：其余全部定频下行 + 状态推进
            if now - last_1hz >= 1.0:
                # 刷新 1Hz 计时。
                last_1hz = now
                # 主循环计次加一。
                tick += 1
                # 推进模拟状态。
                self._advance_state(tick)
                # 发布 1Hz 状态消息。
                self._publish_1hz(tick)
            # 触发式消息（上行指令回执、事件、判罚等）
            self._flush_pending()
            # 空转休眠 10ms。
            time.sleep(0.01)

    # 把消息加入待刷新队列。
    def _queue(self, topic: str, payload: bytes):
        """@brief 把触发式消息放进待发队列（由主循环统一发送，避免多线程直接碰 socket）。

        @param topic MQTT 话题名，取值即 proto/messages.proto 里的消息类型名；类型注解 str；用于 `self.sim["pending_messages"].append((topic, payload))`
        @param payload 消息体字节串（protobuf 序列化结果或私有二进制包）；类型注解 bytes；用于 `self.sim["pending_messages"].append((topic, payload))`
        @note 读取 sim 字段：pending_messages（含义见 _new_sim()）。
        @note 键盘线程与 MQTT 线程都会产生触发式消息，统一入队后由主循环 _flush_pending 发送，避免多线程直接碰同一个 socket。
        """
        # 加锁保护待发队列。
        with self._queue_lock:
            # 向列表追加元素。
            self.sim["pending_messages"].append((topic, payload))

    # 批量刷新待发消息队列。
    def _flush_pending(self):
        """@brief 发送本帧累积的触发式消息。

        @note 读取 sim 字段：pending_messages（含义见 _new_sim()）。
        """
        # 加锁取出并清空队列。
        with self._queue_lock:
            # 计算并赋值 pending：读取模拟状态字段 待发布下行消息队列。
            pending = self.sim["pending_messages"]
            # 设置模拟状态字段 pending_messages（待发布下行消息队列）。
            self.sim["pending_messages"] = []
        # 逐条发布。
        for topic, payload in pending:
            # 调用 broker 发布。
            self.broker.publish(topic, payload)

    # 发布 5Hz GameStatus。
    def _publish_game_status(self):
        """@brief 5Hz：GameStatus。

        @note 编码/解析调用链：msg_game_status。
        @note 读取 sim 字段：blue_score, countdown, red_score（含义见 _new_sim()）。
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 计算并赋值 stage：读取模拟状态字段 阶段倒计时。
        stage = 4 if sim["countdown"] > 0 else 5
        # 调用 self.broker.publish 完成操作。
        self.broker.publish("GameStatus",
                            # 调用函数 msg_game_status。
                            msg_game_status(stage, sim["countdown"], 420 - sim["countdown"],
                                            # 日志参数续行：红蓝双方比分。
                                            sim["red_score"], sim["blue_score"]))

    # 发布 1Hz 状态消息集合。
    def _publish_1hz(self, tick: int):
        """@brief 1Hz：下发协议里所有定频下行消息（补齐原版缺的 14 条）。

        @param tick 1Hz 节拍计数，从 0 起每整秒加一；类型注解 int；用于 `if tick % 5 == 0:`
        @note 编码/解析调用链：msg_buff / msg_dart_select_target_status_sync / msg_global_logistics / msg_global_special_mechanism / msg_global_unit_status / msg_radar_info_to_client / msg_robot_injury_stat / msg_robot_module / msg_robot_path_plan_info。
        @note 读取 sim 字段：buffs（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：DartSelectTargetStatusSync / GlobalLogisticsStatus / GlobalSpecialMechanism / GlobalUnitStatus / RobotInjuryStat / RobotModuleStatus / RobotPathPlanInfo / RobotPerformanceSelectionSync。
        @note 补齐原版缺失的定频下行消息；新增协议消息时在这里加一行 publish 即可。
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 缓存 publish 函数引用。
        publish = self.broker.publish
        # 调用函数 publish。
        publish("GlobalUnitStatus", msg_global_unit_status(sim))
        # 调用函数 publish。
        publish("GlobalLogisticsStatus", msg_global_logistics(sim))
        # 调用函数 publish。
        publish("GlobalSpecialMechanism", msg_global_special_mechanism(sim))
        # 调用函数 publish。
        publish("RobotInjuryStat", msg_robot_injury_stat(sim))
        # 调用函数 publish。
        publish("RobotRespawnStatus", msg_robot_respawn_status(sim))
        # 调用函数 publish。
        publish("RobotStaticStatus", msg_robot_static(sim))
        # 调用函数 publish。
        publish("RobotModuleStatus", msg_robot_module(sim))
        # 调用函数 publish。
        publish("RobotPosition", msg_robot_position(sim))
        # 调用函数 publish。
        publish("TechCoreMotionStateSync", msg_tech_core(sim))
        # 调用函数 publish。
        publish("RobotPerformanceSelectionSync", msg_robot_performance_selection_sync(sim))
        # 调用函数 publish。
        publish("RuneStatusSync", msg_rune_status_sync(sim))
        # 调用函数 publish。
        publish("SentryStatusSync", msg_sentry_status_sync(sim))
        # 调用函数 publish。
        publish("DartSelectTargetStatusSync", msg_dart_select_target_status_sync(sim))
        # Buff：有激活增益时 1Hz 定频，直到全部失效
        for buff in list(sim["buffs"]):
            # 调用函数 publish。
            publish("Buff", msg_buff(buff))
        # 雷达 / 轨迹：协议是触发式，这里按固定间隔模拟触发
        if tick % 5 == 0:
            # 调用函数 publish。
            publish("RadarInfoToClient", msg_radar_info_to_client(sim))
        # 每 10 个 1Hz tick 触发一次慢速状态发布。
        if tick % 10 == 0:
            # 调用函数 publish。
            publish("RobotPathPlanInfo", msg_robot_path_plan_info(sim))
        # 自动事件：每 25 秒一发飞镖命中，保证事件提示层有东西可看
        if tick % 25 == 5:
            # 调用方法 self.trigger_event。
            self.trigger_event(9, "2,4")

    # 按 tick 推进模拟状态。
    def _advance_state(self, tick: int):
        """@brief 每秒推进一次比赛状态（数值/倒计时/装配/复活/Buff/机关/位置）。

        @param tick 1Hz 节拍计数，从 0 起每整秒加一；类型注解 int；用于 `sim["heat"] = 0.0 if tick % 6 == 0 else min(400.0, sim["`
        @note 编码/解析调用链：msg_event。
        @note 读取 sim 字段：ammo, assembly, buffs, core_move, core_putin, core_remain_all, core_remain_step, core_rotate, core_state, countdown（含义见 _new_sim()）。
                等
        @note 每秒推进一次本地模拟：冷却、热量回落、Buff 倒计时、装配流程等，属于本地规则，不是协议规定的字段。
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 条件判断：if sim["countdown"] > 0。
        if sim["countdown"] > 0:
            # 扣减模拟状态字段 countdown（阶段倒计时）。
            sim["countdown"] -= 1
        # 控制度：由阵地控制状态实时推算（完全控制的前哨 +1/s、基地 +3/s），
        # 而不是写死 +1/+3，这样客户端把总数拆成"前哨贡献/基地贡献"时才对得上。
        ally_rate, enemy_rate = cp_rates(sim)
        # 累加模拟状态字段 cp_ally（己方控制点）。
        sim["cp_ally"] += ally_rate
        # 累加模拟状态字段 cp_enemy（敌方控制点）。
        sim["cp_enemy"] += enemy_rate
        # 累加模拟状态字段 damage_ally（己方累计伤害）。
        sim["damage_ally"] += random.randint(60, 180)
        # 累加模拟状态字段 damage_enemy（敌方累计伤害）。
        sim["damage_enemy"] += random.randint(40, 150)
        # 设置模拟状态字段 heat（当前热量）。
        sim["heat"] = 0.0 if tick % 6 == 0 else min(400.0, sim["heat"] + 35.0)
        # 累加模拟状态字段 fired（累计发射数）。
        sim["fired"] += random.randint(0, 3)
        sim["ammo"] = max(0, 100 - sim["fired"] // 3)
        # 计算并赋值 sim["robot_health"][0]：读取模拟状态字段 当前血量。
        sim["robot_health"][0] = sim["health"]
        # 位置缓慢移动，让 RobotPosition / 小地图有变化
        sim["position"]["x"] = 5.0 + (tick % 20) * 0.8
        # 计算并赋值 sim["position"]["y"]：12.0 + (tick % 15) * 0.6。
        sim["position"]["y"] = 12.0 + (tick % 15) * 0.6
        # 计算并赋值 sim["position"]["yaw"]：float((tick * 7) % 360)。
        sim["position"]["yaw"] = float((tick * 7) % 360)
        # 复活读条推进
        r = sim["respawn"]
        # 条件判断：if r["pending"] and r["progress"] < r["total"]。
        if r["pending"] and r["progress"] < r["total"]:
            # 计算并赋值 r["progress"]：数值边界处理。
            r["progress"] = min(r["total"], r["progress"] + 10)
        # Buff 剩余时间递减，过期移除
        alive = []
        # 循环遍历：for robot_id, buff_type, level, max_time, left_time in sim["。
        for robot_id, buff_type, level, max_time, left_time in sim["buffs"]:
            # 剩余时间大于 1 秒的 Buff 继续保留。
            if left_time > 1:
                # 更新剩余时间并追加。
                alive.append((robot_id, buff_type, level, max_time, left_time - 1))
        # 设置模拟状态字段 buffs（增益列表）。
        sim["buffs"] = alive
        # 全局特殊机制计时递减
        sim["mechanisms"] = [(mid, sec - 1) for mid, sec in sim["mechanisms"] if sec > 1]
        # 装配流程：开始兑换后逐步完成 放入 -> 平移 -> 旋转，最后核心到位
        asm = sim["assembly"]
        # 条件判断：if asm["active"]。
        if asm["active"]:
            # 累加更新 asm["elapsed"]：1。
            asm["elapsed"] += 1
            # 计算并赋值 e：asm["elapsed"]。
            e = asm["elapsed"]
            # 设置模拟状态字段 core_state（科技核心状态）。
            sim["core_state"] = 2 if e < 4 else 3
            # 设置模拟状态字段 core_putin（核心投入计数）。
            sim["core_putin"] = 1 if e >= 1 else 0
            # 设置模拟状态字段 core_move（核心移动计数）。
            sim["core_move"] = 1 if e >= 2 else 0
            # 设置模拟状态字段 core_rotate（核心旋转计数）。
            sim["core_rotate"] = 1 if e >= 3 else 0
            # 设置模拟状态字段 core_remain_all（核心总剩余时间）。
            sim["core_remain_all"] = max(0, 45 - e)
            # 设置模拟状态字段 core_remain_step（核心单步剩余时间）。
            sim["core_remain_step"] = max(0, 12 - (e % 12))
        # 能量机关：激活中(2) 若干秒后变已激活(3)
        rune = sim["rune"]
        # 条件判断：if rune["status"] == 2。
        if rune["status"] == 2:
            # 计算并赋值 rune["arms"]：数值边界处理。
            rune["arms"] = min(10, rune["arms"] + 2)
            # 计算并赋值 rune["avg_rings"]：数值边界处理。
            rune["avg_rings"] = round(min(10.0, rune["avg_rings"] + 1.7), 1)
            # 条件判断：if rune["arms"] >= 10。
            if rune["arms"] >= 10:
                # 计算并赋值 rune["status"]：3。
                rune["status"] = 3
                # 调用方法 self._queue。
                self._queue("Event", msg_event(3, "10,%.1f" % rune["avg_rings"]))
                # 调用方法 self._queue。
                self._queue("Event", msg_event(4, "2"))

    # ---- 上行指令闭环：模拟裁判系统接收指令并改变比赛状态 ----

    def handle_uplink(self, topic: str, payload: bytes):
        """@brief 裁判系统侧入口：解析一条客户端上行 PUBLISH，改变状态并回推下行/回执。

        @param topic MQTT 话题名，取值即 proto/messages.proto 里的消息类型名；类型注解 str；用于 `print("[uplink] %s 解析失败: %s" % (topic, exc))`
        @param payload 消息体字节串（protobuf 序列化结果或私有二进制包）；类型注解 bytes；用于 `fields = parse_fields(payload)`
        @note 编码/解析调用链：parse_fields。
        @note 读取 sim 字段：uplink_log（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：AssemblyCommand / CommonCommand / MapClickCmd / RobotPerformanceSelectionCommand / RuneActivateCommand / SentryCtrlCommand。
        @note 按 topic 分派到各 _on_* 处理器，实现 Package 1 的指令闭环；上行指令同时记入 uplink_log，按 l 键可查看。
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 尝试解析上行 payload。
        try:
            # 按 protobuf 字段格式解码。
            fields = parse_fields(payload)
        # 解析失败视为未知指令。
        except ValueError as exc:
            # 打印输出：[uplink] %s 解析失败: %s。
            print("[uplink] %s 解析失败: %s" % (topic, exc))
            # 忽略该条指令。
            return
        # 向列表追加元素。
        sim["uplink_log"].append((time.strftime("%H:%M:%S"), topic, len(payload)))
        # 条件判断：if len(sim["uplink_log"]) > 50。
        if len(sim["uplink_log"]) > 50:
            # 移除列表元素。
            sim["uplink_log"].pop(0)
        # 按 topic 分派到对应处理函数。
        handler = {
            # 映射项 KeyboardMouseControl：self._on_keyboard_mouse。
            "KeyboardMouseControl": self._on_keyboard_mouse,
            # 映射项 CustomControl：self._on_custom_control。
            "CustomControl": self._on_custom_control,
            # 映射项 MapClickCmd：self._on_map_click。
            "MapClickCmd": self._on_map_click,
            # 映射项 AssemblyCommand：self._on_assembly。
            "AssemblyCommand": self._on_assembly,
            # 映射项 RobotPerformanceSelectionCommand：self._on_performance。
            "RobotPerformanceSelectionCommand": self._on_performance,
            # 映射项 CommonCommand：self._on_common。
            "CommonCommand": self._on_common,
            # 映射项 RuneActivateCommand：self._on_rune。
            "RuneActivateCommand": self._on_rune,
            # 映射项 DartCommand：self._on_dart。
            "DartCommand": self._on_dart,
            # 映射项 SentryCtrlCommand：self._on_sentry_ctrl。
            "SentryCtrlCommand": self._on_sentry_ctrl,
        # 查表得到处理函数。
        }.get(topic)
        # 未注册的 topic 直接忽略。
        if handler is None:
            # 忽略未知指令。
            return
        # 调用对应处理函数。
        try:
            # 传入解码后的字段映射。
            handler(fields)
        # 单条指令异常不影响整体。
        except (ValueError, KeyError, IndexError) as exc:
            # 打印输出：[uplink] %s 处理出错: %s。
            print("[uplink] %s 处理出错: %s" % (topic, exc))

    # 回复指定 topic 的当前状态。
    def _reply_state(self, *topics):
        """@brief 指令生效后立刻回推一批下行消息，让客户端马上看到结果。

        @note 涉及 MQTT 话题：DartSelectTargetStatusSync / GlobalLogisticsStatus / GlobalUnitStatus / RobotDynamicStatus / RobotModuleStatus / RobotPerformanceSelectionSync / RobotRespawnStatus / RobotStaticStatus。
        """
        # 各 topic 对应的状态编码函数。
        builders = {
            # 映射项 GlobalLogisticsStatus：msg_global_logistics。
            "GlobalLogisticsStatus": msg_global_logistics,
            # 映射项 GlobalUnitStatus：msg_global_unit_status。
            "GlobalUnitStatus": msg_global_unit_status,
            # 映射项 RobotDynamicStatus：msg_robot_dynamic。
            "RobotDynamicStatus": msg_robot_dynamic,
            # 映射项 RobotStaticStatus：msg_robot_static。
            "RobotStaticStatus": msg_robot_static,
            # 映射项 RobotModuleStatus：msg_robot_module。
            "RobotModuleStatus": msg_robot_module,
            # 映射项 RobotRespawnStatus：msg_robot_respawn_status。
            "RobotRespawnStatus": msg_robot_respawn_status,
            # 映射项 TechCoreMotionStateSync：msg_tech_core。
            "TechCoreMotionStateSync": msg_tech_core,
            # 映射项 RobotPerformanceSelectionSync：msg_robot_performance_selection_sync。
            "RobotPerformanceSelectionSync": msg_robot_performance_selection_sync,
            # 映射项 RuneStatusSync：msg_rune_status_sync。
            "RuneStatusSync": msg_rune_status_sync,
            # 映射项 SentryStatusSync：msg_sentry_status_sync。
            "SentryStatusSync": msg_sentry_status_sync,
            # 映射项 DartSelectTargetStatusSync：msg_dart_select_target_status_sync。
            "DartSelectTargetStatusSync": msg_dart_select_target_status_sync,
        # 状态编码函数表结束。
        }
        # 遍历本次需要回复的 topic。
        for topic in topics:
            # 编码并加入待发队列。
            self._queue(topic, builders[topic](self.sim))

    # 处理键鼠指令上行。
    def _on_keyboard_mouse(self, fields):
        """@brief 75Hz 键鼠：裁判系统只做转发，这里仅统计，不改变比赛状态。

        @param fields parse_fields() 得到的 {字段号: 值} 映射
        @note 读取 sim 字段：_km_count（含义见 _new_sim()）。
        """
        # 设置模拟状态字段 _km_count（_km_count）。
        self.sim["_km_count"] = self.sim.get("_km_count", 0) + 1

    # 处理自定义控制指令上行。
    def _on_custom_control(self, fields):
        """@brief 75Hz 自定义数据：仅统计长度。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `self.sim["_cc_bytes"] = self.sim.get("_cc_bytes", 0) + l`
        @note 编码/解析调用链：field_b。
        @note 读取 sim 字段：_cc_bytes（含义见 _new_sim()）。
        """
        # 设置模拟状态字段 _cc_bytes（_cc_bytes）。
        self.sim["_cc_bytes"] = self.sim.get("_cc_bytes", 0) + len(field_b(fields, 1))

    # 处理地图点击指令上行。
    def _on_map_click(self, fields):
        """@brief MapClickCmd -> 原样回推 MapClickInfo（协议 2.2.17）。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `"is_send_all": field_u(fields, 1),`
        @note 编码/解析调用链：field_b / field_f / field_u / msg_map_click_info。
        @note 读取 sim 字段：last_map_click（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：MapClickInfo。
        @note 解析 MapClickCmd 后原样回推 MapClickInfo，客户端据此在小地图上落点。
        """
        # 构造点击事件字段。
        click = {
            # 映射项 is_send_all：field_u(fields, 1)。
            "is_send_all": field_u(fields, 1),
            # 映射项 robot_id：\x00。
            "robot_id": field_b(fields, 2, b"\x00" * 7),
            # 映射项 mode：field_u(fields, 3, 1)。
            "mode": field_u(fields, 3, 1),
            # 映射项 enemy_id：field_u(fields, 4)。
            "enemy_id": field_u(fields, 4),
            # 映射项 ascii：field_u(fields, 5)。
            "ascii": field_u(fields, 5),
            # 映射项 type：field_u(fields, 6, 1)。
            "type": field_u(fields, 6, 1),
            # 映射项 map_x：field_f(fields, 7)。
            "map_x": field_f(fields, 7),
            # 映射项 map_y：field_f(fields, 8)。
            "map_y": field_f(fields, 8),
        # 点击字段字典结束。
        }
        # 设置模拟状态字段 last_map_click（最近地图点击信息）。
        self.sim["last_map_click"] = click
        # 调用方法 self._queue。
        self._queue("MapClickInfo", msg_map_click_info(click))
        # 打印输出：[uplink] MapClickCmd -> MapClickInfo mode=%s pos=(%.1f,%.1f)。
        print("[uplink] MapClickCmd -> MapClickInfo mode=%s pos=(%.1f,%.1f)"
              # 日志格式化参数续行：(click["mode"], click["map_x"], click["map_y"]))。
              % (click["mode"], click["map_x"], click["map_y"]))

    # 处理装配指令上行。
    def _on_assembly(self, fields):
        """@brief AssemblyCommand：0 开始兑换 / 1 确认装配 / 2 取消装配。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `operation = field_u(fields, 1)`
        @note 编码/解析调用链：field_u / msg_event。
        @note 读取 sim 字段：assembly, core_move, core_putin, core_remain_all, core_remain_step, core_rotate, core_state, modular_42mm, tech_level（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：GlobalLogisticsStatus / RobotModuleStatus / TechCoreMotionStateSync。
        @note 装配流程会连推 TechCoreMotionStateSync 与 Event15/16，客户端装配覆盖层依赖这条链。
        """
        # 读取操作码。
        operation = field_u(fields, 1)
        # 读取难度参数。
        difficulty = field_u(fields, 2)
        # 计算并赋值 asm：读取模拟状态字段 科技核心装配状态。
        asm = self.sim["assembly"]
        # 开始兑换：启动装配流程，核心开始运动
        if operation == 0:
            # 更新字典字段。
            asm.update({"active": True, "difficulty": difficulty, "elapsed": 0})
            # 设置模拟状态字段 core_state（科技核心状态）。
            self.sim["core_state"] = 2
            # 设置模拟状态字段 core_putin（核心投入计数）。
            self.sim["core_putin"] = self.sim["core_move"] = self.sim["core_rotate"] = 0
            # 设置模拟状态字段 core_remain_all（核心总剩余时间）。
            self.sim["core_remain_all"] = 45
            # 设置模拟状态字段 core_remain_step（核心单步剩余时间）。
            self.sim["core_remain_step"] = 12
            # 打印输出：[uplink] 装配开始兑换 难度=%u（重装进入无敌/断电流程）。
            print("[uplink] 装配开始兑换 难度=%u（重装进入无敌/断电流程）" % difficulty)
        # 确认装配：完成，授予模块化 42mm 权限
        elif operation == 1:
            # 计算并赋值 asm["active"]：False。
            asm["active"] = False
            # 设置模拟状态字段 core_state（科技核心状态）。
            self.sim["core_state"] = 1
            # 设置模拟状态字段 core_putin（核心投入计数）。
            self.sim["core_putin"] = self.sim["core_move"] = self.sim["core_rotate"] = 0
            # 设置模拟状态字段 core_remain_all（核心总剩余时间）。
            self.sim["core_remain_all"] = self.sim["core_remain_step"] = 0
            # 设置模拟状态字段 modular_42mm（模块化 42mm 权限）。
            self.sim["modular_42mm"] = 1
            # 设置模拟状态字段 tech_level（科技等级）。
            self.sim["tech_level"] = max(self.sim["tech_level"], asm["difficulty"])
            # 装配成功
            self._queue("Event", msg_event(15, "0"))
            # 成功安装模块化 42mm
            self._queue("Event", msg_event(16, ""))
            # 打印输出：[uplink] 装配确认完成 难度=%u -> 模块化42mm权限=1。
            print("[uplink] 装配确认完成 难度=%u -> 模块化42mm权限=1" % asm["difficulty"])
        # 取消装配：回到初始位
        elif operation == 2:
            # 计算并赋值 asm["active"]：False。
            asm["active"] = False
            # 设置模拟状态字段 core_state（科技核心状态）。
            self.sim["core_state"] = 1
            # 设置模拟状态字段 core_putin（核心投入计数）。
            self.sim["core_putin"] = self.sim["core_move"] = self.sim["core_rotate"] = 0
            # 设置模拟状态字段 core_remain_all（核心总剩余时间）。
            self.sim["core_remain_all"] = self.sim["core_remain_step"] = 0
            # 主动退出
            self._queue("Event", msg_event(15, "6"))
            # 打印输出：[uplink] 装配已取消。
            print("[uplink] 装配已取消")
        # 调用方法 self._reply_state。
        self._reply_state("TechCoreMotionStateSync", "RobotModuleStatus", "GlobalLogisticsStatus")

    # 处理性能选择指令上行。
    def _on_performance(self, fields):
        """@brief RobotPerformanceSelectionCommand -> 同步性能体系。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `p["shooter"] = field_u(fields, 1, p["shooter"])`
        @note 编码/解析调用链：field_u。
        @note 读取 sim 字段：performance（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：RobotPerformanceSelectionSync / RobotStaticStatus。
        """
        # 计算并赋值 p：读取模拟状态字段 性能体系选择。
        p = self.sim["performance"]
        # 解析上行 protobuf 字段号 1 更新 p["shooter"]。
        p["shooter"] = field_u(fields, 1, p["shooter"])
        # 解析上行 protobuf 字段号 2 更新 p["chassis"]。
        p["chassis"] = field_u(fields, 2, p["chassis"])
        # 解析上行 protobuf 字段号 3 更新 p["sentry_control"]。
        p["sentry_control"] = field_u(fields, 3, p["sentry_control"])
        # 调用方法 self._reply_state。
        self._reply_state("RobotPerformanceSelectionSync", "RobotStaticStatus")
        # 打印输出：[uplink] 性能体系 shooter=%u chassis=%u sentry=%u。
        print("[uplink] 性能体系 shooter=%u chassis=%u sentry=%u"
              # 日志格式化参数续行：(p["shooter"], p["chassis"], p["sentry_control"]))。
              % (p["shooter"], p["chassis"], p["sentry_control"]))

    # 处理通用控制指令上行。
    def _on_common(self, fields):
        """@brief CommonCommand：兑换发弹量 / 复活 / 远程补弹 / 远程回血。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `cmd = field_u(fields, 1)`
        @note 编码/解析调用链：field_u。
        @note 读取 sim 字段：ammo, economy, health, max_health, respawn, robot_bullets（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：GlobalLogisticsStatus / GlobalUnitStatus / RobotDynamicStatus / RobotRespawnStatus。
        @note 兑换发弹量会同时扣 economy、加 ammo 并回推 GlobalLogisticsStatus；其余常用指令（加血、复活等）也在这里改 sim。
        """
        # 读取指令号。
        cmd = field_u(fields, 1)
        # 读取指令参数。
        param = field_u(fields, 2)
        # 读取当前模拟状态。
        sim = self.sim
        # 简化价格表（仅用于演示闭环，不对应真实比赛经济数值）
        # 兑换 17mm，param 必须是 10 的倍数
        if cmd == 1:
            # 参数必须是 10 的整数倍。
            if param % 10 != 0:
                # 打印输出：[uplink] 兑换17mm被拒：param=%u 不是10的倍数。
                print("[uplink] 兑换17mm被拒：param=%u 不是10的倍数" % param)
                # 非法参数直接忽略。
                return
            price = param // 10 * 20
            # 条件判断：if sim["economy"] < price。
            if sim["economy"] < price:
                # 打印输出：[uplink] 兑换17mm被拒：金币不足。
                print("[uplink] 兑换17mm被拒：金币不足")
                # 非法参数直接忽略。
                return
            # 扣减模拟状态字段 economy（金币）。
            sim["economy"] -= price
            # 累加模拟状态字段 ammo（剩余弹药）。
            sim["ammo"] += param
            # 累加更新 sim["robot_bullets"][0]：param。
            sim["robot_bullets"][0] += param
            # 打印输出：[uplink] 兑换17mm +%u 发，-%u 金币。
            print("[uplink] 兑换17mm +%u 发，-%u 金币" % (param, price))
        # 兑换 42mm
        elif cmd == 2:
            # 计算兑换所需经济。
            price = param * 30
            # 条件判断：if sim["economy"] < price。
            if sim["economy"] < price:
                # 打印输出：[uplink] 兑换42mm被拒：金币不足。
                print("[uplink] 兑换42mm被拒：金币不足")
                # 经济不足则忽略。
                return
            # 扣减模拟状态字段 economy（金币）。
            sim["economy"] -= price
            # 累加模拟状态字段 ammo（剩余弹药）。
            sim["ammo"] += param
            # 打印输出：[uplink] 兑换42mm +%u 发，-%u 金币。
            print("[uplink] 兑换42mm +%u 发，-%u 金币" % (param, price))
        # 确认复活
        elif cmd == 3:
            # 计算并赋值 r：读取模拟状态字段 复活状态。
            r = sim["respawn"]
            # 条件判断：if r["pending"] and r["progress"] >= r["total"]。
            if r["pending"] and r["progress"] >= r["total"]:
                # 计算并赋值 r["pending"]：False。
                r["pending"] = False
                # 计算并赋值 r["progress"]：0。
                r["progress"] = 0
                # 设置模拟状态字段 health（当前血量）。
                sim["health"] = sim["max_health"]
                # 打印输出：[uplink] 确认复活 -> 已复活。
                print("[uplink] 确认复活 -> 已复活")
            # 处理弹量兑换等分支。
            else:
                # 打印输出：[uplink] 确认复活被拒：读条未完成。
                print("[uplink] 确认复活被拒：读条未完成")
        # 兑换立即复活
        elif cmd == 4:
            # 设置模拟状态字段 health（当前血量）。
            sim["health"] = sim["max_health"]
            # 计算并赋值 sim["respawn"]["pending"]：False。
            sim["respawn"]["pending"] = False
            # 计算并赋值 sim["respawn"]["progress"]：0。
            sim["respawn"]["progress"] = 0
            # 设置模拟状态字段 economy（金币）。
            sim["economy"] = max(0, sim["economy"] - 300)
            # 打印输出：[uplink] 立即复活 -300 金币。
            print("[uplink] 立即复活 -300 金币")
        # 远程补弹
        elif cmd == 5:
            # 累加模拟状态字段 ammo（剩余弹药）。
            sim["ammo"] += 100
            # 设置模拟状态字段 economy（金币）。
            sim["economy"] = max(0, sim["economy"] - 100)
            # 打印输出：[uplink] 远程补弹 +100 发 -100 金币。
            print("[uplink] 远程补弹 +100 发 -100 金币")
        # 远程回血
        elif cmd == 6:
            # 设置模拟状态字段 health（当前血量）。
            sim["health"] = sim["max_health"]
            # 设置模拟状态字段 economy（金币）。
            sim["economy"] = max(0, sim["economy"] - 200)
            # 打印输出：[uplink] 远程回血 -200 金币。
            print("[uplink] 远程回血 -200 金币")
        # 其他未知指令号。
        else:
            # 打印输出：[uplink] 未知 CommonCommand cmd_type=%u。
            print("[uplink] 未知 CommonCommand cmd_type=%u" % cmd)
            # 忽略未知指令。
            return
        # 调用方法 self._reply_state。
        self._reply_state("GlobalLogisticsStatus", "RobotDynamicStatus", "GlobalUnitStatus",
                          # 文本续行：RobotRespawnStatus。
                          "RobotRespawnStatus")

    # 处理符文指令上行。
    def _on_rune(self, fields):
        """@brief RuneActivateCommand -> 能量机关进入激活中。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `if field_u(fields, 1) == 1:`
        @note 编码/解析调用链：field_u。
        @note 读取 sim 字段：rune（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：RuneStatusSync。
        """
        # 参数 1 表示激活符文。
        if field_u(fields, 1) == 1:
            # 更新字典字段。
            self.sim["rune"].update({"status": 2, "arms": 0, "avg_rings": 0.0})
            # 调用方法 self._reply_state。
            self._reply_state("RuneStatusSync")
            # 打印输出：[uplink] 能量机关开始激活。
            print("[uplink] 能量机关开始激活")

    # 处理飞镖指令上行。
    def _on_dart(self, fields):
        """@brief DartCommand：切换目标/闸门；确认发射 -> 飞镖命中事件 + 扣血。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `target = field_u(fields, 1, 1)`
        @note 编码/解析调用链：field_u。
        @note 读取 sim 字段：_is_red, base_enemy, dart, robot_health（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：DartSelectTargetStatusSync / GlobalUnitStatus。
        @note 确认发射后产生 Event9 并扣对方基地/机器人血量，再回推 DartSelectTargetStatusSync。
        """
        # 读取目标编号，默认 1。
        target = field_u(fields, 1, 1)
        # 读取开门标志。
        open_flag = field_u(fields, 2)
        # 读取发射标志。
        launch = field_u(fields, 3)
        # 读取当前模拟状态。
        sim = self.sim
        # 计算并赋值 sim["dart"]["target"]：target。
        sim["dart"]["target"] = target
        # 计算并赋值 sim["dart"]["open"]：三元条件取值。
        sim["dart"]["open"] = 2 if open_flag else 0
        # 发射标志为真时处理命中。
        if launch:
            # 计算并赋值 hitter：读取模拟状态字段 _is_red。
            hitter = 1 if sim["_is_red"] else 2
            # 调用方法 self.trigger_event。
            self.trigger_event(9, "%d,%d" % (hitter, target))
            # 目标 4/5 为基地类目标。
            if target in (4, 5):
                # 规则：命中随机移动/末端移动目标 -> 对方全部存活地面机器人扣 20%/50% 上限血
                percent = 0.2 if target == 4 else 0.5
                # 对 4~7 号目标扣减血量。
                for i in range(4, 8):
                    # 计算并赋值 sim["robot_health"][i]：读取模拟状态字段 机器人血量数组。
                    sim["robot_health"][i] = max(1, int(sim["robot_health"][i] * (1 - percent)))
                # 打印输出：[uplink] 飞镖命中目标%u -> 对方地面机器人扣 %u%% 上限血。
                print("[uplink] 飞镖命中目标%u -> 对方地面机器人扣 %u%% 上限血"
                      # 打印命中伤害日志。
                      % (target, int(percent * 100)))
            # 目标 2/3 为前哨类目标。
            if target >= 2:
                # 设置模拟状态字段 base_enemy（敌方基地血量）。
                sim["base_enemy"] = max(0, sim["base_enemy"] - 500)
            # 打印输出：[uplink] 飞镖发射确认 目标=%u。
            print("[uplink] 飞镖发射确认 目标=%u" % target)
        # 未发射时仅记录开关状态。
        else:
            # 打印输出：[uplink] 飞镖目标=%u 闸门=%s。
            print("[uplink] 飞镖目标=%u 闸门=%s" % (target, "开" if open_flag else "关"))
        # 调用方法 self._reply_state。
        self._reply_state("DartSelectTargetStatusSync", "GlobalUnitStatus")

    # 处理前哨控制指令上行。
    def _on_sentry_ctrl(self, fields):
        """@brief SentryCtrlCommand -> 改变哨兵姿态并回 SentryCtrlResult。

        @param fields parse_fields() 得到的 {字段号: 值} 映射；用于 `cmd = field_u(fields, 1)`
        @note 编码/解析调用链：field_u / msg_sentry_ctrl_result。
        @note 读取 sim 字段：ammo, health, max_health, sentry（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：RobotDynamicStatus / SentryCtrlResult / SentryStatusSync。
        @note 改哨兵姿态后必然回一条 SentryCtrlResult 回执，客户端据此关闭等待态。
        """
        # 读取控制指令码。
        cmd = field_u(fields, 1)
        # 计算并赋值 t：读取模拟状态字段 哨兵状态。
        t = self.sim["sentry"]
        # 控制码到姿态的映射表。
        posture_map = {7: 1, 8: 2, 9: 3, 10: 1, 11: 2, 12: 3}
        # 命中映射表则更新姿态。
        if cmd in posture_map:
            # 计算并赋值 t["posture"]：posture_map[cmd]。
            t["posture"] = posture_map[cmd]
        # 计算并赋值 t["powered"]：cmd in (10, 11, 12)。
        t["powered"] = cmd in (10, 11, 12)
        # 补弹
        if cmd in (1, 3):
            # 累加更新 self.sim["ammo"]：50。
            self.sim["ammo"] += 50
        # 回血 / 复活
        elif cmd in (4, 6):
            # 设置模拟状态字段 health（当前血量）。
            self.sim["health"] = self.sim["max_health"]
        # 0 = 成功
        self._queue("SentryCtrlResult", msg_sentry_ctrl_result(cmd, 0))
        # 调用方法 self._reply_state。
        self._reply_state("SentryStatusSync", "RobotDynamicStatus")
        # 打印输出：[uplink] 哨兵指令 %u -> 回执成功 姿态=%u 强化=%s。
        print("[uplink] 哨兵指令 %u -> 回执成功 姿态=%u 强化=%s"
              # 日志格式化参数续行：(cmd, t["posture"], t["powered"]))。
              % (cmd, t["posture"], t["powered"]))

    # ---- 交互动作 ----

    def damage_base(self, amount: int, ally: bool):
        """@brief 基地扣血：用于观察 2027 的 λ 降采样角标与血条比例。

        @param amount 变化量（血量或控制度）；类型注解 int；用于 `self.sim[key] = max(0, self.sim[key] - amount)`
        @param ally True 表示作用于己方，False 表示对方；类型注解 bool；用于 `key = "base_ally" if ally else "base_enemy"`
        @note 读取 sim 字段：base_ally（含义见 _new_sim()）。
        """
        # 计算并赋值 key：三元条件取值。
        key = "base_ally" if ally else "base_enemy"
        # 计算并赋值 status_key：三元条件取值。
        status_key = "base_ally_status" if ally else "base_enemy_status"
        # 扣血并将血量下限钳制为 0。
        self.sim[key] = max(0, self.sim[key] - amount)
        # 基地状态：掉血超过 1000 后置为"护甲展开(2)"，用来验证角标从"盾"变成"护甲"。
        self.sim[status_key] = 0 if 10000 - self.sim[key] < 1000 else 2
        # λ 只用己方基地计算（规则 5.6.1：己方后勤系数），所以这里始终打印己方 λ 供对照。
        lost_ally = 10000 - self.sim["base_ally"]
        # 打印输出：[sim] {'己方' if ally else '对方'}基地 -{amount} -> {self.sim[key]}。
        print(f"[sim] {'己方' if ally else '对方'}基地 -{amount} -> {self.sim[key]}"
              # 文本续行：（己方 λ={1 - lost_ally / 20000:.2f}）。
              f"（己方 λ={1 - lost_ally / 20000:.2f}）")

    # 定义函数 trigger_event。
    def trigger_event(self, event_id: int, param: str = ""):
        """@brief 发一条 Event。

        @param event_id 事件编号（1~16）；类型注解 int；用于 `self.broker.publish("Event", msg_event(event_id, param))`
        @param param 事件附带参数；类型注解 str；用于 `self.broker.publish("Event", msg_event(event_id, param))`
        @note 编码/解析调用链：msg_event。
        """
        # 调用 self.broker.publish 完成操作。
        self.broker.publish("Event", msg_event(event_id, param))
        # 打印输出：[sim] Event {event_id} param={param!r}。
        print(f"[sim] Event {event_id} param={param!r}")

    # 循环切换前哨状态。
    def cycle_outpost_status(self):
        """@brief 轮换前哨阵地控制状态，观察角标从绿到红。

        @note 读取 sim 字段：outpost_b_status, outpost_r_status（含义见 _new_sim()）。
        """
        # 设置模拟状态字段 outpost_r_status（红方前哨状态）。
        self.sim["outpost_r_status"] = self.sim["outpost_r_status"] % 4 + 1
        # 设置模拟状态字段 outpost_b_status（蓝方前哨状态）。
        self.sim["outpost_b_status"] = self.sim["outpost_b_status"] % 4 + 1
        # 打印输出：[sim] 阵地控制状态 R={self.sim['outpost_r_status']} B={self.sim['outpost_b_status']}。
        print(f"[sim] 阵地控制状态 R={self.sim['outpost_r_status']} B={self.sim['outpost_b_status']}")

    # 施加判罚。
    def penalty(self, penalty_type: int, effect_sec: int):
        """@brief 发一条判罚，观察顶部横幅与倒计时。

        @param penalty_type 判罚类型（黄牌 / 红牌 / 超热量）；类型注解 int；用于 `msg_penalty(penalty_type, effect_sec, self.sim["penalty_`
        @param effect_sec 判罚持续秒数；类型注解 int；用于 `msg_penalty(penalty_type, effect_sec, self.sim["penalty_`
        @note 编码/解析调用链：msg_penalty。
        @note 读取 sim 字段：penalty_count（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：PenaltyInfo。
        """
        # 累加更新 self.sim["penalty_count"]：1。
        self.sim["penalty_count"] += 1
        # 调用 self.broker.publish 完成操作。
        self.broker.publish("PenaltyInfo",
                            # 调用函数 msg_penalty。
                            msg_penalty(penalty_type, effect_sec, self.sim["penalty_count"]))
        # 打印输出：[sim] 判罚 type={penalty_type} {effect_sec}s 累计={self.sim['penalty_count']}。
        print(f"[sim] 判罚 type={penalty_type} {effect_sec}s 累计={self.sim['penalty_count']}")

    # 增加控制点。
    def add_cp(self, amount: int):
        """@brief 手动加控制度。

        @param amount 变化量（血量或控制度）；类型注解 int；用于 `self.sim["cp_ally"] += amount`
        @note 读取 sim 字段：cp_ally（含义见 _new_sim()）。
        """
        # 累加更新 self.sim["cp_ally"]：amount。
        self.sim["cp_ally"] += amount
        # 打印输出：[sim] 己方控制度 -> {self.sim['cp_ally']}。
        print(f"[sim] 己方控制度 -> {self.sim['cp_ally']}")

    # ---- 新增的模拟动作（覆盖全量下行与上行闭环）----

    def add_buff(self, buff_type: int = 1):
        """@brief 给本机加一个 Buff，并立即触发一次 Buff 消息。

        @param buff_type Buff 类型，6 表示「可兑换允许发弹量」（补给区）；类型注解 int；用于 `buff = (self.sim["robot_id"], buff_type, 50, 30, 30)`
        @note 编码/解析调用链：msg_buff。
        @note 读取 sim 字段：buffs, robot_id（含义见 _new_sim()）。
        @note 按 u 加攻击 Buff(type=1)，按 g 加补给区 Buff(type=6)；客户端兑换按钮只认 type=6。
        """
        # 计算并赋值 buff：读取模拟状态字段 机器人编号。
        buff = (self.sim["robot_id"], buff_type, 50, 30, 30)
        # 设置模拟状态字段 buffs（增益列表）。
        self.sim["buffs"] = [b for b in self.sim["buffs"] if b[1] != buff_type]
        # 向列表追加元素。
        self.sim["buffs"].append(buff)
        # 调用 self.broker.publish 完成操作。
        self.broker.publish("Buff", msg_buff(buff))
        # 打印输出：[sim] Buff type=%u level=50 持续30s。
        print("[sim] Buff type=%u level=50 持续30s" % buff_type)

    # 切换复活状态。
    def toggle_respawn(self):
        """@brief 切换"战亡待复活"状态，验证复活读条与远程复活指令。

        @note 读取 sim 字段：health, max_health, respawn（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：RobotDynamicStatus / RobotRespawnStatus。
        """
        # 计算并赋值 r：读取模拟状态字段 复活状态。
        r = self.sim["respawn"]
        # 计算并赋值 r["pending"]：not r["pending"]。
        r["pending"] = not r["pending"]
        # 计算并赋值 r["progress"]：0。
        r["progress"] = 0
        # 设置模拟状态字段 health（当前血量）。
        self.sim["health"] = 0 if r["pending"] else self.sim["max_health"]
        # 调用方法 self._reply_state。
        self._reply_state("RobotRespawnStatus", "RobotDynamicStatus")
        # 打印输出：[sim] 待复活=%s。
        print("[sim] 待复活=%s" % r["pending"])

    # 触发机构动作。
    def trigger_mechanism(self, mechanism_id: int = 1):
        """@brief 触发一个全局特殊机制（堡垒占领计时）。

        @param mechanism_id 全局特殊机制编号；类型注解 int；用于 `self.sim["mechanisms"] = [(mid, sec) for mid, sec in sel`
        @note 编码/解析调用链：msg_global_special_mechanism。
        @note 读取 sim 字段：mechanisms（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：GlobalSpecialMechanism。
        """
        # 设置模拟状态字段 mechanisms（特殊机制列表）。
        self.sim["mechanisms"] = [(mid, sec) for mid, sec in self.sim["mechanisms"] if mid != mechanism_id]
        # 向列表追加元素。
        self.sim["mechanisms"].append((mechanism_id, 30))
        # 调用方法 self._queue。
        self._queue("GlobalSpecialMechanism", msg_global_special_mechanism(self.sim))
        # 打印输出：[sim] 全局特殊机制 %u 启动 30s。
        print("[sim] 全局特殊机制 %u 启动 30s" % mechanism_id)

    # 激活符文。
    def activate_rune(self):
        """@brief 触发能量机关激活流程。

        @note 编码/解析调用链：parse_fields / pb_uint。
        """
        # 复用符文指令处理逻辑。
        self._on_rune(parse_fields(pb_uint(1, 1)))

    # 循环切换哨兵姿态。
    def cycle_sentry_posture(self):
        """@brief 轮换哨兵姿态 进攻->防御->移动。

        @note 读取 sim 字段：sentry（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：SentryStatusSync。
        """
        # 计算并赋值 t：读取模拟状态字段 哨兵状态。
        t = self.sim["sentry"]
        # 计算并赋值 t["posture"]：t["posture"] % 3 + 1。
        t["posture"] = t["posture"] % 3 + 1
        # 调用方法 self._reply_state。
        self._reply_state("SentryStatusSync")
        # 打印输出：[sim] 哨兵姿态 -> %u。
        print("[sim] 哨兵姿态 -> %u" % t["posture"])

    # 循环切换飞镖闸门。
    def cycle_dart_gate(self):
        """@brief 轮换飞镖闸门 关闭(0)->已开启(2)。

        @note 读取 sim 字段：dart（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：DartSelectTargetStatusSync。
        """
        # 计算并赋值 d：读取模拟状态字段 飞镖状态。
        d = self.sim["dart"]
        # 计算并赋值 d["open"]：三元条件取值。
        d["open"] = 2 if d["open"] != 2 else 0
        # 调用方法 self._reply_state。
        self._reply_state("DartSelectTargetStatusSync")
        # 打印输出：[sim] 飞镖闸门 -> %u。
        print("[sim] 飞镖闸门 -> %u" % d["open"])

    # 发送一次地图点击指令。
    def send_map_click(self):
        """@brief 主动下发一条地图标记（MapClickInfo）。

        @note 编码/解析调用链：msg_map_click_info。
        @note 读取 sim 字段：last_map_click（含义见 _new_sim()）。
        @note 涉及 MQTT 话题：MapClickInfo。
        """
        # 调用方法 self._queue。
        self._queue("MapClickInfo", msg_map_click_info(self.sim["last_map_click"]))
        # 打印输出：[sim] 地图标记已下发。
        print("[sim] 地图标记已下发")

    # 循环切换事件。
    def cycle_event(self):
        """@brief 轮换 Event 1~16，便于逐个观察事件提示层的文案与配色。

        @note 读取 sim 字段：_event_cursor（含义见 _new_sim()）。
        """
        # 计算并赋值 eid：读取字段（带默认值）。
        eid = self.sim.get("_event_cursor", 0) % 16 + 1
        # 设置模拟状态字段 _event_cursor（_event_cursor）。
        self.sim["_event_cursor"] = eid
        # 计算并赋值 params：{1: "1,101", 2: "11", 3: "10,9.6",。
        params = {1: "1,101", 2: "11", 3: "10,9.6", 4: "2", 5: "2", 6: "3",
                  # 事件参数映射续行：事件号与参数字符串。
                  9: "2,4", 10: "", 11: "", 12: "", 13: "", 14: "", 15: "0", 16: ""}
        # 调用方法 self.trigger_event。
        self.trigger_event(eid, params.get(eid, ""))

    # 打印当前模拟状态摘要。
    def show_status(self):
        """@brief 打印当前模拟裁判系统的关键状态。

        @note 读取 sim 字段：_is_red, ammo, assembly, base_ally, base_enemy, core_state, countdown, cp_ally, cp_enemy, damage_ally（含义见 _new_sim()）。
                等
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 打印输出：--- 模拟裁判系统状态 ---。
        print("--- 模拟裁判系统状态 ---")
        # 打印输出：机器人=%s 阵营=%s 阶段倒计时=%ss。
        print("  机器人=%s 阵营=%s 阶段倒计时=%ss" %
              # 调试快照元组续行：机器人编号与阵营。
              (sim["robot_id"], "红" if sim["_is_red"] else "蓝", sim["countdown"]))
        # 打印输出：己方基地=%s 对方基地=%s 前哨R/B=%s/%s。
        print("  己方基地=%s 对方基地=%s 前哨R/B=%s/%s" %
              # 调试快照元组续行：基地与前哨状态。
              (sim["base_ally"], sim["base_enemy"], sim["outpost_r"], sim["outpost_b"]))
        # 打印输出：金币=%s 弹药=%s 血量=%s 科技等级=%s 模块化42mm=%s。
        print("  金币=%s 弹药=%s 血量=%s 科技等级=%s 模块化42mm=%s" %
              # 调试快照元组续行：经济、弹药与血量。
              (sim["economy"], sim["ammo"], sim["health"], sim["tech_level"], sim["modular_42mm"]))
        # 打印输出：控制度 %s:%s  总伤害 %s:%s。
        print("  控制度 %s:%s  总伤害 %s:%s" %
              # 调试快照元组续行：控制点与伤害统计。
              (sim["cp_ally"], sim["cp_enemy"], sim["damage_ally"], sim["damage_enemy"]))
        # 打印输出：装配中=%s 核心状态=%s 哨兵姿态=%s 飞镖闸门=%s 能量机关=%s。
        print("  装配中=%s 核心状态=%s 哨兵姿态=%s 飞镖闸门=%s 能量机关=%s" %
              # 调试快照元组续行：装配与科技核心状态。
              (sim["assembly"]["active"], sim["core_state"], sim["sentry"]["posture"],
               # 调试快照元组续行：飞镖与符文状态。
               sim["dart"]["open"], sim["rune"]["status"]))
        # 打印输出：上行指令累计=%s 条。
        print("  上行指令累计=%s 条" % len(sim["uplink_log"]))
        # 读取当前客户端快照。
        clients = self.broker.client_snapshot()
        # 有客户端时逐条打印。
        if clients:
            # 遍历客户端列表。
            for client in clients:
                # 计算并赋值 subs：", ".join("%s(QoS%d)" % (item["fil。
                subs = ", ".join("%s(QoS%d)" % (item["filter"], item["qos"])
                                 # 循环遍历：for item in client["subscriptions"]) or "尚未订阅"。
                                 for item in client["subscriptions"]) or "尚未订阅"
                # 打印输出：客户端 %s @%s:%s -> %s。
                print("  客户端 %s @%s:%s -> %s"
                      # 日志格式化参数续行：(client["client_id"] or "<unknown>", client["addre。
                      % (client["client_id"] or "<unknown>", client["address"][0],
                         # 日志参数续行：客户端地址与订阅列表。
                         client["address"][1], subs))

    # 打印上行指令日志。
    def show_uplink_log(self):
        """@brief 打印最近收到的上行指令。

        @note 读取 sim 字段：uplink_log（含义见 _new_sim()）。
        """
        # 计算并赋值 log：读取模拟状态字段 上行指令日志。
        log = self.sim["uplink_log"]
        # 日志为空直接返回。
        if not log:
            # 打印输出：[sim] 尚未收到任何上行指令（启动 RoboGo 并点按钮，或按数字键 1~9 模拟）。
            print("[sim] 尚未收到任何上行指令（启动 RoboGo 并点按钮，或按数字键 1~9 模拟）")
            # 没有上行记录则返回。
            return
        # 打印输出：--- 最近上行指令（最多 50 条）---。
        print("--- 最近上行指令（最多 50 条）---")
        # 打印最近 15 条上行记录。
        for ts, topic, size in log[-15:]:
            # 打印输出：%s  %-36s %d bytes。
            print("  %s  %-36s %d bytes" % (ts, topic, size))

    # 模拟一条上行指令。
    def simulate_uplink(self, index: int):
        """@brief 手动模拟一条上行指令：没有客户端时也能验证裁判系统的响应闭环。

        @param index 1~9 的指令序号，对应 _keyboard_loop 里的手动模拟键；类型注解 int；用于 `item = samples.get(index)`
        @note 编码/解析调用链：_concat / pb_bytes / pb_float / pb_uint。
        @note 涉及 MQTT 话题：AssemblyCommand / CommonCommand / MapClickCmd / RobotPerformanceSelectionCommand / RuneActivateCommand / SentryCtrlCommand。
        @note 1~9 键无需启动客户端即可验证上行指令闭环，调试协议时优先用它。
        """
        # 读取当前模拟状态。
        sim = self.sim
        # 预置的上行示例表。
        samples = {
            # 编码 protobuf 字段号 1（pb_uint）：0), pb_uint(6, 0。
            1: ("KeyboardMouseControl", _concat(pb_uint(1, 0), pb_uint(6, 0))),
            # 编码 protobuf 字段号 1（pb_bytes）：b"MOCK-UPLINK"。
            2: ("CustomControl", _concat(pb_bytes(1, b"MOCK-UPLINK"))),
            # 编码 protobuf 字段号 1（pb_uint）：2), pb_bytes(2, bytes([1, 3, 4。
            3: ("MapClickCmd", _concat(pb_uint(1, 2), pb_bytes(2, bytes([1, 3, 4, 7, 0, 0, 0])),
                                      # 继续拼接示例 payload 字段。
                                      pb_uint(3, 1), pb_uint(6, 1),
                                      # 继续拼接示例 payload 字段。
                                      pb_float(7, 12.5), pb_float(8, 8.0))),
            # 编码 protobuf 字段号 1（pb_uint）：0), pb_uint(2, 2。
            4: ("AssemblyCommand", _concat(pb_uint(1, 0), pb_uint(2, 2))),
            # 编码 protobuf 字段号 1（pb_uint）：2), pb_uint(2, 2), pb_uint(3, 。
            5: ("RobotPerformanceSelectionCommand", _concat(pb_uint(1, 2), pb_uint(2, 2), pb_uint(3, 1))),
            # 编码 protobuf 字段号 1（pb_uint）：1), pb_uint(2, 50。
            6: ("CommonCommand", _concat(pb_uint(1, 1), pb_uint(2, 50))),
            # 编码 protobuf 字段号 1（pb_uint）：1。
            7: ("RuneActivateCommand", _concat(pb_uint(1, 1))),
            # 编码 protobuf 字段号 1（pb_uint）：4), pb_uint(2, 1), pb_uint(3, 。
            8: ("DartCommand", _concat(pb_uint(1, 4), pb_uint(2, 1), pb_uint(3, 1))),
            # 编码 protobuf 字段号 1（pb_uint）：7。
            9: ("SentryCtrlCommand", _concat(pb_uint(1, 7))),
        # 示例表结束。
        }
        # 按序号取示例。
        item = samples.get(index)
        # 序号无效则返回。
        if item is None:
            # 越界返回。
            return
        # 解包 topic 与 payload。
        topic, payload = item
        # 打印输出：[sim] 模拟上行 %d -> %s。
        print("[sim] 模拟上行 %d -> %s" % (index, topic))
        # 复用正常上行处理链。
        self.handle_uplink(topic, payload)

    # 停止场景循环。
    def stop(self):
        """@brief 停止场景循环。

        @note 实现要点：`self._stop.set()`。
        """
        # 置停止事件。
        self._stop.set()


# 交互按键循环。
def _keyboard_loop(scenario: Scenario):
    """@brief 读标准输入，把按键映射成模拟动作。

    @param scenario Scenario 实例，键盘线程通过它改比赛状态；类型注解 Scenario；用于 `scenario.damage_base(1000, ally=True)`
    @note 在运行本工具的终端里读 stdin，与 MQTT/主循环分属不同线程，故所有状态改动都走 _queue / sim。
    """
    # 打印帮助说明。
    print(__doc__)
    # 逐行读取标准输入。
    for line in sys.stdin:
        # 取首字符并转小写。
        key = line.strip()[:1].lower()
        # 条件判断：if key == "b"。
        if key == "b":
            # 对己方基地造成伤害。
            scenario.damage_base(1000, ally=True)
        # 条件判断：elif key == "n"。
        elif key == "n":
            # 对敌方基地造成伤害。
            scenario.damage_base(1000, ally=False)
        # 条件判断：elif key == "d"。
        elif key == "d":
            # 调用函数 scenario.trigger_event。
            scenario.trigger_event(9, "2,4")
        # 条件判断：elif key == "k"。
        elif key == "k":
            # 调用函数 scenario.trigger_event。
            scenario.trigger_event(1, "1,101")
        # 条件判断：elif key == "a"。
        elif key == "a":
            # 调用函数 scenario.trigger_event。
            scenario.trigger_event(15, "0")
        # 条件判断：elif key == "s"。
        elif key == "s":
            # 循环切换前哨状态。
            scenario.cycle_outpost_status()
        # 条件判断：elif key == "p"。
        elif key == "p":
            # 施加黄牌判罚。
            scenario.penalty(1, 30)
        # 条件判断：elif key == "r"。
        elif key == "r":
            # 施加红牌判罚。
            scenario.penalty(3, 60)
        # 条件判断：elif key == "o"。
        elif key == "o":
            # 施加超热量判罚。
            scenario.penalty(5, 15)
        # 条件判断：elif key == "c"。
        elif key == "c":
            # 增加控制点。
            scenario.add_cp(300)
        # 条件判断：elif key == "e"。
        elif key == "e":
            # 切换事件。
            scenario.cycle_event()
        # 条件判断：elif key == "u"。
        elif key == "u":
            # 添加一个 Buff。
            scenario.add_buff()
        # 条件判断：elif key == "g"。
        elif key == "g":
            # 补给区 Buff(type=6)：客户端"兑换允许发弹量"按钮要求本车处于该 Buff 内，不加这条按钮永远是灰的。
            scenario.add_buff(6)
        # 条件判断：elif key == "j"。
        elif key == "j":
            # 切换复活状态。
            scenario.toggle_respawn()
        # 条件判断：elif key == "v"。
        elif key == "v":
            # 触发机构动作。
            scenario.trigger_mechanism()
        # 条件判断：elif key == "w"。
        elif key == "w":
            # 激活符文。
            scenario.activate_rune()
        # 条件判断：elif key == "x"。
        elif key == "x":
            # 切换哨兵姿态。
            scenario.cycle_sentry_posture()
        # 条件判断：elif key == "z"。
        elif key == "z":
            # 切换飞镖闸门。
            scenario.cycle_dart_gate()
        # 条件判断：elif key == "m"。
        elif key == "m":
            # 发送地图点击。
            scenario.send_map_click()
        # 条件判断：elif key == "h"。
        elif key == "h":
            # 打印当前状态摘要。
            scenario.show_status()
        # 条件判断：elif key == "l"。
        elif key == "l":
            # 打印最近上行指令日志。
            scenario.show_uplink_log()
        # 条件判断：elif key.isdigit() and key != "0"。
        elif key.isdigit() and key != "0":
            # 模拟发送序号对应的上行指令。
            scenario.simulate_uplink(int(key))
        # 条件判断：elif key == "q"。
        elif key == "q":
            # 主动停止模拟循环。
            scenario.stop()
            # 退出交互循环。
            return


# ---------------------------------------------------------------------------
# 五、自检：起 broker + 内置客户端，确认握手与推送都正常
# ---------------------------------------------------------------------------


def _selftest(host: str, port: int) -> int:
    """@brief 不依赖 RoboGo，验证 broker 能完成 CONNECT/SUBSCRIBE 并成功推送 PUBLISH。

    @param host broker 监听地址；类型注解 str；用于 `broker = MiniBroker(host, port)`
    @param port broker 监听端口；类型注解 int；用于 `broker = MiniBroker(host, port)`
    @return int
    @note 编码/解析调用链：_concat / _encode_remaining_length / _read_exact / _read_remaining_length / msg_buff / msg_custom_byte_block / msg_dart_select_target_status_sync / msg_event / msg_game_status。
    @note 读取 sim 字段：ammo, economy, modular_42mm, pending_messages（含义见 _new_sim()）。
    @note 涉及 MQTT 话题：AssemblyCommand / CommonCommand / CustomByteBlock / DartSelectTargetStatusSync / GlobalLogisticsStatus / GlobalSpecialMechanism / GlobalUnitStatus / MapClickInfo。
    @note --selftest 依次验证 MQTT 握手、订阅、全量下行编码与九类上行指令闭环，改协议字段后必须跑一次。
    """
    # 创建自检用 broker。
    broker = MiniBroker(host, port)
    # 启动监听线程。
    broker.start()
    # 等待监听就绪。
    if not broker.wait_ready():
        # 打印输出：[selftest] broker 监听失败。
        print("[selftest] broker 监听失败")
        # 监听失败返回 1。
        return 1
    # 若端口为 0 则取实际端口。
    port = broker.port

    # 收集收到的 PUBLISH 主题与负载长度。
    received = []
    # 连接 broker 并验证完整协议栈。
    try:
        # 建立 TCP 连接。
        client = socket.create_connection((host, port), timeout=3)
        # CONNECT：client_id = "selftest"
        cid = b"selftest"
        # 协议名/级别/标志/keepalive
        variable_header = b"\x00\x04MQTT\x04\x02\x00\x3c"
        # 打包二进制结构：payload = struct.pack(">H", len(cid)) + 。
        payload = struct.pack(">H", len(cid)) + cid
        # 拼接 CONNECT 可变头与负载。
        body = variable_header + payload
        # 调用 client.sendall 完成操作。
        client.sendall(b"\x10" + _encode_remaining_length(len(body)) + body)
        # 读取 4 字节 CONNACK。
        connack = _read_exact(client, 4)
        # 条件判断：if connack != b"\x20\x02\x00\x00"。
        if connack != b"\x20\x02\x00\x00":
            # 打印输出：[selftest] CONNACK 异常:。
            print("[selftest] CONNACK 异常:", connack.hex())
            # CONNACK 不符合预期返回 1。
            return 1
        # SUBSCRIBE：GameStatus + GlobalUnitStatus
        topics = [b"GameStatus", b"GlobalUnitStatus"]
        # 打包二进制结构：sub_body = b"\x00\x01" + b"".join(struct。
        sub_body = b"\x00\x01" + b"".join(struct.pack(">H", len(t)) + t + b"\x00" for t in topics)
        # 调用 client.sendall 完成操作。
        client.sendall(b"\x82" + _encode_remaining_length(len(sub_body)) + sub_body)
        # 固定头首字节应为 0x90
        suback_header = _read_exact(client, 1)[0]
        # 后续长度
        suback_length = _read_remaining_length(client)
        # 包标识 + 各主题授予的 QoS
        suback_body = _read_exact(client, suback_length)
        # 首字节必须是 SUBACK 类型。
        if suback_header != 0x90:
            # 打印输出：[selftest] SUBACK 异常:。
            print("[selftest] SUBACK 异常:", hex(suback_header))
            # 非 SUBACK 返回 1。
            return 1
        # 推送两条消息，确认能收到并解析主题
        sim = _new_sim(3)
        # 调用 broker.publish 完成操作。
        broker.publish("GameStatus", msg_game_status(4, 300, 120, 1, 0))
        # 调用 broker.publish 完成操作。
        broker.publish("GlobalUnitStatus", msg_global_unit_status(sim))
        # 设置读取超时。
        client.settimeout(3)
        # 读取 broker 推送的两条消息。
        for _ in range(2):
            # 读取首字节。
            header = _read_exact(client, 1)[0]
            # 读取剩余长度。
            length = _read_remaining_length(client)
            # 读取完整报文体。
            body = _read_exact(client, length)
            # 解析网络字节序 uint16。
            topic_len = struct.unpack(">H", body[:2])[0]
            # 解析 topic 字符串。
            topic = body[2:2 + topic_len].decode()
            # 记录 topic 与负载长度。
            received.append((topic, len(body) - 2 - topic_len))
        # 打印输出：[selftest] 收到:。
        print("[selftest] 收到:", received)
        # 计算并赋值 ok：[name for name, _ in received] == 。
        ok = [name for name, _ in received] == ["GameStatus", "GlobalUnitStatus"]
        # 主题顺序不符则失败。
        if not ok:
            # 打印输出：[selftest] 主题不符。
            print("[selftest] 主题不符")
            # 返回 1 表示失败。
            return 1

        # ---- 全量下行消息编码自检：23 条都要能构造、且能被手写解码器读回 ----
        sim2 = _new_sim(3)
        # 计算并赋值 click：sim2["last_map_click"]。
        click = sim2["last_map_click"]
        # 全量下行消息样本列表。
        samples = [
            # 构造下行消息：GameStatus。
            ("GameStatus", msg_game_status(4, 300, 120, 1, 0)),
            # 构造下行消息：GlobalUnitStatus。
            ("GlobalUnitStatus", msg_global_unit_status(sim2)),
            # 构造下行消息：GlobalLogisticsStatus。
            ("GlobalLogisticsStatus", msg_global_logistics(sim2)),
            # 构造下行消息：GlobalSpecialMechanism。
            ("GlobalSpecialMechanism", msg_global_special_mechanism(sim2)),
            # 构造下行消息：Event（事件 9，参数 "2,4"）。
            ("Event", msg_event(9, "2,4")),
            # 构造下行消息：RobotInjuryStat。
            ("RobotInjuryStat", msg_robot_injury_stat(sim2)),
            # 构造下行消息：RobotRespawnStatus。
            ("RobotRespawnStatus", msg_robot_respawn_status(sim2)),
            # 构造下行消息：RobotStaticStatus。
            ("RobotStaticStatus", msg_robot_static(sim2)),
            # 构造下行消息：RobotDynamicStatus。
            ("RobotDynamicStatus", msg_robot_dynamic(sim2)),
            # 构造下行消息：RobotModuleStatus。
            ("RobotModuleStatus", msg_robot_module(sim2)),
            # 构造下行消息：RobotPosition。
            ("RobotPosition", msg_robot_position(sim2)),
            # 构造下行消息：Buff。
            ("Buff", msg_buff((3, 1, 50, 30, 30))),
            # 构造下行消息：PenaltyInfo。
            ("PenaltyInfo", msg_penalty(1, 30, 1)),
            # 构造下行消息：RobotPathPlanInfo。
            ("RobotPathPlanInfo", msg_robot_path_plan_info(sim2)),
            # 构造下行消息：MapClickInfo。
            ("MapClickInfo", msg_map_click_info(click)),
            # 构造下行消息：RadarInfoToClient。
            ("RadarInfoToClient", msg_radar_info_to_client(sim2)),
            # 构造下行消息：CustomByteBlock。
            ("CustomByteBlock", msg_custom_byte_block(sim2)),
            # 构造下行消息：TechCoreMotionStateSync。
            ("TechCoreMotionStateSync", msg_tech_core(sim2)),
            # 构造下行消息：RobotPerformanceSelectionSync。
            ("RobotPerformanceSelectionSync", msg_robot_performance_selection_sync(sim2)),
            # 构造下行消息：RuneStatusSync。
            ("RuneStatusSync", msg_rune_status_sync(sim2)),
            # 构造下行消息：SentryStatusSync。
            ("SentryStatusSync", msg_sentry_status_sync(sim2)),
            # 构造下行消息：DartSelectTargetStatusSync。
            ("DartSelectTargetStatusSync", msg_dart_select_target_status_sync(sim2)),
            # 构造下行消息：SentryCtrlResult。
            ("SentryCtrlResult", msg_sentry_ctrl_result(7, 0)),
        # 样本列表结束。
        ]
        # 逐条验证编码结果可被解码。
        for topic, data in samples:
            # 编码结果不得为空。
            if not data:
                # 打印输出：[selftest] %s 编码为空。
                print("[selftest] %s 编码为空" % topic)
                # 空编码返回 1。
                return 1
            # 尝试解码。
            try:
                # 解码结果不得为空字段表。
                if not parse_fields(data):
                    # 打印输出：[selftest] %s 解码无字段。
                    print("[selftest] %s 解码无字段" % topic)
                    # 解码无字段返回 1。
                    return 1
            # 捕获解码异常。
            except ValueError as exc:
                # 打印输出：[selftest] %s 解码失败: %s。
                print("[selftest] %s 解码失败: %s" % (topic, exc))
                # 解码失败返回 1。
                return 1
        # 打印输出：[selftest] 全量下行消息 %d/%d 条编码+解码通过。
        print("[selftest] 全量下行消息 %d/%d 条编码+解码通过" % (len(samples), 23))

        # ---- 上行指令闭环自检 ----
        scenario = Scenario(broker, 3, send_custom_byte=False)
        # 绑定上行处理回调。
        broker.on_uplink = scenario.handle_uplink
        # 计算并赋值 gold_before：读取模拟状态字段 金币。
        gold_before = scenario.sim["economy"]
        # 编码 protobuf 字段号 1（pb_uint）：1), pb_uint(2, 50。
        scenario.handle_uplink("CommonCommand", _concat(pb_uint(1, 1), pb_uint(2, 50)))
        # 条件判断：if scenario.sim["economy"] >= gold_before or scenario.sim["ammo"] 。
        if scenario.sim["economy"] >= gold_before or scenario.sim["ammo"] <= 100:
            # 打印输出：[selftest] CommonCommand 闭环失败（金币/弹药未变化）。
            print("[selftest] CommonCommand 闭环失败（金币/弹药未变化）")
            # 经济未变化或弹药未增加则失败。
            return 1
        # 编码 protobuf 字段号 1（pb_uint）：1), pb_uint(2, 2。
        scenario.handle_uplink("AssemblyCommand", _concat(pb_uint(1, 1), pb_uint(2, 2)))
        # 条件判断：if scenario.sim["modular_42mm"] != 1。
        if scenario.sim["modular_42mm"] != 1:
            # 打印输出：[selftest] AssemblyCommand 闭环失败（未授予模块化42mm权限）。
            print("[selftest] AssemblyCommand 闭环失败（未授予模块化42mm权限）")
            # 未授予权限则失败。
            return 1
        # 编码 protobuf 字段号 1（pb_uint）：7。
        scenario.handle_uplink("SentryCtrlCommand", _concat(pb_uint(1, 7)))
        # 条件判断：if not any(t == "SentryCtrlResult" for t, _ in scenario.sim["pendi。
        if not any(t == "SentryCtrlResult" for t, _ in scenario.sim["pending_messages"]):
            # 打印输出：[selftest] SentryCtrlCommand 未产生回执。
            print("[selftest] SentryCtrlCommand 未产生回执")
            # 未产生回执则失败。
            return 1
        # 打印输出：[selftest] 上行指令闭环通过（兑换/装配/哨兵回执）。
        print("[selftest] 上行指令闭环通过（兑换/装配/哨兵回执）")

        # 打印输出：[selftest] 全部通过。
        print("[selftest] 全部通过")
        # 全部自检通过返回 0。
        return 0
    # 自检结束确保停止 broker。
    finally:
        # 停止监听线程与连接。
        broker.stop()


# 程序入口：解析参数并启动 broker/场景/回放。
def main() -> int:
    """@brief 解析命令行参数，启动 broker 与场景，按需进入自检或交互模拟循环。

    @return int
    @note 解析 --robot-id / --port / --no-custom-byte / --selftest，随后起 broker 与 Scenario。
    """
    # 日志重定向到文件时也逐行刷新，方便实时观察上行指令与模拟动作。
    try:
        # 开启逐行刷新。
        sys.stdout.reconfigure(line_buffering=True)
    # 捕获不支持 reconfigure 的环境。
    except AttributeError:
        # 忽略不支持情形。
        pass
    # 计算并赋值 parser：argparse.ArgumentParser(descriptio。
    parser = argparse.ArgumentParser(description="RoboGo 2027 本地假数据源（内置最小 MQTT broker）")
    # 命令行参数：--host。
    parser.add_argument("--host", default="127.0.0.1", help="监听地址，默认 127.0.0.1")
    # 命令行参数：--port。
    parser.add_argument("--port", type=int, default=3333, help="监听端口，默认 3333（客户端请填 127.0.0.1:3333，或用 build/linux-release/RoboGo --dev 启动）")
    # 命令行参数：--robot-id。
    parser.add_argument("--robot-id", type=int, default=3, help="伪装的机器人编号，<100 红方、>=100 蓝方，默认 3")
    # 命令行参数：--selftest。
    parser.add_argument("--selftest", action="store_true", help="只做 broker 自检，不进入模拟循环")
    # 命令行参数：--no-custom-byte。
    parser.add_argument("--no-custom-byte", action="store_true",
                        # 计算并赋值 help："关闭 50Hz 的 CustomByteBlock（调试视频解码时。
                        help="关闭 50Hz 的 CustomByteBlock（调试视频解码时可减少干扰）")
    # 命令行参数：--scenario。
    parser.add_argument("--scenario", metavar="FILE",
                        # 计算并赋值 help："加载 JSON 场景 {\"steps\":[{\"at\":秒,。
                        help="加载 JSON 场景 {\"steps\":[{\"at\":秒,\"topic\":消息名,\"data\":{字段名:值}}]}；"
                             # 文本续行：字段名和编号以 proto/messages.proto 为准，加载时完整校验。
                             "字段名和编号以 proto/messages.proto 为准，加载时完整校验")
    # 命令行参数：--repeat。
    parser.add_argument("--repeat", type=int, default=1, metavar="N",
                        # 计算并赋值 help："场景重复次数，默认 1；0 表示无限循环（仅在 --scenari。
                        help="场景重复次数，默认 1；0 表示无限循环（仅在 --scenario 时有效）")
    # 命令行参数：--speed。
    parser.add_argument("--speed", type=float, default=1.0, metavar="X",
                        # 计算并赋值 help："场景播放倍速，默认 1.0；实际等待时间为 at/X（仅在 --s。
                        help="场景播放倍速，默认 1.0；实际等待时间为 at/X（仅在 --scenario 时有效）")
    # 命令行参数：--replay。
    parser.add_argument("--replay", metavar="FILE",
                        # 计算并赋值 help："回放 network_capture.bin 中的 MQTT 下行。
                        help="回放 network_capture.bin 中的 MQTT 下行（不启动模拟数据，不处理上行）")
    # 命令行参数：--replay-speed。
    parser.add_argument("--replay-speed", type=float, default=1.0, metavar="X",
                        # 计算并赋值 help："抓包回放倍速，默认 1.0；2 表示两倍速")。
                        help="抓包回放倍速，默认 1.0；2 表示两倍速")
    # 命令行参数：--replay-repeat。
    parser.add_argument("--replay-repeat", type=int, default=1, metavar="N",
                        # 计算并赋值 help："抓包回放重复次数，默认 1；0 表示无限循环")。
                        help="抓包回放重复次数，默认 1；0 表示无限循环")
    # 解析命令行参数。
    args = parser.parse_args()

    # 场景脚本对象初值。
    script = None
    # 加载并校验 --scenario。
    if args.scenario:
        # 尝试加载场景文件。
        try:
            # 解析并校验场景脚本。
            script = load_scenario(args.scenario, repeat=args.repeat, speed=args.speed)
        # 校验失败打印错误并退出。
        except ScenarioValidationError as exc:
            # 打印输出：[scenario] 非法场景：%s。
            print("[scenario] 非法场景：%s" % exc, file=sys.stderr)
            # 返回码 2 表示参数/场景非法。
            return 2
        # 打印输出：[scenario] 已加载 %s：%d 步，repeat=%d%s，speed=%g，时长 %.3fs。
        print("[scenario] 已加载 %s：%d 步，repeat=%d%s，speed=%g，时长 %.3fs"
              # 打印场景加载成功摘要。
              % (args.scenario, len(script.steps), script.repeat,
                 # 文本续行：（无限）。
                 "（无限）" if script.repeat == 0 else "", script.speed, script.duration))
    # 仅传 repeat/speed 而无场景时报错。
    elif (args.repeat != 1 or args.speed != 1.0) and not args.scenario:
        # 调用函数 parser.error。
        parser.error("--repeat/--speed 需要与 --scenario 一起使用")
    # 场景与抓包回放互斥。
    if args.scenario and args.replay:
        # 调用函数 parser.error。
        parser.error("--scenario 与 --replay 不能同时使用")

    # --selftest 模式单独执行自检。
    if args.selftest:
        # 返回自检结果。
        return _selftest(args.host, args.port)

    # 创建 broker 实例。
    broker = MiniBroker(args.host, args.port)
    # 回放模式：读取抓包文件。
    if args.replay:
        # 尝试读取并解析抓包。
        try:
            # 解析并筛选 MQTT 下行记录。
            records, flags, skipped = read_capture_mqtt(args.replay)
        # 抓包非法时打印错误。
        except ScenarioValidationError as exc:
            # 打印输出：[replay] 无法回放：%s。
            print("[replay] 无法回放：%s" % exc, file=sys.stderr)
            # 返回码 2 表示输入非法。
            return 2
        # 没有可回放记录则报错。
        if not records:
            # 打印输出：[replay] 抓包里没有可回放的 MQTT 下行记录。
            print("[replay] 抓包里没有可回放的 MQTT 下行记录", file=sys.stderr)
            # 返回 2 表示无可回放数据。
            return 2
        # 构造抓包回放器。
        replay = CaptureReplay(broker, records, speed=args.replay_speed,
                               # 传入抓包记录与倍率/重复次数。
                               repeat=args.replay_repeat)
        # 打印输出：[replay] 已加载 %s：MQTT 下行 %d 条，时长 %.3fs，speed=%g，repeat=%d%s，。
        print("[replay] 已加载 %s：MQTT 下行 %d 条，时长 %.3fs，speed=%g，repeat=%d%s，"
              # 文本条目：flags=%d，跳过损坏 %d 条（UDP 图传分片不回放）。
              "flags=%d，跳过损坏 %d 条（UDP 图传分片不回放）"
              # 打印回放摘要。
              % (args.replay, len(records), replay.duration, replay.speed, replay.repeat,
                 # 文本续行：（无限）。
                 "（无限）" if replay.repeat == 0 else "", flags, skipped))
    # 非回放模式。
    else:
        # 不使用回放器。
        replay = None

    # 场景对象初值。
    scenario = None
    # 非回放模式时创建模拟场景。
    if replay is None:
        # 创建场景对象。
        scenario = Scenario(broker, args.robot_id, send_custom_byte=not args.no_custom_byte)
        # 裁判系统响应上行指令的闭环入口
        broker.on_uplink = scenario.handle_uplink
    # 启动 broker 监听线程。
    broker.start()
    # 等待监听就绪。
    if not broker.wait_ready():
        # 监听失败返回 1。
        return 1
    # 有场景脚本时启动独立播放线程。
    player = ScenarioPlayer(broker, script).start() if script is not None else None
    # 回放模式等待客户端连接。
    if replay is not None:
        # 回放是一次性的：先等客户端连上再发，否则整套数据会发在空气里。
        # 最多等 10s，超时仍开始（便于无客户端的离线验证）。
        waited = 0.0
        # 轮询等待客户端接入最多 10 秒。
        while not broker.client_snapshot() and waited < 10.0:
            # 每 0.1 秒检查一次。
            time.sleep(0.1)
            # 累计等待时间。
            waited += 0.1
        # 已有客户端连接。
        if broker.client_snapshot():
            # 打印输出：[replay] 客户端已连接，开始按抓包时间线回放。
            print("[replay] 客户端已连接，开始按抓包时间线回放")
        # 超时仍未连接。
        else:
            # 打印输出：[replay] 10s 内无客户端连接，仍开始回放（本次可能没有接收者）。
            print("[replay] 10s 内无客户端连接，仍开始回放（本次可能没有接收者）")
        # 开始回放线程。
        replay.start()
    # 模拟模式。
    else:
        # 启动场景周期发布线程。
        threading.Thread(target=scenario.run, daemon=True).start()
    # 主线程进入控制循环。
    try:
        # 回放模式使用回放控制循环。
        if replay is not None:
            # 进入回放控制循环。
            _replay_control_loop(replay)
        # 模拟模式使用交互按键循环。
        else:
            # 进入交互按键循环。
            _keyboard_loop(scenario)
    # 捕获 Ctrl-C 退出。
    except KeyboardInterrupt:
        # 忽略中断正常收尾。
        pass
    # 无论何种退出路径都停止子组件。
    finally:
        # 停止场景脚本播放器。
        if player is not None:
            # 停止播放器。
            player.stop()
        # 停止回放器。
        if replay is not None:
            # 停止回放线程。
            replay.stop()
        # 停止模拟场景。
        if scenario is not None:
            # 停止场景循环。
            scenario.stop()
        # 停止 broker。
        broker.stop()
    # 正常退出返回 0。
    return 0


# 条件判断：if __name__ == "__main__"。
if __name__ == "__main__":
    # 调用入口并以返回码退出。
    sys.exit(main())


