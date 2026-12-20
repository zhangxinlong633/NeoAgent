#!/usr/bin/env python3
"""Local SWE-bench adapter tool: run one shell command in the instance checkout with its virtualenv active.

argv: <venv> <repo>. NEO_TOOL_ARGS carries {"command": "..."}.
本机模式没有容器隔离：命令直接在宿主机执行，只限定 cwd 与虚拟环境，依赖 Policy 不开放 run_command 来收敛面。
"""

import json
import os
import signal
import subprocess
import sys

MAX_OUTPUT = 12000
TIMEOUT_SEC = 600


def main() -> int:
    if len(sys.argv) != 3:
        print("ERROR: venv and repo required")
        return 0
    venv, repo = sys.argv[1], sys.argv[2]
    try:
        command = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}")).get("command", "")
    except json.JSONDecodeError as error:
        print(f"ERROR: invalid tool arguments: {error}")
        return 0
    if not command.strip():
        print("ERROR: command is required")
        return 0
    env = dict(os.environ, GIT_PAGER="cat", PAGER="cat")
    env.pop("NEO_TOOL_ARGS", None)
    script = f"source {json.dumps(os.path.join(venv, 'bin', 'activate'))} && cd {json.dumps(repo)} && {command}"
    # 新会话 + 进程组超时：pytest 等子进程卡住时整组杀掉，避免把 Neo 的工具调用挂死。
    proc = subprocess.Popen(["bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, start_new_session=True)
    try:
        out, _ = proc.communicate(timeout=TIMEOUT_SEC)
        code = proc.returncode
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        out, _ = proc.communicate()
        code = f"timeout after {TIMEOUT_SEC}s"
    output = out.decode("utf-8", "replace")
    if len(output) > MAX_OUTPUT:
        output = "...[truncated]...\n" + output[-MAX_OUTPUT:]
    print(f"exit_code={code}\n{output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
