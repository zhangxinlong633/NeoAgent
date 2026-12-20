#!/usr/bin/env python3
"""git_blame：查看工作区内一个文件的逐行归属。"""

import json
import os
import subprocess
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~") or path.startswith("-"):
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
    cmd = ["/usr/bin/git", "blame", "--date=short", "--", path]
    start = args.get("start_line") if isinstance(args, dict) else None
    end = args.get("end_line") if isinstance(args, dict) else None
    if isinstance(start, int) and isinstance(end, int) and start > 0 and end >= start:
        cmd = ["/usr/bin/git", "blame", "--date=short", "-L", "%d,%d" % (start, end), "--", path]
    proc = subprocess.run(cmd, text=True, capture_output=True)
    out = (proc.stdout or "") + (proc.stderr or "")
    if proc.returncode != 0:
        fail(out.strip() or "git blame failed")
    print(out[-16000:] if len(out) > 16000 else out)


if __name__ == "__main__":
    main()
