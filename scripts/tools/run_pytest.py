#!/usr/bin/env python3
"""run_pytest：只运行工作区内的相对测试路径，不接受任意命令。"""

import json
import os
import subprocess
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(1)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~") or path.startswith("-"):
        return False
    return ".." not in path.replace("\\", "/").split("/")


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    path = "."
    keyword = ""
    if isinstance(args, dict):
        if isinstance(args.get("path"), str) and args["path"].strip():
            path = args["path"].strip()
        if isinstance(args.get("keyword"), str):
            keyword = args["keyword"].strip()
    if not safe_rel(path):
        fail("path must be relative and stay inside the workspace")
    if keyword and (keyword.startswith("-") or len(keyword) > 80):
        fail("keyword is invalid")
    cmd = [sys.executable, "-m", "pytest", "-q", path]
    if keyword:
        cmd.extend(["-k", keyword])
    env = dict(os.environ)
    env.pop("NEO_TOOL_ARGS", None)
    try:
        proc = subprocess.run(cmd, text=True, capture_output=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        fail("pytest timed out after 120s")
    except OSError as error:
        fail(str(error))
    out = (proc.stdout or "") + (proc.stderr or "")
    print(out[-12000:] if len(out) > 12000 else out)
    print("exit_code=%d" % proc.returncode)
    if proc.returncode != 0:
        sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
