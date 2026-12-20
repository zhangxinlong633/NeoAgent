#!/usr/bin/env python3
"""file_sha256：计算工作区内一个文件的 SHA-256。"""

import hashlib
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
    if not isinstance(path, str) or not safe_rel(path):
        fail("path must be relative and stay inside the workspace")
    digest = hashlib.sha256()
    try:
        with open(path, "rb") as handle:
            while True:
                chunk = handle.read(65536)
                if not chunk:
                    break
                digest.update(chunk)
    except FileNotFoundError:
        fail("file not found")
    except OSError as error:
        fail(str(error))
    print(digest.hexdigest())


if __name__ == "__main__":
    main()
