#!/usr/bin/env python3
"""SWE-bench adapter tool: sync workspace edits into the instance container and run one command there.

argv: <container> <workspace>. NEO_TOOL_ARGS carries {"command": "..."}.
Edits made inside the container are not copied back; the workspace stays the source of truth.
"""

import json
import os
import subprocess
import sys

MAX_OUTPUT = 12000


def changed_files(workspace):
    out = subprocess.run(
        ["git", "-C", workspace, "status", "--porcelain", "-z", "--untracked-files=all"],
        capture_output=True, check=True,
    ).stdout.decode("utf-8", "replace")
    present, deleted = [], []
    entries = out.split("\0")
    i = 0
    while i < len(entries):
        entry = entries[i]
        i += 1
        if len(entry) < 4:
            continue
        status, path = entry[:2], entry[3:]
        if status.startswith("R"):
            i += 1  # porcelain -z: rename source follows as its own entry
        if path.startswith(".neo/") or path == ".neo":
            continue
        if "D" in status:
            deleted.append(path)
        else:
            present.append(path)
    return present, deleted


def sync(container, workspace):
    present, deleted = changed_files(workspace)
    if present:
        # macOS bsdtar would otherwise add AppleDouble ._* entries for extended attributes.
        env = dict(os.environ, COPYFILE_DISABLE="1")
        tar = subprocess.Popen(["tar", "-cf", "-", "-C", workspace, "--", *present],
                               stdout=subprocess.PIPE, env=env)
        subprocess.run(["docker", "exec", "-i", container, "tar", "-xf", "-", "-C", "/testbed"],
                       stdin=tar.stdout, check=True, capture_output=True)
        tar.wait()
    if deleted:
        subprocess.run(["docker", "exec", "-w", "/testbed", container, "rm", "-f", "--", *deleted],
                       check=True, capture_output=True)


def main() -> int:
    if len(sys.argv) != 3:
        print("ERROR: container and workspace required")
        return 0
    container, workspace = sys.argv[1], sys.argv[2]
    try:
        command = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}")).get("command", "")
    except json.JSONDecodeError as error:
        print(f"ERROR: invalid tool arguments: {error}")
        return 0
    if not command.strip():
        print("ERROR: command is required")
        return 0
    try:
        sync(container, workspace)
    except subprocess.CalledProcessError as error:
        print(f"ERROR: could not sync workspace into the container: {error}")
        return 0
    script = (
        "source /opt/miniconda3/bin/activate && conda activate testbed && cd /testbed && "
        "timeout 600 bash -c " + json.dumps(command)
    )
    proc = subprocess.run(["docker", "exec", container, "bash", "-lc", script],
                          capture_output=True, text=True, errors="replace")
    output = (proc.stdout + proc.stderr)
    if len(output) > MAX_OUTPUT:
        output = "...[truncated]...\n" + output[-MAX_OUTPUT:]
    print(f"exit_code={proc.returncode}\n{output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
