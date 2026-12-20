#!/usr/bin/env python3
"""csv_preview：预览工作区内 CSV 的表头和前几行。"""

import csv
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


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    path = args.get("path") if isinstance(args, dict) else None
    rows = args.get("rows", 5) if isinstance(args, dict) else 5
    if not isinstance(path, str) or not safe_rel(path):
        fail("path must be relative and stay inside the workspace")
    if not isinstance(rows, int) or rows < 1 or rows > 20:
        fail("rows must be an integer from 1 to 20")
    try:
        with open(path, newline="", encoding="utf-8") as handle:
            reader = csv.reader(handle)
            printed = 0
            for row in reader:
                print("\t".join(row))
                printed += 1
                if printed > rows:
                    break
    except FileNotFoundError:
        fail("file not found")
    except OSError as error:
        fail(str(error))


if __name__ == "__main__":
    main()
