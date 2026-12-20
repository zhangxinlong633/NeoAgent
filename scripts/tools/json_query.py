#!/usr/bin/env python3
"""json_query：读取工作区内 JSON 文件的一个字段路径。"""

import json
import os
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~"):
        return False
    parts = path.replace("\\", "/").split("/")
    return ".." not in parts


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    path = args.get("path") if isinstance(args, dict) else None
    key = args.get("key") if isinstance(args, dict) else None
    if not isinstance(path, str) or not safe_rel(path):
        fail("path must be relative and stay inside the workspace")
    if not isinstance(key, str) or not key.strip():
        fail("missing key")
    try:
        with open(path, encoding="utf-8") as handle:
            raw = handle.read()
    except FileNotFoundError:
        fail("file not found")
    # 仓库配置是 JSON5：去掉行注释、尾逗号，并给未加引号的键补上双引号。不支持单引号字符串。
    lines = []
    for line in raw.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("//"):
            continue
        lines.append(line)
    text = "\n".join(lines)
    cleaned = []
    in_str = False
    escape = False
    i = 0
    while i < len(text):
        ch = text[i]
        if in_str:
            cleaned.append(ch)
            if escape:
                escape = False
            elif ch == "\\":
                escape = True
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            cleaned.append(ch)
            i += 1
            continue
        if ch.isalpha() or ch == "_":
            j = i + 1
            while j < len(text) and (text[j].isalnum() or text[j] == "_"):
                j += 1
            k = j
            while k < len(text) and text[k] in " \t\r\n":
                k += 1
            if k < len(text) and text[k] == ":":
                cleaned.append('"')
                cleaned.append(text[i:j])
                cleaned.append('"')
                i = j
                continue
        if ch == ",":
            j = i + 1
            while j < len(text) and text[j] in " \t\r\n":
                j += 1
            if j < len(text) and text[j] in "}]":
                i += 1
                continue
        cleaned.append(ch)
        i += 1
    try:
        data = json.loads("".join(cleaned))
    except json.JSONDecodeError:
        fail("file is not valid JSON")
    cur = data
    for part in key.split("."):
        if isinstance(cur, list) and part.isdigit():
            idx = int(part)
            if idx < 0 or idx >= len(cur):
                fail("index out of range")
            cur = cur[idx]
        elif isinstance(cur, dict) and part in cur:
            cur = cur[part]
        else:
            fail("key not found: " + part)
    print(json.dumps(cur, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
