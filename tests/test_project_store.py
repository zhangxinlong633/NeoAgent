#!/usr/bin/env python3
"""Project capability matrix storage tests."""

import json
import os
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "tools" / "project_store.py"


def invoke(cwd, action, args=None, env_extra=None):
    env = dict(os.environ)
    env["NEO_TOOL_ARGS"] = json.dumps(args or {}, ensure_ascii=False)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        ["python3", str(SCRIPT), "--action", action],
        cwd=cwd,
        env=env,
        text=True,
        capture_output=True,
    )


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def main():
    for dag_file in (ROOT / "dags" / "dev").glob("*.json5"):
        text = dag_file.read_text(encoding="utf-8")
        require("cases/" not in text, f"{dag_file.name} still hard-codes cases/")
        require("project_read" in text or "project_write" in text,
                f"{dag_file.name} does not use project capabilities")

    with tempfile.TemporaryDirectory(prefix="neo-project-") as tmp:
        repo = Path(tmp)
        created = invoke(repo, "write", {
            "project": "alpha",
            "kind": "requirements",
            "file": "requirements.md",
            "content": "# Alpha\n\nAs a user, I need agile project storage.\n",
            "create_project": True,
        })
        require(created.returncode == 0, f"create failed: {created.stderr}")
        target = repo / "projects" / "alpha" / "requirements" / "requirements.md"
        require(target.is_file(), "canonical requirements file missing")

        appendix = invoke(repo, "write", {
            "project": "alpha",
            "kind": "需求",
            "file": "requirements.md",
            "mode": "append",
            "content": "Acceptance: project_list/read/write work.\n",
        })
        require(appendix.returncode == 0, f"append failed: {appendix.stderr}")
        require("project_list/read/write work" in target.read_text(), "append content missing")

        listed = invoke(repo, "list")
        require(listed.returncode == 0, listed.stderr)
        data = json.loads(listed.stdout)
        require(data["mode"] == "container", f"wrong mode: {data}")
        require(data["projects"][0]["name"] == "alpha", "alpha not listed")

        read = invoke(repo, "read", {"project": "alpha", "kind": "requirements"})
        require(read.returncode == 0, read.stderr)
        require("agile project storage" in read.stdout, "aggregate read missing content")

        escaped = invoke(repo, "write", {
            "project": "alpha",
            "kind": "design",
            "file": "../../outside.md",
            "content": "bad",
        })
        require(escaped.returncode != 0 and "without '..'" in escaped.stderr, "path escape was not rejected")

    with tempfile.TemporaryDirectory(prefix="neo-project-alias-") as tmp:
        repo = Path(tmp)
        project = repo / "project"
        for name in ["需求", "需求池", "设计", "src", "test"]:
            (project / name).mkdir(parents=True)
        (project / "src" / "main.ts").write_text("export const ok = true;\n")
        (project / "test" / "main.test.ts").write_text("test('ok', () => {});\n")
        (project / "需求" / "story.md").write_text("用户需要一个项目工作台。\n")

        listed = invoke(repo, "list")
        require(listed.returncode == 0, listed.stderr)
        data = json.loads(listed.stdout)
        require(data["mode"] == "single", f"expected single-project mode: {data}")
        materials = data["projects"][0]["materials"]
        require(materials["backlog"]["path"].endswith("需求池"), "backlog alias not detected")
        require(materials["implementation"]["path"].endswith("src"), "src alias not detected")
        require(materials["testing"]["path"].endswith("test"), "test alias not detected")

        write = invoke(repo, "write", {
            "kind": "testing",
            "file": "report.md",
            "content": "tests passed\n",
        })
        require(write.returncode == 0, write.stderr)
        require((project / "test" / "report.md").is_file(), "testing write did not use test alias")
        read = invoke(repo, "read", {"kind": "requirements"})
        require(read.returncode == 0 and "项目工作台" in read.stdout, "Chinese requirements alias read failed")

    print("project store ok")


if __name__ == "__main__":
    main()
