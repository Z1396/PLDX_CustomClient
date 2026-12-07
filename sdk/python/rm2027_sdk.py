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

from __future__ import annotations

import ctypes
import json
import os
import sys
import threading
import time
from pathlib import Path
from typing import Callable, Dict, List, Optional, Union

__all__ = ["Client", "VideoReceiver", "load_library", "RM2027Error"]


class RM2027Error(RuntimeError):
    """SDK 调用失败（C ABI 非 0 返回码）。"""


def _library_names() -> List[str]:
    if sys.platform.startswith("win"):
        return ["rm2027_c.dll"]
    if sys.platform == "darwin":
        return ["librm2027_c.dylib"]
    return ["librm2027_c.so"]


def _candidate_paths() -> List[Path]:
    candidates: List[Path] = []
    env = os.environ.get("RM2027_C_LIB")
    if env:
        candidates.append(Path(env))

    root = Path(__file__).resolve().parents[2]  # sdk/python -> 仓库根目录
    build_dirs = [
        root / "build" / "linux-release",
        root / "build" / "linux-release" / "sdk",
        root / "build" / "release",
        root / "build" / "release" / "sdk",
        root / "build" / "debug",
        root / "build" / "debug" / "sdk",
    ]
    for directory in build_dirs:
        for name in _library_names():
            candidates.append(directory / name)
    # 也接受当前工作目录下的库（便于手工构建后直接运行）。
    for name in _library_names():
        candidates.append(Path.cwd() / name)
    return candidates


_LIBRARY: Optional[ctypes.CDLL] = None
_LIBRARY_LOCK = threading.Lock()


def load_library(path: Optional[Union[str, Path]] = None) -> ctypes.CDLL:
    """加载并配置 rm2027_c 共享库；失败时抛出 RM2027Error。"""
    global _LIBRARY
    with _LIBRARY_LOCK:
        if _LIBRARY is not None and path is None:
            return _LIBRARY

        candidates = [Path(path)] if path else _candidate_paths()
        errors = []
        for candidate in candidates:
            if not candidate.exists():
                continue
            try:
                library = ctypes.CDLL(str(candidate))
            except OSError as exc:
                errors.append(f"{candidate}: {exc}")
                continue
            _configure_library(library)
            if path is None:
                _LIBRARY = library
            return library

        searched = "\n  ".join(str(item) for item in candidates)
        detail = ("\n".join(errors) + "\n") if errors else ""
        raise RM2027Error(
            "无法加载 librm2027_c 共享库。请先执行 cmake --build --preset linux-release，"
            "或设置 RM2027_C_LIB 指向库文件。\n已尝试:\n  " + searched + "\n" + detail
        )


_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)


def _configure_library(library: ctypes.CDLL) -> None:
    library.rm_client_new.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                      ctypes.c_int]
    library.rm_client_new.restype = ctypes.c_void_p
    library.rm_client_destroy.argtypes = [ctypes.c_void_p]
    library.rm_client_destroy.restype = None
    library.rm_client_start.argtypes = [ctypes.c_void_p]
    library.rm_client_start.restype = ctypes.c_int
    library.rm_client_stop.argtypes = [ctypes.c_void_p]
    library.rm_client_stop.restype = ctypes.c_int
    library.rm_client_send_json.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    library.rm_client_send_json.restype = ctypes.c_int
    library.rm_client_set_message_cb.argtypes = [ctypes.c_void_p, _CALLBACK, ctypes.c_void_p]
    library.rm_client_set_message_cb.restype = None
    library.rm_client_last_error.argtypes = [ctypes.c_void_p]
    library.rm_client_last_error.restype = ctypes.c_char_p
    library.rm_client_message_count.argtypes = [ctypes.c_void_p]
    library.rm_client_message_count.restype = ctypes.c_ulonglong
    library.rm_client_message_name.argtypes = [ctypes.c_void_p]
    library.rm_client_message_name.restype = ctypes.c_char_p
    library.rm_client_message_fields_json.argtypes = [ctypes.c_void_p]
    library.rm_client_message_fields_json.restype = ctypes.c_char_p

    library.rm_video_receiver_new.argtypes = [ctypes.c_char_p, ctypes.c_ushort,
                                              ctypes.c_char_p, ctypes.c_char_p]
    library.rm_video_receiver_new.restype = ctypes.c_void_p
    library.rm_video_receiver_destroy.argtypes = [ctypes.c_void_p]
    library.rm_video_receiver_destroy.restype = None
    library.rm_video_receiver_start.argtypes = [ctypes.c_void_p]
    library.rm_video_receiver_start.restype = ctypes.c_int
    library.rm_video_receiver_stop.argtypes = [ctypes.c_void_p]
    library.rm_video_receiver_stop.restype = ctypes.c_int
    library.rm_video_receiver_frame_info.argtypes = [ctypes.c_void_p,
                                                     ctypes.POINTER(ctypes.c_int),
                                                     ctypes.POINTER(ctypes.c_int),
                                                     ctypes.POINTER(ctypes.c_ulonglong)]
    library.rm_video_receiver_frame_info.restype = ctypes.c_int
    library.rm_video_receiver_read_rgba.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_ulonglong,
        ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        ctypes.POINTER(ctypes.c_ulonglong), ctypes.c_uint]
    library.rm_video_receiver_read_rgba.restype = ctypes.c_int
    library.rm_video_receiver_frame_count.argtypes = [ctypes.c_void_p]
    library.rm_video_receiver_frame_count.restype = ctypes.c_ulonglong
    library.rm_video_receiver_last_error.argtypes = [ctypes.c_void_p]
    library.rm_video_receiver_last_error.restype = ctypes.c_char_p


class Client:
    """RM2027 消息通信客户端（ctypes 封装）。

    线程契约：on_message 回调在 SDK 的 IO 线程执行，回调内请勿阻塞过久。
    消息所有权由 SDK 管理；Python 只传 dict。
    """

    def __init__(self, host: str = "127.0.0.1", port: Union[int, str] = 3333,
                 client_id: str = "rm2027_python", subscribe_qos1: bool = True,
                 library_path: Optional[str] = None) -> None:
        self._library = load_library(library_path)
        if not host:
            raise RM2027Error("host 不能为空")
        handle = self._library.rm_client_new(
            host.encode("utf-8"), str(port).encode("utf-8"), client_id.encode("utf-8"),
            1 if subscribe_qos1 else 0)
        if not handle:
            raise RM2027Error("rm_client_new 失败: " + self._decode(self._library.rm_client_last_error(None)))
        self._handle: Optional[int] = handle
        self._callbacks: List[Callable[[str, Dict[str, object]], None]] = []
        self._callback_errors: List[BaseException] = []
        self._lock = threading.Lock()
        self._c_callback = _CALLBACK(self._on_c_message)
        self._library.rm_client_set_message_cb(handle, self._c_callback, None)

    # ---- 生命周期 ----

    def start(self) -> None:
        self._require_handle()
        code = self._library.rm_client_start(self._handle)
        self._raise_if_error(code, "rm_client_start")

    def stop(self) -> None:
        if self._handle is None:
            return
        code = self._library.rm_client_stop(self._handle)
        self._raise_if_error(code, "rm_client_stop")

    def close(self) -> None:
        handle, self._handle = self._handle, None
        if handle is not None:
            try:
                self._library.rm_client_stop(handle)
            finally:
                self._library.rm_client_destroy(handle)

    def __enter__(self) -> "Client":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    # ---- 发送/接收 ----

    def send(self, topic: str, data: dict) -> None:
        """发送一条上行消息。topic 为 proto 消息名，data 为字段 dict。"""
        self._require_handle()
        if not isinstance(topic, str) or not topic:
            raise RM2027Error("topic 必须是非空字符串")
        if not isinstance(data, dict):
            raise RM2027Error("data 必须是 dict")
        payload = json.dumps(data, ensure_ascii=False, separators=(",", ":"))
        code = self._library.rm_client_send_json(
            self._handle, topic.encode("utf-8"), payload.encode("utf-8"))
        self._raise_if_error(code, f"rm_client_send_json({topic})")

    def on_message(self, callback: Callable[[str, Dict[str, object]], None]) -> None:
        """注册回调 callback(topic: str, data: dict)；可注册多个。"""
        if not callable(callback):
            raise RM2027Error("callback 必须可调用")
        with self._lock:
            self._callbacks.append(callback)

    @property
    def message_count(self) -> int:
        if self._handle is None:
            return 0
        return int(self._library.rm_client_message_count(self._handle))

    @property
    def message_name(self) -> str:
        if self._handle is None:
            return ""
        return self._decode(self._library.rm_client_message_name(self._handle))

    @property
    def message_fields_json(self) -> str:
        if self._handle is None:
            return "{}"
        return self._decode(self._library.rm_client_message_fields_json(self._handle))

    @property
    def last_error(self) -> str:
        return self._decode(self._library.rm_client_last_error(self._handle))

    @property
    def callback_errors(self) -> List[BaseException]:
        """收集回调中抛出的异常（ctypes 回调不能向 C 边界抛异常）。"""
        return list(self._callback_errors)

    # ---- 内部 ----

    def _on_c_message(self, topic, fields_json, _user) -> None:
        try:
            topic_text = self._decode(topic)
            fields_text = self._decode(fields_json) or "{}"
            try:
                data = json.loads(fields_text)
            except (TypeError, ValueError):
                data = {}
            if not isinstance(data, dict):
                data = {}
            with self._lock:
                callbacks = list(self._callbacks)
            for callback in callbacks:
                try:
                    callback(topic_text, data)
                except Exception as exc:  # 回调异常不得穿越 C 边界
                    self._callback_errors.append(exc)
        except Exception as exc:  # 顶层兜底
            self._callback_errors.append(exc)

    def _require_handle(self) -> None:
        if self._handle is None:
            raise RM2027Error("客户端已关闭")

    def _raise_if_error(self, code: int, operation: str) -> None:
        if code != 0:
            raise RM2027Error(f"{operation} 失败 (code={code}): {self.last_error}")

    @staticmethod
    def _decode(value) -> str:
        if value is None:
            return ""
        if isinstance(value, bytes):
            return value.decode("utf-8", "replace")
        return str(value)


class VideoReceiver:
    """RM2027 视频接收器（ctypes 封装）。

    复用主程序的 UDP 分片重组与 FFmpeg 解码管线；读取结果为 numpy uint8
    数组，形状 (height, width, 4)，通道顺序 RGBA。线程契约：start() 非阻塞，
    read_frame() 可在任意线程调用；close() 可重复调用。
    """

    def __init__(self, bind: str = "0.0.0.0", port: Union[int, str] = 3334,
                 codec: str = "hevc", hevc_param_sets_file: Optional[str] = None,
                 library_path: Optional[str] = None) -> None:
        self._library = load_library(library_path)
        if not bind:
            bind = "0.0.0.0"
        if not codec:
            codec = "hevc"
        params = hevc_param_sets_file.encode("utf-8") if hevc_param_sets_file else None
        handle = self._library.rm_video_receiver_new(
            bind.encode("utf-8"), int(port), codec.encode("utf-8"), params)
        if not handle:
            raise RM2027Error("rm_video_receiver_new 失败: "
                              + self._decode(self._library.rm_video_receiver_last_error(None)))
        self._handle: Optional[int] = handle

    # ---- 生命周期 ----

    def start(self) -> None:
        self._require_handle()
        code = self._library.rm_video_receiver_start(self._handle)
        if code != 0:
            raise RM2027Error(f"rm_video_receiver_start 失败 (code={code}): {self.last_error}")

    def stop(self) -> None:
        if self._handle is None:
            return
        code = self._library.rm_video_receiver_stop(self._handle)
        if code != 0:
            raise RM2027Error(f"rm_video_receiver_stop 失败 (code={code}): {self.last_error}")

    def close(self) -> None:
        handle, self._handle = self._handle, None
        if handle is not None:
            try:
                self._library.rm_video_receiver_stop(handle)
            finally:
                self._library.rm_video_receiver_destroy(handle)

    def __enter__(self) -> "VideoReceiver":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    # ---- 帧读取 ----

    def read_frame(self, timeout: float = 2.0):
        """等待并返回最新一帧 RGBA（numpy uint8, HxWx4）。超时抛出 RM2027Error。"""
        try:
            import numpy as np  # 延迟导入：只有读帧时才要求 numpy
        except ImportError as exc:
            raise ImportError(
                "VideoReceiver.read_frame 需要 numpy；请安装 numpy 或改用 C/C++ SDK") from exc

        self._require_handle()
        deadline = time.monotonic() + max(0.0, float(timeout))
        while True:
            width = ctypes.c_int()
            height = ctypes.c_int()
            sequence = ctypes.c_ulonglong()
            code = self._library.rm_video_receiver_frame_info(
                self._handle, ctypes.byref(width), ctypes.byref(height), ctypes.byref(sequence))
            if code == 0 and width.value > 0 and height.value > 0:
                frame = np.empty((height.value, width.value, 4), dtype=np.uint8)
                read_code = self._library.rm_video_receiver_read_rgba(
                    self._handle,
                    frame.ctypes.data_as(ctypes.POINTER(ctypes.c_ubyte)),
                    int(frame.size), ctypes.byref(width), ctypes.byref(height),
                    ctypes.byref(sequence), 50)
                if read_code == 0:
                    return frame
                # 尺寸在查询与复制之间变化时重试，其余错误保留到最后统一抛出。
            if time.monotonic() >= deadline:
                raise RM2027Error(f"read_frame 超时 ({timeout:.2f}s): {self.last_error}")
            time.sleep(0.005)

    @property
    def frame_count(self) -> int:
        if self._handle is None:
            return 0
        return int(self._library.rm_video_receiver_frame_count(self._handle))

    @property
    def last_error(self) -> str:
        return self._decode(self._library.rm_video_receiver_last_error(self._handle))

    # ---- 内部 ----

    def _require_handle(self) -> None:
        if self._handle is None:
            raise RM2027Error("视频接收器已关闭")

    @staticmethod
    def _decode(value) -> str:
        if value is None:
            return ""
        if isinstance(value, bytes):
            return value.decode("utf-8", "replace")
        return str(value)
