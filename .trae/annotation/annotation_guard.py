#!/usr/bin/env python3
"""注释任务的代码等价与覆盖账本工具。

verify：删除 C/C++ 注释后比较 token；Python 比较去掉 docstring 的 AST。
scan：按“代码行是否有行尾注释或紧邻上方注释”生成启发式覆盖账本。
"""
from __future__ import annotations

import argparse
import ast
import hashlib
import io
import json
import re
import sys
import tokenize
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
META = ROOT / ".trae/annotation/inventory.json"


def load_inventory() -> dict:
    return json.loads(META.read_text(encoding="utf-8"))


def cpp_tokens(text: str) -> list[str]:
    """保留字符串/字符/原始字符串内容，只忽略注释与空白。"""
    tokens: list[str] = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            end = text.find("\n", i + 2)
            i = n if end < 0 else end + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            if end < 0:
                raise ValueError("未闭合的块注释")
            i = end + 2
            continue
        # C++ 原始字符串 R"delimiter(...)delimiter"
        if c == '"' or (c == "R" and i + 1 < n and text[i + 1] == '"'):
            start = i
            if c == "R":
                m = re.match(r'R"([^()\\ ]{0,16})\(', text[i:])
                if m:
                    delim = m.group(1)
                    body_start = i + m.end()
                    end = text.find(f"){delim}\"", body_start)
                    if end < 0:
                        raise ValueError("未闭合的原始字符串")
                    i = end + len(delim) + 2
                    tokens.append(text[start:i])
                    continue
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if text[i] == '"':
                    i += 1
                    break
                i += 1
            else:
                raise ValueError("未闭合的字符串")
            tokens.append(text[start:i])
            continue
        if c == "'":
            start = i
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if text[i] == "'":
                    i += 1
                    break
                i += 1
            tokens.append(text[start:i])
            continue
        m = re.match(r"[A-Za-z_$][A-Za-z0-9_$]*|(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?[A-Za-z0-9_.]*", text[i:])
        if m:
            tokens.append(m.group(0))
            i += len(m.group(0))
        else:
            tokens.append(c)
            i += 1
    return tokens


def cmake_tokens(text: str) -> list[str]:
    """保留 CMake 命令参数（含括号参数与 quoted 参数），只忽略 # 注释与空白。"""
    tokens: list[str] = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
            continue
        # CMake 括号参数/注释：[=[ ... ]=]，等号数量必须左右一致。
        if c == "[" or (c == "#" and i + 1 < n and text[i + 1] == "["):
            bracket_start = i + 1 if c == "#" else i
            m = re.match(r"\[(=*)\[", text[bracket_start:])
            if m:
                eq = m.group(1)
                terminator = "]" + eq + "]"
                body_start = bracket_start + m.end()
                end = text.find(terminator, body_start)
                if end < 0:
                    raise ValueError("未闭合的 CMake 括号参数/注释")
                if c != "#":
                    # 非注释的括号参数整体作为代码保留。
                    tokens.append(text[i:end + len(terminator)])
                i = end + len(terminator)
                continue
        if c == "#":
            end = text.find("\n", i + 1)
            i = n if end < 0 else end + 1
            continue
        if c == '"':
            start = i
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if text[i] == '"':
                    i += 1
                    break
                i += 1
            else:
                raise ValueError("未闭合的 CMake quoted 参数")
            tokens.append(text[start:i])
            continue
        tokens.append(c)
        i += 1
    return tokens


class DocstringRemover(ast.NodeTransformer):
    def _strip(self, node):
        self.generic_visit(node)
        body = getattr(node, "body", None)
        if body and isinstance(body[0], ast.Expr) and isinstance(body[0].value, ast.Constant) \
                and isinstance(body[0].value.value, str):
            node.body = body[1:] or [ast.Pass()]
        return node

    def visit_Module(self, node): return self._strip(node)
    def visit_FunctionDef(self, node): return self._strip(node)
    def visit_AsyncFunctionDef(self, node): return self._strip(node)
    def visit_ClassDef(self, node): return self._strip(node)


def python_ast_dump(text: str) -> str:
    tree = ast.parse(text)
    tree = DocstringRemover().visit(tree)
    return ast.dump(tree, include_attributes=False)


def equivalent(rel: str, before: str, after: str) -> tuple[bool, str]:
    if rel.endswith(".py"):
        try:
            return python_ast_dump(before) == python_ast_dump(after), "Python AST（忽略 docstring）"
        except SyntaxError as exc:
            return False, f"Python 语法错误: {exc}"
    if rel == "CMakeLists.txt" or rel.endswith("/CMakeLists.txt"):
        try:
            return cmake_tokens(before) == cmake_tokens(after), "CMake 去注释 token"
        except ValueError as exc:
            return False, str(exc)
    try:
        return cpp_tokens(before) == cpp_tokens(after), "C/C++ 去注释 token"
    except ValueError as exc:
        return False, str(exc)


def covered_line_numbers(lines: list[str]) -> set[int]:
    """返回有行尾注释，或上方连续注释/空行块紧邻的代码行（1-based）。"""
    covered: set[int] = set()
    pending_comment = False
    in_block = False
    for idx, raw in enumerate(lines, start=1):
        s = raw.strip()
        if not s:
            continue
        if in_block:
            covered.add(idx)
            if "*/" in s:
                in_block = False
            pending_comment = True
            continue
        if s.startswith("/*"):
            covered.add(idx)
            if "*/" not in s:
                in_block = True
            pending_comment = True
            continue
        if s.startswith("//") or s.startswith("#"):
            pending_comment = True
            continue
        code_part = s.split("//", 1)[0]
        has_trailing = "//" in s
        if pending_comment or has_trailing:
            covered.add(idx)
        pending_comment = False
        # 多行语句的续行不单独计数；由语句首行负责。
        if code_part.endswith(("{", "}", ";", ":", ",")) or idx == len(lines):
            pass
    return covered


def cmd_verify(args) -> int:
    meta = load_inventory()
    baseline = Path(meta["baseline"])
    selected = set(args.paths or [e["path"] for e in meta["files"]])
    failed = 0
    checked = 0
    for entry in meta["files"]:
        rel = entry["path"]
        if rel not in selected:
            continue
        before_path = baseline / rel
        after_path = ROOT / rel
        if not before_path.exists() or not after_path.exists():
            print(f"FAIL {rel}: 基线或当前文件不存在")
            failed += 1
            continue
        before = before_path.read_text(encoding="utf-8", errors="replace")
        after = after_path.read_text(encoding="utf-8", errors="replace")
        ok, method = equivalent(rel, before, after)
        checked += 1
        if not ok:
            print(f"FAIL {rel}: {method} 不一致")
            failed += 1
        elif args.verbose:
            print(f"OK   {rel} ({method})")
    print(f"verify: {checked} files, {failed} failed")
    return 1 if failed else 0


def cmd_scan(args) -> int:
    meta = load_inventory()
    rows = []
    for entry in meta["files"]:
        rel = entry["path"]
        if args.priority and entry["priority"] not in args.priority.split(","):
            continue
        path = ROOT / rel
        if not path.exists():
            continue
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        # JSON 语法不支持注释，无法补注释，不计入“未注释代码行”。
        if rel.endswith(".json"):
            rows.append({
                **entry,
                "current_lines": len(lines),
                "code_lines": 0,
                "covered_lines": 0,
                "coverage_pct": 100.0,
                "missing_lines": [],
                "missing_count": 0,
            })
            continue
        # Python 的多行字符串/docstring 本身属于文档内容，不应按“未注释代码行”统计。
        string_lines: set[int] = set()
        if rel.endswith(".py"):
            try:
                tokens = tokenize.generate_tokens(io.StringIO("\n".join(lines)).readline)
                for tok in tokens:
                    if tok.type == tokenize.STRING and tok.end[0] > tok.start[0]:
                        string_lines.update(range(tok.start[0], tok.end[0] + 1))
                    elif tok.type == tokenize.STRING and tok.start[0] == tok.end[0]:
                        s = lines[tok.start[0] - 1].strip()
                        if s.startswith('"""') or s.startswith("'''"):
                            string_lines.add(tok.start[0])
            except Exception:
                pass
        code_lines = []
        for n, raw in enumerate(lines, 1):
            s = raw.strip()
            if not s or s.startswith("//") or s.startswith("#") or s.startswith("/*") or s.startswith("*"):
                continue
            if n in string_lines:
                continue
            # 显式反斜杠续行无法插入独立注释行，归属上一条语句。
            j = n - 1
            while j >= 1 and not lines[j - 1].strip():
                j -= 1
            if j >= 1 and lines[j - 1].rstrip().endswith("\\"):
                continue
            if s in {"{", "}", "};", "}", "})", "};  // namespace"}:
                continue
            code_lines.append(n)
        covered = covered_line_numbers(lines)
        missing = [n for n in code_lines if n not in covered]
        rows.append({
            **entry,
            "current_lines": len(lines),
            "code_lines": len(code_lines),
            "covered_lines": len(code_lines) - len(missing),
            "coverage_pct": round(100 * (len(code_lines) - len(missing)) / len(code_lines), 1) if code_lines else 100.0,
            "missing_lines": missing[:200],
            "missing_count": len(missing),
        })
    out = ROOT / ".trae/annotation/coverage.json"
    out.write_text(json.dumps(rows, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    total_code = sum(r["code_lines"] for r in rows)
    total_missing = sum(r["missing_count"] for r in rows)
    print(f"scan: {len(rows)} files, code lines={total_code}, missing heuristic={total_missing}")
    for r in sorted(rows, key=lambda x: x["coverage_pct"])[:30]:
        print(f'{r["coverage_pct"]:5.1f}% missing={r["missing_count"]:4d}/{r["code_lines"]:4d} {r["path"]}')
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="cmd", required=True)
    verify = sub.add_parser("verify")
    verify.add_argument("paths", nargs="*")
    verify.add_argument("--verbose", action="store_true")
    verify.set_defaults(func=cmd_verify)
    scan = sub.add_parser("scan")
    scan.add_argument("--priority")
    scan.set_defaults(func=cmd_scan)
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
