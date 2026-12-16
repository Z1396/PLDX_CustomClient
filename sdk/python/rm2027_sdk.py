#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""RM2027 通信 SDK 的 Python ctypes 封装。

范围说明
    消息部分覆盖 MQTT 收发、编码/解码与 C ABI；视频部分提供独立的
    VideoReceiver（UDP -> 分片重组 -> FFmpeg 解码 -> RGBA），read_frame()
    需要 numpy。视频接收器与 MQTT 客户端互不依赖。

依赖
    Python 3.8+ 标准库；需要先构建出共享库 librm2027_c.so（Linux）：
        cmake --build --preset linux-release -j8
    默认搜索 build/linux-release/librm2027_c.so；也可用环境变量
    RM2027_C_LIB 指定完整路径。read_frame() 额外需要 numpy。

用法
    from rm2027_sdk import Client, VideoReceiver
    client = Client("127.0.0.1", 3333, client_id="py-client")
    client.on_message(lambda topic, data: print(topic, data))
    client.start()
    client.send("DartCommand", {"target_id": 1, "open": True, "launch_confirm": True})

    video = VideoReceiver(port=3334, codec="hevc")
    video.start()
    frame = video.read_frame(timeout=2.0)  # numpy uint8 (H, W, 4)，RGBA
    video.close()

    send(topic, dict) 只支持 9 条上行消息；bytes 字段使用十六进制字符串
    （例如 CustomControl: {"data": "01020304"}）。字段名与 proto/messages.proto 一致。
"""

# 导入本模块所需依赖；保持原有导入顺序。
from __future__ import annotations

# 导入本模块所需依赖；保持原有导入顺序。
import ctypes
# 导入本模块所需依赖；保持原有导入顺序。
import json
# 导入本模块所需依赖；保持原有导入顺序。
import os
# 导入本模块所需依赖；保持原有导入顺序。
import sys
# 导入本模块所需依赖；保持原有导入顺序。
import threading
# 导入本模块所需依赖；保持原有导入顺序。
import time
# 导入本模块所需依赖；保持原有导入顺序。
from pathlib import Path
# 导入本模块所需依赖；保持原有导入顺序。
from typing import Callable, Dict, List, Optional, Union

# 赋值 __all__；右侧值在本行计算。
__all__ = ["Client", "VideoReceiver", "load_library", "RM2027Error"]


# SDK 调用失败时抛出的异常类型。
class RM2027Error(RuntimeError):
    """SDK 调用失败（C ABI 非 0 返回码）。"""


# 返回当前支持的共享库文件名列表。
def _library_names() -> List[str]:
    """返回当前支持的共享库文件名列表；本模块仅提供 Linux 名称。"""
    # 返回固定库名，调用方再拼接到候选目录。
    return ["librm2027_c.so"]


# 生成候选共享库路径列表（环境变量、构建目录、当前目录）。
def _candidate_paths() -> List[Path]:
    """按环境变量、常见构建目录和当前工作目录生成候选库路径。"""
    # 按顺序保存候选路径；此处只生成路径，不检查文件是否存在。
    candidates: List[Path] = []
    # 读取用户指定的库路径；未设置时得到 None。
    env = os.environ.get("RM2027_C_LIB")
    # 环境变量已设置：优先加入用户指定路径。
    if env:
        # 向列表追加一个元素。
        candidates.append(Path(env))

    # sdk/python -> 仓库根目录
    root = Path(__file__).resolve().parents[2]
    # 列出常见 SDK 构建目录。
    build_dirs = [
        # 候选库目录：release 构建目录。
        root / "build" / "linux-release",
        # 候选库目录：release 构建 SDK 子目录。
        root / "build" / "linux-release" / "sdk",
        # 候选库目录：debug 构建目录。
        root / "build" / "linux-debug",
        # 候选库目录：debug 构建 SDK 子目录。
        root / "build" / "linux-debug" / "sdk",
        # 候选库目录：旧版 debug 构建目录。
        root / "build" / "debug",
        # 候选库目录：旧版 debug 构建 SDK 子目录。
        root / "build" / "debug" / "sdk",
    # 构建目录候选列表结束。
    ]
    # 循环遍历 build_dirs，当前项为 directory。
    for directory in build_dirs:
        # 循环遍历 _library_names()，当前项为 name。
        for name in _library_names():
            # 向列表追加一个元素。
            candidates.append(directory / name)
    # 也接受当前工作目录下的库（便于手工构建后直接运行）。
    for name in _library_names():
        # 向列表追加一个元素。
        candidates.append(Path.cwd() / name)
    # 返回 candidates。
    return candidates


# 声明并初始化 _LIBRARY，类型注解不影响运行时。
_LIBRARY: Optional[ctypes.CDLL] = None
# 赋值 _LIBRARY_LOCK；右侧值在本行计算。
_LIBRARY_LOCK = threading.Lock()


# 加载共享库并配置 ctypes 函数签名。
def load_library(path: Optional[Union[str, Path]] = None) -> ctypes.CDLL:
    """加载共享库并配置 ctypes 签名。

    :param path: 可选库路径；为 None 时搜索候选路径并缓存到模块级 ``_LIBRARY``。
    :return: 已设置 argtypes/restype 的 ``ctypes.CDLL``。
    :raises RM2027Error: 所有候选均不存在、加载失败或路径无效。
    :note: 显式传入 path 时不覆盖默认缓存；加载与配置由锁串行化。
    """
    # 声明将写入模块级共享库缓存。
    global _LIBRARY
    # 串行化首次加载，避免多个线程重复 CDLL 加载和修改函数原型。
    with _LIBRARY_LOCK:
        # 默认路径且已有缓存时直接复用；显式 path 仍允许加载指定版本。
        if _LIBRARY is not None and path is None:
            # 返回 _LIBRARY。
            return _LIBRARY

        # 显式路径只尝试一项，否则生成全部候选位置。
        candidates = [Path(path)] if path else _candidate_paths()
        # 收集实际存在但加载失败的 OSError，最终随异常一起报告。
        errors = []
        # 按优先级逐个尝试候选库。
        for candidate in candidates:
            # 不存在的路径直接跳过，不把大量“文件不存在”当作加载错误。
            if not candidate.exists():
                # 跳过本轮剩余语句，继续下一轮循环。
                continue
            # 进入异常保护块，确保 C 资源释放或异常被限制在回调边界。
            try:
                # 调用动态链接器加载共享库。
                library = ctypes.CDLL(str(candidate))
            # 捕获 OSError，防止异常继续穿越当前边界。
            except OSError as exc:
                # 保留路径和链接错误，继续尝试下一个候选。
                errors.append(f"{candidate}: {exc}")
                # 跳过本轮剩余语句，继续下一轮循环。
                continue
            # 加载成功后立即配置所有 C 函数签名。
            _configure_library(library)
            # 只有默认搜索成功才写缓存；显式路径避免替换全局默认实例。
            if path is None:
                # 保存默认搜索成功的共享库实例。
                _LIBRARY = library
            # 返回已配置的库对象。
            return library

        # 把候选路径列表格式化为多行文本，帮助定位构建产物。
        searched = "\n  ".join(str(item) for item in candidates)
        # 有加载错误时附加错误明细，否则只显示搜索路径。
        detail = ("\n".join(errors) + "\n") if errors else ""
        # 所有路径均失败：抛出统一 Python 异常，不返回半初始化对象。
        raise RM2027Error(
            # 错误信息续行：构建指引。
            "无法加载 librm2027_c 共享库。请先执行 cmake --build --preset linux-release，"
            # 错误信息续行：环境变量与已尝试路径。
            "或设置 RM2027_C_LIB 指向库文件。\n已尝试:\n  " + searched + "\n" + detail
        # 抛出包含搜索路径与错误明细的异常。
        )


# 赋值 _CALLBACK；右侧值在本行计算。
_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)


# 集中声明 C ABI 函数的 argtypes 与 restype。
def _configure_library(library: ctypes.CDLL) -> None:
    """集中声明 C ABI 的参数与返回类型。

    ctypes 默认把指针和 int 当作 C int，必须逐项配置，尤其避免 64 位句柄、
    容量和帧序号被截断。
    :param library: 已通过 ctypes.CDLL 加载的共享库，原地修改其函数原型。
    """
    # rm_client_new(host, port, client_id, subscribe_qos1)。
    library.rm_client_new.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                      # 继续声明 rm_client_new 的参数类型。
                                      ctypes.c_int]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_new.restype = ctypes.c_void_p
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_destroy.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_destroy.restype = None
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_start.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_start.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_stop.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_stop.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_send_json.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_send_json.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_set_message_cb.argtypes = [ctypes.c_void_p, _CALLBACK, ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_set_message_cb.restype = None
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_last_error.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_last_error.restype = ctypes.c_char_p
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_message_count.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_message_count.restype = ctypes.c_ulonglong
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_message_name.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_message_name.restype = ctypes.c_char_p
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_client_message_fields_json.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_client_message_fields_json.restype = ctypes.c_char_p

    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_new.argtypes = [ctypes.c_char_p, ctypes.c_ushort,
                                              # 继续声明 rm_video_receiver_new 的参数类型。
                                              ctypes.c_char_p, ctypes.c_char_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_new.restype = ctypes.c_void_p
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_destroy.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_destroy.restype = None
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_start.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_start.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_stop.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_stop.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_frame_info.argtypes = [ctypes.c_void_p,
                                                     # 继续声明 frame_info 输出指针类型。
                                                     ctypes.POINTER(ctypes.c_int),
                                                     # 继续声明 frame_info 输出指针类型。
                                                     ctypes.POINTER(ctypes.c_int),
                                                     # 继续声明 frame_info 输出指针类型。
                                                     ctypes.POINTER(ctypes.c_ulonglong)]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_frame_info.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_read_rgba.argtypes = [
        # 继续声明 read_rgba 参数类型。
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_ulonglong,
        # 继续声明 read_rgba 参数类型。
        ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        # 继续声明 read_rgba 参数类型。
        ctypes.POINTER(ctypes.c_ulonglong), ctypes.c_uint]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_read_rgba.restype = ctypes.c_int
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_frame_count.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_frame_count.restype = ctypes.c_ulonglong
    # 赋值 argtypes；右侧值在本行计算。
    library.rm_video_receiver_last_error.argtypes = [ctypes.c_void_p]
    # 赋值 restype；右侧值在本行计算。
    library.rm_video_receiver_last_error.restype = ctypes.c_char_p


# MQTT 消息客户端封装。
class Client:
    """RM2027 消息通信客户端（ctypes 封装）。

    线程契约：on_message 回调在 SDK 的 IO 线程执行，回调内请勿阻塞过久。
    消息所有权由 SDK 管理；Python 只传 dict。
    """

    # 构造参数续行：client_id。
    def __init__(self, host: str = "127.0.0.1", port: Union[int, str] = 3333,
                 # 构造参数续行：subscribe_qos1。
                 client_id: str = "rm2027_python", subscribe_qos1: bool = True,
                 # 构造函数的参数续行。
                 library_path: Optional[str] = None) -> None:
        """创建 C 客户端句柄并注册 Python 消息回调。

        :param host: broker 地址，不能为空；由 C 层再次校验。
        :param port: broker 端口，int 或数字字符串，统一编码为 C 字符串。
        :param client_id: MQTT client id。
        :param subscribe_qos1: True 请求 QoS1，False 请求 QoS0。
        :param library_path: 可选共享库路径，透传给 :func:`load_library`。
        :raises RM2027Error: 宿主参数非法或 C 层创建失败。
        :note: 构造后尚未 start；``_c_callback`` 必须作为实例属性保活，防止被 GC 回收。
        """
        # 加载共享库（按传入路径或默认候选）。
        self._library = load_library(library_path)
        # host 为空：C 层也会拒绝，这里提前给出 Python 错误。
        if not host:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("host 不能为空")
        # 调用 C ABI 创建句柄，并保存返回的不透明指针。
        handle = self._library.rm_client_new(
            # 参数续行：host、port 与 client_id 编码。
            host.encode("utf-8"), str(port).encode("utf-8"), client_id.encode("utf-8"),
            # 将 subscribe_qos1 转为 0/1 传给 C 层。
            1 if subscribe_qos1 else 0)
        # 返回空句柄表示创建失败。
        if not handle:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("rm_client_new 失败: " + self._decode(self._library.rm_client_last_error(None)))
        # 声明并初始化 _handle，类型注解不影响运行时。
        self._handle: Optional[int] = handle
        # 声明并初始化 _callbacks，类型注解不影响运行时。
        self._callbacks: List[Callable[[str, Dict[str, object]], None]] = []
        # 声明并初始化 _callback_errors，类型注解不影响运行时。
        self._callback_errors: List[BaseException] = []
        # 赋值 _lock；右侧值在本行计算。
        self._lock = threading.Lock()
        # 保存回调对象，确保其在 Python 侧存活到句柄销毁。
        self._c_callback = _CALLBACK(self._on_c_message)
        # 向 C 层注册消息回调和用户上下文。
        self._library.rm_client_set_message_cb(handle, self._c_callback, None)

    # ---- 生命周期 ----

    def start(self) -> None:
        """启动后台 MQTT IO 线程；重复调用由 C++ 层保证幂等。
        """
        # 校验句柄有效后调用 C ABI 启动。
        self._require_handle()
        # 调用 C ABI 并保存返回码，随后统一检查。
        code = self._library.rm_client_start(self._handle)
        # 检查 C 返回码；失败时抛出带 last_error 的 Python 异常。
        self._raise_if_error(code, "rm_client_start")

    # 停止 MQTT 后台线程（幂等）。
    def stop(self) -> None:
        """停止 MQTT IO 线程；句柄为空时直接返回，使 close()/析构路径可重复执行。
        """
        # 句柄已关闭：直接返回。
        if self._handle is None:
            # 句柄已为空，直接返回。
            return
        # 调用 C ABI 并保存返回码，随后统一检查。
        code = self._library.rm_client_stop(self._handle)
        # 检查 C 返回码；失败时抛出带 last_error 的 Python 异常。
        self._raise_if_error(code, "rm_client_stop")

    # 停止并销毁 C 客户端（幂等）。
    def close(self) -> None:
        """停止并销毁 C 客户端，幂等。

        先把 ``_handle`` 置空再 stop，最后在 finally 中 destroy；
        即使 stop 抛错也不会泄漏 C 句柄。
        """
        # 原子取出句柄并置空，保证只释放一次。
        handle, self._handle = self._handle, None
        # 仅当本次取出了有效 C 句柄时执行停止和销毁。
        if handle is not None:
            # 进入异常保护块，确保 C 资源释放或异常被限制在回调边界。
            try:
                # 调用 C ABI 函数 rm_client_stop。
                self._library.rm_client_stop(handle)
            # 无论 try 正常结束还是抛异常，都执行 finally 中的资源清理。
            finally:
                # 调用 C ABI 函数 rm_client_destroy。
                self._library.rm_client_destroy(handle)

    # 类型注解续行：返回 Client 实例。
    def __enter__(self) -> "Client":
        """返回自身，使 ``with Client(...) as client`` 可用。
        """
        # 返回自身以支持 with 语句。
        return self

    # 退出 with 时关闭客户端。
    def __exit__(self, exc_type, exc, tb) -> None:
        """离开 with 块时关闭客户端；不抑制 with 体内抛出的异常。
        """
        # 调用 close 释放资源。
        self.close()

    # 析构时尽力释放 C 句柄。
    def __del__(self) -> None:
        """析构时尽力释放 C 句柄；解释器关闭或对象半初始化时忽略异常。
        """
        # 忽略解释器收尾阶段的异常。
        try:
            # 关闭并释放资源。
            self.close()
        # 捕获 Exception，防止异常继续穿越当前边界。
        except Exception:
            # 空操作；用于忽略异常或占位。
            pass

    # ---- 发送/接收 ----

    def send(self, topic: str, data: dict) -> None:
        """发送一条上行消息。topic 为 proto 消息名，data 为字段 dict。"""
        # 发送前校验句柄仍然有效。
        self._require_handle()
        # topic 必须是非空字符串。
        if not isinstance(topic, str) or not topic:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("topic 必须是非空字符串")
        # 发送前确认 data 是 dict（JSON object）。
        if not isinstance(data, dict):
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("data 必须是 dict")
        # 把字段 dict 序列化为紧凑 JSON，并保留非 ASCII 字符。
        payload = json.dumps(data, ensure_ascii=False, separators=(",", ":"))
        # 调用 C ABI 并保存返回码，随后统一检查。
        code = self._library.rm_client_send_json(
            # 参数续行：句柄、topic 与 payload 编码。
            self._handle, topic.encode("utf-8"), payload.encode("utf-8"))
        # 检查 C 返回码；失败时抛出带 last_error 的 Python 异常。
        self._raise_if_error(code, f"rm_client_send_json({topic})")

    # 注册消息回调。
    def on_message(self, callback: Callable[[str, Dict[str, object]], None]) -> None:
        """注册回调 callback(topic: str, data: dict)；可注册多个。"""
        # 校验回调必须可调用。
        if not callable(callback):
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("callback 必须可调用")
        # 进入 with 上下文；退出时自动释放锁或资源。
        with self._lock:
            # 向列表追加一个元素。
            self._callbacks.append(callback)

    # 累计接收消息数。
    @property
    # 查询累计消息数。
    def message_count(self) -> int:
        """累计接收消息数（含未知 topic）；客户端关闭后返回 0。
        """
        # 句柄已关闭：返回 0。
        if self._handle is None:
            # 返回 0。
            return 0
        # 返回 int(self._library.rm_client_message_count(self._handle))。
        return int(self._library.rm_client_message_count(self._handle))

    # 最近一条消息的 topic。
    @property
    # 查询最近消息 topic。
    def message_name(self) -> str:
        """最近一条消息的 topic；关闭或无消息时返回空字符串。
        """
        # 句柄已关闭：返回空串。
        if self._handle is None:
            # 返回 ""。
            return ""
        # 返回 self._decode(self._library.rm_client_message_name(self._handle))。
        return self._decode(self._library.rm_client_message_name(self._handle))

    # 最近一条消息的字段 JSON 文本。
    @property
    # 查询最近消息字段 JSON。
    def message_fields_json(self) -> str:
        """最近一条消息的字段 JSON 原文；关闭后返回 ``"{}"``。
        """
        # 句柄已关闭：返回空对象文本。
        if self._handle is None:
            # 返回 "{}"。
            return "{}"
        # 返回 self._decode(self._library.rm_client_message_fields_json(self._handle))。
        return self._decode(self._library.rm_client_message_fields_json(self._handle))

    # C ABI 最近错误文本。
    @property
    # 查询最近错误文本。
    def last_error(self) -> str:
        """当前线程的 C ABI 错误文本；句柄为空时 C 层只返回线程局部错误。
        """
        # 解码 C 层返回的错误文本。
        return self._decode(self._library.rm_client_last_error(self._handle))

    # 回调中捕获的异常列表。
    @property
    # 返回回调异常的快照副本。
    def callback_errors(self) -> List[BaseException]:
        """收集回调中抛出的异常（ctypes 回调不能向 C 边界抛异常）。"""
        # 返回异常列表副本。
        return list(self._callback_errors)

    # ---- 内部 ----

    def _on_c_message(self, topic, fields_json, _user) -> None:
        """C 消息回调入口：解码 JSON、复制回调列表并逐个通知 Python 订阅者。

        :param topic: C 字符串 topic（bytes）。
        :param fields_json: C 字符串字段 JSON（bytes），解析失败时回退为空 dict。
        :param _user: 注册时传入的用户指针；Python 封装未使用。
        :note: 在 SDK IO 线程执行；回调异常被捕获并保存，绝不允许穿越 ctypes/C 边界。
            所有订阅者共享同一个 ``data`` dict，回调不应就地修改它。
        """
        # 在保护块内解码并分发消息。
        try:
            # 把 C topic 解码为 Python 字符串。
            topic_text = self._decode(topic)
            # 把 C 字段 JSON 解码为文本；空指针时回退为 "{}"。
            fields_text = self._decode(fields_json) or "{}"
            # 进入异常保护块，确保 C 资源释放或异常被限制在回调边界。
            try:
                # 保存 JSON 解析后的字段对象。
                data = json.loads(fields_text)
            # 捕获 (TypeError, ValueError)，防止异常继续穿越当前边界。
            except (TypeError, ValueError):
                # 保存 JSON 解析后的字段对象。
                data = {}
            # 字段 JSON 顶层必须是 object；数组或标量统一回退为空 dict。
            if not isinstance(data, dict):
                # 保存 JSON 解析后的字段对象。
                data = {}
            # 进入 with 上下文；退出时自动释放锁或资源。
            with self._lock:
                # 在锁内复制当前回调列表，避免执行用户代码时长期持锁。
                callbacks = list(self._callbacks)
            # 逐个通知已复制的回调；当前回调为 callback。
            for callback in callbacks:
                # 进入异常保护块，确保 C 资源释放或异常被限制在回调边界。
                try:
                    # 执行 callback()；其返回值在本处不使用。
                    callback(topic_text, data)
                # 回调异常不得穿越 C 边界
                except Exception as exc:
                    # 向列表追加一个元素。
                    self._callback_errors.append(exc)
        # 顶层兜底
        except Exception as exc:
            # 向列表追加一个元素。
            self._callback_errors.append(exc)

    # 确认句柄有效。
    def _require_handle(self) -> None:
        """确认 C 句柄仍然有效。

        :raises RM2027Error: close() 后或句柄为空。
        """
        # 句柄为空时抛出已关闭异常。
        if self._handle is None:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("客户端已关闭")

    # 把非 0 C 返回码转为异常。
    def _raise_if_error(self, code: int, operation: str) -> None:
        """把非 0 C ABI 返回码转换为 Python 异常。

        :param code: C ABI 错误码，0 表示成功。
        :param operation: 用于异常消息的操作名称。
        :raises RM2027Error: code 非 0，并附带当前 last_error。
        """
        # 非 0 返回码抛出带最近错误的异常。
        if code != 0:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error(f"{operation} 失败 (code={code}): {self.last_error}")

    # 静态解码辅助函数。
    @staticmethod
    # 将 C 字符串返回值解码为 Python 字符串。
    def _decode(value) -> str:
        """将 ctypes 返回的 bytes/None/其他值转换为 Python 字符串。

        :param value: C 字符串返回值；None 表示空指针或无文本。
        :return: UTF-8 解码文本，非法字节用替换字符；None 返回空串。
        """
        # None 返回空串。
        if value is None:
            # 返回 ""。
            return ""
        # C 字符串通常以 bytes 返回，需要 UTF-8 解码。
        if isinstance(value, bytes):
            # 返回 value.decode("utf-8", "replace")。
            return value.decode("utf-8", "replace")
        # 返回 str(value)。
        return str(value)


# 视频接收器封装。
class VideoReceiver:
    """RM2027 视频接收器（ctypes 封装）。

    复用主程序的 UDP 分片重组与 FFmpeg 解码管线；读取结果为 numpy uint8
    数组，形状 (height, width, 4)，通道顺序 RGBA。线程契约：start() 非阻塞，
    read_frame() 可在任意线程调用；close() 可重复调用。
    """

    # 构造参数续行：bind。
    def __init__(self, bind: str = "0.0.0.0", port: Union[int, str] = 3334,
                 # 构造参数续行：codec 与参数集文件。
                 codec: str = "hevc", hevc_param_sets_file: Optional[str] = None,
                 # 构造函数的参数续行。
                 library_path: Optional[str] = None) -> None:
        """创建视频接收器 C 句柄。

        :param bind: 本地监听地址，空值回退为 ``0.0.0.0``。
        :param port: UDP 端口，必须非 0（C 层校验）。
        :param codec: hevc/h264/jpeg/auto，空值回退 hevc。
        :param hevc_param_sets_file: 可选外部 HEVC 参数集文件；None 传 NULL。
        :param library_path: 可选共享库路径。
        :raises RM2027Error: C 层参数校验或创建失败。
        :note: 构造只创建句柄，不绑定端口或启动线程。
        """
        # 加载共享库。
        self._library = load_library(library_path)
        # 条件判断：not bind。
        if not bind:
            # 赋值 bind；右侧值在本行计算。
            bind = "0.0.0.0"
        # 条件判断：not codec。
        if not codec:
            # 赋值 codec；右侧值在本行计算。
            codec = "hevc"
        # 外部参数集路径编码为 UTF-8；未提供时传 None（对应 C NULL）。
        params = hevc_param_sets_file.encode("utf-8") if hevc_param_sets_file else None
        # 调用 C ABI 创建句柄，并保存返回的不透明指针。
        handle = self._library.rm_video_receiver_new(
            # 参数续行：bind、端口、codec 与参数集指针。
            bind.encode("utf-8"), int(port), codec.encode("utf-8"), params)
        # 返回空句柄表示创建失败。
        if not handle:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("rm_video_receiver_new 失败: "
                              # 继续拼接错误消息文本。
                              + self._decode(self._library.rm_video_receiver_last_error(None)))
        # 声明并初始化 _handle，类型注解不影响运行时。
        self._handle: Optional[int] = handle

    # ---- 生命周期 ----

    def start(self) -> None:
        """启动 UDP 接收与解码；非阻塞，首帧需通过 read_frame 等待。
        """
        # 启动前校验句柄。
        self._require_handle()
        # 调用 C ABI 并保存返回码，随后统一检查。
        code = self._library.rm_video_receiver_start(self._handle)
        # C ABI 返回非 0：构造并抛出对应异常。
        if code != 0:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error(f"rm_video_receiver_start 失败 (code={code}): {self.last_error}")

    # 停止视频接收（幂等）。
    def stop(self) -> None:
        """停止接收线程；句柄为空时直接返回，重复 stop 由 C++ 层保证安全。
        """
        # 句柄已关闭：直接返回。
        if self._handle is None:
            # 句柄已为空，直接返回。
            return
        # 调用 C ABI 并保存返回码，随后统一检查。
        code = self._library.rm_video_receiver_stop(self._handle)
        # C ABI 返回非 0：构造并抛出对应异常。
        if code != 0:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error(f"rm_video_receiver_stop 失败 (code={code}): {self.last_error}")

    # 停止并销毁视频句柄（幂等）。
    def close(self) -> None:
        """停止并销毁视频 C 句柄，幂等；stop 失败时仍通过 finally 执行 destroy。
        """
        # 原子取出句柄并置空。
        handle, self._handle = self._handle, None
        # 仅当本次取出了有效 C 句柄时执行停止和销毁。
        if handle is not None:
            # 进入异常保护块，确保 C 资源释放或异常被限制在回调边界。
            try:
                # 停止视频接收线程。
                self._library.rm_video_receiver_stop(handle)
            # 无论 try 正常结束还是抛异常，都执行 finally 中的资源清理。
            finally:
                # 调用 C ABI 函数 rm_video_receiver_destroy。
                self._library.rm_video_receiver_destroy(handle)

    # 类型注解续行：返回 VideoReceiver 实例。
    def __enter__(self) -> "VideoReceiver":
        """返回自身以支持 with 上下文管理。
        """
        # 返回自身以支持 with 语句。
        return self

    # 退出 with 时关闭视频接收器。
    def __exit__(self, exc_type, exc, tb) -> None:
        """退出 with 块时 close，不抑制原始异常。
        """
        # 调用 close 释放资源。
        self.close()

    # 析构时尽力释放句柄。
    def __del__(self) -> None:
        """对象回收时尽力销毁 C 句柄，忽略解释器收尾阶段异常。
        """
        # 忽略解释器收尾阶段的异常。
        try:
            # 关闭并释放资源。
            self.close()
        # 捕获 Exception，防止异常继续穿越当前边界。
        except Exception:
            # 空操作；用于忽略异常或占位。
            pass

    # ---- 帧读取 ----

    def read_frame(self, timeout: float = 2.0):
        """等待并返回最新一帧 RGBA（numpy uint8, HxWx4）。超时抛出 RM2027Error。"""
        # 延迟导入 numpy，仅 read_frame 需要。
        try:
            # 延迟导入：只有读帧时才要求 numpy
            import numpy as np
        # 捕获 ImportError，防止异常继续穿越当前边界。
        except ImportError as exc:
            # 抛出 ImportError，终止当前操作。
            raise ImportError(
                # 异常消息续行：缺少 numpy 提示。
                "VideoReceiver.read_frame 需要 numpy；请安装 numpy 或改用 C/C++ SDK") from exc

        # 执行 _require_handle()；其返回值在本处不使用。
        self._require_handle()
        # 按当前单调时钟和超时秒数计算总截止时间。
        deadline = time.monotonic() + max(0.0, float(timeout))
        # 循环查询/读取直到成功或超过总 deadline。
        while True:
            # 创建接收 C 输出宽度的 c_int。
            width = ctypes.c_int()
            # 创建接收 C 输出高度的 c_int。
            height = ctypes.c_int()
            # 创建接收 64 位帧序号的 c_ulonglong。
            sequence = ctypes.c_ulonglong()
            # 调用 C ABI 并保存返回码，随后统一检查。
            code = self._library.rm_video_receiver_frame_info(
                # 继续传入输出参数指针。
                self._handle, ctypes.byref(width), ctypes.byref(height), ctypes.byref(sequence))
            # 条件判断：code == 0 and width.value > 0 and (height.value > 0)。
            if code == 0 and width.value > 0 and height.value > 0:
                # 按图像高、宽和四通道分配连续 uint8 RGBA 缓冲。
                frame = np.empty((height.value, width.value, 4), dtype=np.uint8)
                # 调用 C ABI 复制最新帧，并保存本次读取返回码。
                read_code = self._library.rm_video_receiver_read_rgba(
                    # 继续传入 RGBA 缓冲与输出参数。
                    self._handle,
                    # 继续传入 RGBA 缓冲与输出参数。
                    frame.ctypes.data_as(ctypes.POINTER(ctypes.c_ubyte)),
                    # 继续传入 RGBA 缓冲与输出参数。
                    int(frame.size), ctypes.byref(width), ctypes.byref(height),
                    # 继续传入 RGBA 缓冲与输出参数。
                    ctypes.byref(sequence), 50)
                # RGBA 复制成功：返回独立 numpy 帧。
                if read_code == 0:
                    # 返回 frame。
                    return frame
                # 尺寸在查询与复制之间变化时重试，其余错误保留到最后统一抛出。
            if time.monotonic() >= deadline:
                # 抛出 RM2027Error，终止当前操作。
                raise RM2027Error(f"read_frame 超时 ({timeout:.2f}s): {self.last_error}")
            # 短暂休眠，避免轮询占满 CPU。
            time.sleep(0.005)

    # 已解码帧计数。
    @property
    # 查询累计帧计数。
    def frame_count(self) -> int:
        """已成功发布/解码的帧序号计数；关闭后返回 0。
        """
        # 句柄已关闭：返回 0。
        if self._handle is None:
            # 返回 0。
            return 0
        # 返回 int(self._library.rm_video_receiver_frame_count(self._handle))。
        return int(self._library.rm_video_receiver_frame_count(self._handle))

    # 最近错误文本。
    @property
    # 查询最近错误文本。
    def last_error(self) -> str:
        """视频 C ABI/底层接收器的最近错误文本。
        """
        # 解码 C 层返回的错误文本。
        return self._decode(self._library.rm_video_receiver_last_error(self._handle))

    # ---- 内部 ----

    def _require_handle(self) -> None:
        """确认视频句柄未关闭，否则抛出 RM2027Error。
        """
        # 句柄为空时抛出已关闭异常。
        if self._handle is None:
            # 抛出 RM2027Error，终止当前操作。
            raise RM2027Error("视频接收器已关闭")

    # 静态解码辅助函数。
    @staticmethod
    # 将 C 字符串返回值解码为 Python 字符串。
    def _decode(value) -> str:
        """解码 C 字符串；UTF-8 非法字节使用 replace，None 转为空串。
        """
        # None 返回空串。
        if value is None:
            # 返回 ""。
            return ""
        # C 字符串通常以 bytes 返回，需要 UTF-8 解码。
        if isinstance(value, bytes):
            # 返回 value.decode("utf-8", "replace")。
            return value.decode("utf-8", "replace")
        # 返回 str(value)。
        return str(value)
