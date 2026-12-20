#!/usr/bin/env python3
"""run_make：只允许一个简单 make 目标名，不接受额外参数。"""

import json
import os
import re
import subprocess
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(1)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~") or path.startswith("-"):
        return False
    return ".." not in path.replace("\\", "/").split("/")


def write_report(path, body):
    # 验证失败时 DAG 会停在本步，所以报告必须在退出前落盘。
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(body)


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    target = args.get("target") if isinstance(args, dict) else None
    report = args.get("report") if isinstance(args, dict) else None
    if not isinstance(target, str) or not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*", target or ""):
        fail("target must be a simple make target name")
    if report is not None and (not isinstance(report, str) or not safe_rel(report)):
        fail("report must be a relative path inside the workspace")
    # 子进程不能继承本次工具参数，否则 make test 里的命令夹具会读到错误的 NEO_TOOL_ARGS。
    env = dict(os.environ)
    env.pop("NEO_TOOL_ARGS", None)
    try:
        proc = subprocess.run(["make", target], text=True, capture_output=True, timeout=180, env=env)
    except subprocess.TimeoutExpired:
        fail("make timed out after 180s")
    out = (proc.stdout or "") + (proc.stderr or "")
    text = out[-12000:] if len(out) > 12000 else out
    print(text)
    print("exit_code=%d" % proc.returncode)
    if report:
        write_report(
            report,
            "# 测试\n\n## make %s\n\n%s\nexit_code=%d\n" % (target, text, proc.returncode),
        )
    if proc.returncode != 0:
        sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
