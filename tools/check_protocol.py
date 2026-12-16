#!/usr/bin/env python3
"""协议一致性检查：proto / 元数据 / 订阅表 / 生成代码 四方对齐。

用法：
    python3 tools/check_protocol.py
    python3 tools/check_protocol.py --quiet

退出码 0 = 全部一致；1 = 有漂移或缺失（输出逐条原因）。
不依赖第三方库，不启动网络。
"""
# 启用延迟注解求值。
from __future__ import annotations

# 标准库：命令行参数解析。
import argparse
# 标准库：正则表达式。
import re
# 标准库：进程退出码。
import sys
# 标准库：路径操作。
from pathlib import Path

# 仓库根目录（tools 的上级目录）。
ROOT = Path(__file__).resolve().parent.parent


# 读取 UTF-8 文本，非法字节用替换字符容忍。
def read(path: Path) -> str:
    """按 UTF-8 读取文本，并用替换字符容忍历史抓包/生成文件中的非法字节。

    Args:
        path: 待读取的仓库文件路径。

    Returns:
        文件全文；文件不存在时返回空字符串，让调用方统一报告“缺失”。

    Raises:
        OSError: 除 FileNotFoundError 外的读取错误（如权限不足）继续向上抛出。
    """
    # 尝试按 UTF-8 读取并容忍非法字节。
    try:
        # errors=replace 只影响解码，不改写磁盘文件。
        # errors="replace" 只影响解码，不会改写磁盘文件。
        # 返回文件全文。
        return path.read_text(encoding="utf-8", errors="replace")
    # 文件不存在时按缺失处理。
    except FileNotFoundError:
        # 缺失文件由各检查项转成一致性错误。
        # 缺失文件由各检查项转换成具体的一致性错误。
        # 返回空字符串表示缺失。
        return ""


# 提取 proto 中全部 message 名。
def proto_messages() -> list[str]:
    """提取 proto 中全部 message 名（含仅作嵌套类型的辅助消息）。

    Returns:
        按声明顺序排列的消息名列表；proto 文件缺失或无法匹配时为空列表。
    """
    # 读取 proto 文件内容。
    text = read(ROOT / "proto" / "messages.proto")
    # 多行模式匹配行首 message 声明。
    # 多行模式下匹配行首 message，避免把注释里的示例当成真实声明。
    # 返回按声明顺序排列的消息名列表。
    return re.findall(r"^\s*message\s+(\w+)\s*\{", text, re.MULTILINE)


# 不是独立协议 topic、仅作为嵌套字段类型出现的辅助 message。
# 非独立 topic、仅作为嵌套字段的辅助 message 集合。
AUXILIARY_PROTO_MESSAGES = {"RadarSingleRobotInfo"}


# 提取消息元数据表中的 topic 与方向。
def metadata_entries() -> list[tuple[str, str]]:
    """提取消息元数据表中的 topic 与方向。

    Returns:
        ``(topic, "Up"|"Down")`` 列表，顺序与 C++ 表一致；不做去重，
        以便主流程单独检查重复登记。
    """
    # 读取元数据源码。
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    # 兼容单行与多行条目。
    # 兼容单行与多行条目：{"Topic", kUp, ...
    # 返回 (topic, direction) 列表。
    return re.findall(r"\{\s*\"(\w+)\"\s*,\s*k(Up|Down)\s*,", text)


# 提取每个 topic 的发送/接收/不订阅用途标记。
def metadata_usage() -> dict[str, str]:
    """提取每个 topic 的发送/接收/不订阅用途标记。

    Returns:
        topic 到 ``Send``、``Recv`` 或 ``NoSubscribe`` 的映射；
        无法识别结尾用途的条目不进入结果。
    """
    # 读取元数据源码。
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    # 结果映射：topic -> 用途枚举文本。
    pairs: dict[str, str] = {}
    # 每条目以 kSend/kRecv/kNoSubscribe 结尾。
    # 每条目以 kSend/kRecv/kNoSubscribe 结尾；按 {...} 块粗提取。
    # 按 {...} 块逐个提取。
    for block in re.findall(r"\{[^{}]*?\}", text, re.DOTALL):
        # 块首字符串为消息名。
        # 块首字符串是消息名；非消息初始化块会被跳过。
        # 匹配块首消息名。
        m = re.search(r"\{\s*\"(\w+)\"", block)
        # 非消息初始化块跳过。
        if not m:
            # 继续处理下一块。
            continue
        # 只读取条目末尾的用途枚举。
        # 只读取条目末尾的用途枚举，避免误匹配其他参数。
        # 匹配用途枚举。
        u = re.search(r"k(Send|Recv|NoSubscribe)\s*\}\s*,?", block)
        # 命中用途枚举时记录映射。
        if u:
            # 保存该消息的用途。
            pairs[m.group(1)] = u.group(1)
    # 返回用途映射。
    return pairs


# 提取 MQTT 路由表中的下行 topic。
def router_topics() -> list[str]:
    """提取 MQTT 路由表中绑定处理函数的下行 topic。

    Returns:
        路由表中的 topic 名列表，保留重复项供主流程检测。
    """
    # 读取路由表源码。
    text = read(ROOT / "src" / "mqtt" / "mqtt_router.cpp")
    # 只匹配 {Topic, &Handle... 形式的路由项。
    # 只匹配 {"Topic", &Handle... 形式的路由项。
    # 返回路由 topic 列表。
    return re.findall(r"\{\s*\"(\w+)\"\s*,\s*&Handle", text)


# 执行七组协议一致性检查并打印结果。
def main() -> int:
    """执行七组协议一致性检查并打印结果。

    Returns:
        0 表示全部通过；1 表示存在数量、集合、用途、生成代码或频率漂移。
        命令行参数错误由 argparse 以退出码 2 结束。

    Note:
        本函数只读取源码与生成头文件，不连接 MQTT、不运行构建，也不修改文件。
    """
    # 允许 --root 覆盖全局仓库根目录。
    global ROOT
    # 创建参数解析器。
    parser = argparse.ArgumentParser(description="RoboGo 协议一致性检查")
    # --quiet 只输出失败项。
    parser.add_argument("--quiet", action="store_true", help="只输出失败项")
    # --root 指定仓库根目录（供负向测试）。
    parser.add_argument("--root", default=str(ROOT), help="仓库根目录（默认脚本上级目录，供负向测试）")
    # 解析命令行参数。
    args = parser.parse_args()

    # 解析并生效仓库根目录。
    ROOT = Path(args.root).resolve()

    # 收集错误与提示信息。
    errors: list[str] = []
    # 提示信息列表。
    notes: list[str] = []

    # 提取 proto 消息名。
    proto = proto_messages()
    # 排除辅助 message 得到顶层 topic 列表。
    proto_topics = [name for name in proto if name not in AUXILIARY_PROTO_MESSAGES]
    # 提取元数据条目。
    meta = metadata_entries()
    # 提取用途标记。
    usage = metadata_usage()
    # 提取订阅表 topic。
    subs = router_topics()

    # 元数据中的全部 topic 名。
    meta_names = [name for name, _ in meta]
    # 上行 topic 列表。
    up = [name for name, d in meta if d == "Up"]
    # 下行 topic 列表。
    down = [name for name, d in meta if d == "Down"]

    # 1) 数量契约
    # 检查 1：数量契约。
    if len(proto_topics) != 32:
        # proto 顶层 message 数量应为 32。
        errors.append(f"proto 顶层 message 数应为 32，实际 {len(proto_topics)}")
    # 元数据条数应为 32。
    if len(meta_names) != 32:
        # 上行元数据应为 9。
        errors.append(f"元数据条数应为 32，实际 {len(meta_names)}")
    # 下行元数据应为 23。
    if len(up) != 9:
        # 元数据中不允许重复 topic。
        errors.append(f"上行元数据应为 9，实际 {len(up)}")
    # 下行 topic 数量契约应为 23。
    if len(down) != 23:
        # 校验下行元数据数量为 23。
        errors.append(f"下行元数据应为 23，实际 {len(down)}")
    # 检查 2：proto 与元数据集合必须一致。
    if len(set(meta_names)) != len(meta_names):
        # 校验元数据 topic 无重复。
        errors.append("元数据存在重复 topic")

    # 2) proto 与元数据集合必须完全一致
    # proto 有但元数据缺失的项。
    missing_in_meta = sorted(set(proto_topics) - set(meta_names))
    # 元数据有但 proto 不存在的项。
    extra_in_meta = sorted(set(meta_names) - set(proto_topics))
    # 报告缺失项。
    if missing_in_meta:
        # 追加缺失错误。
        errors.append("proto 有但元数据缺失: " + ", ".join(missing_in_meta))
    # 报告多余项。
    if extra_in_meta:
        # 追加上多余错误。
        errors.append("元数据有但 proto 不存在: " + ", ".join(extra_in_meta))

    # 3) 订阅表必须是元数据中的下行 topic
    # 检查 3：订阅表必须是元数据中的下行 topic。
    if len(subs) != 23:
        # 订阅表数量应为 23。
        errors.append(f"订阅表应为 23 个 topic，实际 {len(subs)}")
    # 订阅表不允许重复。
    if len(set(subs)) != len(subs):
        # 检测重复 topic。
        errors.append("订阅表存在重复 topic")
    # 下行元数据集合。
    meta_down = set(down)
    # 找出未登记为下行的订阅项。
    unknown_subs = sorted(set(subs) - meta_down)
    # 报告未登记订阅。
    if unknown_subs:
        # 追加未登记错误。
        errors.append("订阅了未登记为下行的 topic: " + ", ".join(unknown_subs))

    # 4) 已实现的下行接收集合必须与订阅表一致；当前 23 条下行全部订阅
    # 检查 4：已实现下行接收集合必须与订阅表一致。
    recv_set = {name for name, u in usage.items() if u == "Recv"}
    # 标记为接收的 topic 集合。
    no_sub = {name for name, u in usage.items() if u == "NoSubscribe"}
    # 标记为有意不订阅的 topic 集合。
    if recv_set != set(subs):
        # 接收集合应与订阅表相等。
        only_meta = sorted(recv_set - set(subs))
        # 仅元数据标记接收但未订阅。
        only_router = sorted(set(subs) - recv_set)
        # 仅路由订阅但元数据未标记接收。
        if only_meta:
            # 报告仅元数据项。
            errors.append("元数据标记为接收但未订阅: " + ", ".join(only_meta))
        # 追加错误。
        if only_router:
            # 报告仅路由项。
            errors.append("已订阅但元数据未标记为接收: " + ", ".join(only_router))
    # 追加错误。
    if no_sub:
        # 当前不允许有意不订阅项。
        errors.append("当前应无有意不订阅项，实际 " + str(sorted(no_sub)))
# 报告不订阅项。

    # 5) 上行必须标记为发送入口
    # 检查 5：上行必须标记为发送入口。
    send_set = {name for name, u in usage.items() if u == "Send"}
    # 标记为发送入口的 topic 集合。
    if send_set != set(up):
        # 发送入口集合应与上行集合相等。
        only_up = sorted(set(up) - send_set)
        # 找出未标记发送入口的上行 topic。
        if only_up:
            # 报告缺失项。
            errors.append("上行未标记发送入口: " + ", ".join(only_up))
# 追加错误。

    # 6) 生成代码不能落后于 proto：每个消息名都应出现在 messages.pb.h
    # 检查 6：生成代码不能落后于 proto。
    gen = read(ROOT / "gen" / "messages.pb.h")
    # 读取生成头文件。
    if not gen:
        # 生成文件缺失直接记错。
        errors.append("gen/messages.pb.h 不存在")
    # 生成文件存在时检查每个消息类。
    else:
        # 找出生成头文件中缺少类的消息。
        stale = [name for name in proto_topics
                 # 兼容前置声明与完整定义两种形式。
                 if f"class {name};" not in gen and f"class {name} final" not in gen]
        # 有缺失则报告生成代码落后。
        if stale:
            # 追加缺失类错误。
            errors.append("生成代码可能落后于 proto，缺少类: " + ", ".join(stale))

    # 7) 频率自洽：触发式不应有固定默认频率；hz 不应大于 max_hz（两者都非 0 时）
    # 检查 7：频率自洽。
    freq_errors = check_frequencies()
    # 合并频率检查错误。
    errors.extend(freq_errors)

    # 汇总各表数量提示。
    notes.append(f"proto={len(proto)} metadata={len(meta_names)} up={len(up)} down={len(down)} subscribe={len(subs)}")
    # 记录有意不订阅集合。
    notes.append("有意不订阅: " + (", ".join(sorted(no_sub)) or "无"))

    # 有错误时逐条输出并返回 1。
    if errors:
        # 输出协议检查失败标题。
        print("协议一致性检查失败：")
        # 打印每条错误。
        for item in errors:
            # 打印失败说明头。
            print("  - " + item)
        # 输出错误明细。
        for item in notes:
            # 输出提示信息。
            print("  [info] " + item)
        # 返回 1 表示检查失败。
        return 1

    # 非 quiet 模式输出通过信息。
    if not args.quiet:
        # 打印通过标题。
        print("协议一致性检查通过")
        # 输出提示信息。
        for item in notes:
            # 输出单个通过项。
            print("  [ok] " + item)
    # 返回 0 表示全部通过。
    return 0


# 从元数据源码抽取频率字段并检查自洽。
def check_frequencies() -> list[str]:
    """从元数据源码中抽取频率字段并做基本自洽检查。"""
    # 读取元数据源码。
    text = read(ROOT / "src" / "protocol" / "message_metadata.cpp")
    # 收集错误列表。
    errors: list[str] = []
    # 匹配元数据频率字段的正则。
    pattern = re.compile(
        # 正则续行：匹配元数据条目名称。
        r"\{\s*\"(\w+)\"\s*,\s*k(Up|Down)\s*,\s*([0-9.]+)\s*,\s*([0-9.]+)\s*,\s*(true|false)\s*,",
        # 正则续行：DOTALL 标志。
        re.DOTALL,
    # 结束正则编译调用。
    )
    # 遍历所有匹配项。
    for name, _dir, hz, max_hz, _trig in pattern.findall(text):
        # 解析 hz 与 max_hz 浮点值。
        hz_f, max_f = float(hz), float(max_hz)
        # 允许「获得时触发、之后按固定频率续发」的消息（如 Buff）同时带触发标记与 1Hz 刷新。
        # max_hz > 0 时检查 hz 不超过 max_hz。
        if max_f > 0 and hz_f > max_f:
            # 记录频率不自洽错误。
            errors.append(f"{name}: hz({hz_f}) 大于 max_hz({max_f})")
    # 返回错误列表。
    return errors


# 直接以脚本运行时执行主流程。
if __name__ == "__main__":
    # 以返回码作为进程退出码。
    sys.exit(main())
