#!/usr/bin/env python3
"""text_diff：比较工作区内两个文本文件。"""

import difflib
import json
import os
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~"):
        return False
    return ".." not in path.replace("\\", "/").split("/")


def read_lines(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read().splitlines()
    except FileNotFoundError:
        fail("file not found: " + path)
    except OSError as error:
        fail(str(error))


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    left = args.get("left") if isinstance(args, dict) else None
    right = args.get("right") if isinstance(args, dict) else None
    if not isinstance(left, str) or not safe_rel(left):
        fail("left must be a relative workspace path")
    if not isinstance(right, str) or not safe_rel(right):
        fail("right must be a relative workspace path")
    diff = difflib.unified_diff(read_lines(left), read_lines(right), fromfile=left, tofile=right, lineterm="")
    text = "\n".join(diff)
    print(text if text else "no differences")


if __name__ == "__main__":
    main()
