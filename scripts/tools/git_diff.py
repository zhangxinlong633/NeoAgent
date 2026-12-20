#!/usr/bin/env python3
"""git_diff：输出工作区相对 HEAD 的补丁。可选 path 必须是相对路径。"""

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
    path = ""
    if isinstance(args, dict) and isinstance(args.get("path"), str):
        path = args["path"].strip()
    cmd = ["/usr/bin/git", "diff", "HEAD", "--"]
    if path:
        if not safe_rel(path):
            fail("path must be relative and stay inside the workspace")
        cmd.append(path)
    proc = subprocess.run(cmd, text=True, capture_output=True)
    out = (proc.stdout or "") + (proc.stderr or "")
    if proc.returncode != 0:
        fail(out.strip() or "git diff failed")
    print(out if out.strip() else "no changes")


if __name__ == "__main__":
    main()
