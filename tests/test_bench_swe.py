#!/usr/bin/env python3
"""SWE-bench Lite adapter for Neo.

For each instance: start the instance image, copy /testbed to a host workspace, let Neo edit it
with its file tools plus one allowlisted command (run_in_testbed) that runs inside the container,
then collect `git diff` as the prediction. Scoring is done only by the official
swebench.harness.run_evaluation. Must run with the swebench virtualenv python (tests/README.md).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
TESTBED_TOOL = ROOT / "tests" / "fixtures" / "bin" / "swe_testbed.py"
CACHE = Path.home() / ".cache" / "neo-benchmarks" / "swebench"
DATASET = CACHE / "lite5_test.parquet"
# 官方镜像只有 x86_64；Apple 芯片上用 Epoch AI 按官方 harness 构建的 arm64 镜像，eval_script 不变。
ARM64_IMAGE = "ghcr.io/epoch-research/swe-bench.eval.arm64.{instance_id}:latest"
DEFAULT_IDS = [
    "astropy__astropy-12907", "django__django-10914", "matplotlib__matplotlib-18869",
    "mwaskom__seaborn-2848", "pallets__flask-4045", "psf__requests-1963",
    "pydata__xarray-3364", "pylint-dev__pylint-5859", "pytest-dev__pytest-11143",
    "scikit-learn__scikit-learn-10297",
]

PROMPT = """You are working in a checkout of the {repo} repository (your workspace root, mirrored at /testbed inside the project environment).
Resolve the issue below by editing the repository's source code.

- Read and edit files with the file tools (grep, outline, read_file, edit_file, apply_patch). Only edits made with these tools are kept.
- Use run_in_testbed to run Python or pytest inside the project's environment: reproduce the problem first, then verify your fix.
- Do not modify or delete existing tests. Keep the change minimal and focused on the issue.
- When the fix is done and verified, reply with a short summary of the change.

<issue>
{problem_statement}
</issue>
"""


def config_field(text: str, key: str) -> str:
    match = re.search(r"\b" + re.escape(key) + r"\s*:\s*[\"']([^\"']*)[\"']", text)
    return match.group(1) if match else ""


def load_model_settings(config_path: Path):
    text = config_path.read_text(encoding="utf-8", errors="replace")
    base_url = config_field(text, "base_url")
    name = os.environ.get("NEO_MODEL") or config_field(text, "name")
    key = os.environ.get("NEO_API_KEY") or config_field(text, "api_key")
    if not base_url or not name or not key:
        raise RuntimeError("SWE-bench requires configured base_url, model name, and API key")
    return base_url, name, key


def docker(*args, check=True, **kwargs):
    return subprocess.run(["docker", *args], check=check, capture_output=True, text=True, **kwargs)


def make_config(base_url: str, model: str, container: str, workspace: Path, max_rounds: int) -> dict:
    return {
        "model": {"base_url": base_url, "name": model, "max_tokens": 8192, "temperature": 0.0},
        "capability_matrix": {
            "enabled": True,
            "root": ".",
            "shell_enabled": False,
            "universal": False,
            "max_rounds": max_rounds,
            "commands": [{
                "name": "run_in_testbed",
                "description": "Run one shell command in /testbed inside the project's prepared environment "
                               "(conda env activated). Workspace edits are synced in before the command runs. "
                               "Returns exit_code and the last 12000 characters of output.",
                "when": ["Reproduce the issue with a small Python snippet or an existing test.",
                         "Run the relevant pytest selection to verify a fix."],
                "when_not": ["Editing files: changes made inside the container are not kept; use edit_file/apply_patch.",
                             "Reading source code: use read_file/grep, which are faster."],
                "tags": "code,exec,test",
                "argv": [str(TESTBED_TOOL), container, str(workspace)],
                "timeout_sec": 660,
                "max_output_bytes": 16384,
                "pass_args": "env",
                "parameters": {
                    "type": "object",
                    "properties": {"command": {"type": "string", "description": "Shell command, e.g. python -m pytest tests/test_x.py -q"}},
                    "required": ["command"],
                },
            }],
        },
        "session": {"max_turns": 2},
    }


def run_instance(row: dict, settings: dict, work_root: Path) -> dict:
    instance_id = row["instance_id"]
    image = ARM64_IMAGE.format(instance_id=instance_id)
    container = f"neo-swe-{instance_id.lower()}-{int(time.time())}"
    workdir = work_root / instance_id
    workspace = workdir / "testbed"
    workdir.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    result = {"instance_id": instance_id, "model_patch": "", "returncode": None, "error": ""}
    try:
        docker("run", "-d", "--name", container, image, "sleep", "infinity")
        docker("cp", f"{container}:/testbed", str(workdir))
        # .neo/ 是 Neo 会话目录，不能混进补丁。
        exclude = workspace / ".git" / "info" / "exclude"
        exclude.parent.mkdir(parents=True, exist_ok=True)
        with exclude.open("a", encoding="utf-8") as handle:
            handle.write("\n.neo/\n")
        subprocess.run(["git", "-C", str(workspace), "config", "core.fileMode", "false"], check=True)
        config = workdir / "config.json5"
        config.write_text(json.dumps(make_config(settings["base_url"], settings["model"], container,
                                                 workspace, settings["max_rounds"]), indent=2), encoding="utf-8")
        env = dict(os.environ, NEO_API_KEY=settings["api_key"])
        prompt = PROMPT.format(repo=row["repo"], problem_statement=row["problem_statement"])
        try:
            proc = subprocess.run(
                [str(NEO), "-c", str(config), "-j", "--no-render", "-S", "swe", prompt],
                cwd=workspace, env=env, text=True, capture_output=True, timeout=settings["timeout"],
            )
            result["returncode"] = proc.returncode
            result["tool_calls"] = len(re.findall(r"^neo tool: ", proc.stderr, re.M))
            result["stderr_tail"] = proc.stderr[-3000:]
            try:
                result["reply"] = json.loads(proc.stdout)["choices"][0]["message"]["content"][:2000]
            except (json.JSONDecodeError, KeyError, IndexError, TypeError):
                result["reply"] = proc.stdout[-2000:]
        except subprocess.TimeoutExpired:
            result["error"] = f"neo timed out after {settings['timeout']}s"
        subprocess.run(["git", "-C", str(workspace), "add", "-A"], check=True)
        diff = subprocess.run(["git", "-C", str(workspace), "diff", "--cached", "HEAD"],
                              check=True, capture_output=True, text=True, errors="replace")
        result["model_patch"] = diff.stdout
    except subprocess.CalledProcessError as error:
        result["error"] = f"{error.cmd[:3]} failed: {(error.stderr or '')[-500:]}"
    finally:
        docker("rm", "-f", container, check=False)
    result["elapsed_sec"] = round(time.monotonic() - started, 1)
    files = re.findall(r"^diff --git a/(\S+)", result["model_patch"], re.M)
    print(f"DONE {instance_id} rc={result['returncode']} files={files} {result['elapsed_sec']}s {result['error']}",
          flush=True)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description="Run SWE-bench Lite instances through Neo")
    parser.add_argument("--config", default=str(ROOT / "config" / "config.json5"))
    parser.add_argument("--instance-id", action="append", default=[])
    parser.add_argument("--concurrency", type=int, default=2)
    parser.add_argument("--max-rounds", type=int, default=120)
    parser.add_argument("--timeout", type=int, default=1800, help="seconds per Neo run")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    import pandas as pd

    base_url, model, api_key = load_model_settings(Path(args.config).resolve())
    settings = {"base_url": base_url, "model": model, "api_key": api_key,
                "max_rounds": args.max_rounds, "timeout": args.timeout}
    ids = args.instance_id or DEFAULT_IDS
    frame = pd.read_parquet(DATASET)
    rows = [row for row in frame.to_dict("records") if row["instance_id"] in ids]
    if len(rows) != len(ids):
        raise SystemExit(f"unknown instance ids: {sorted(set(ids) - {row['instance_id'] for row in rows})}")

    run_id = f"neo-{int(time.time())}"
    work_root = Path(tempfile.mkdtemp(prefix=f"{run_id}-"))
    started = time.monotonic()
    with ThreadPoolExecutor(max_workers=args.concurrency) as pool:
        predictions = list(pool.map(lambda row: run_instance(row, settings, work_root), rows))

    model_name = f"neo-{model}"
    preds_path = work_root / "predictions.jsonl"
    with preds_path.open("w", encoding="utf-8") as handle:
        for pred in predictions:
            handle.write(json.dumps({"instance_id": pred["instance_id"], "model_name_or_path": model_name,
                                     "model_patch": pred["model_patch"]}) + "\n")
    dataset_path = work_root / "dataset.jsonl"
    with dataset_path.open("w", encoding="utf-8") as handle:
        for row in rows:
            item = {k: (v.tolist() if hasattr(v, "tolist") else v) for k, v in row.items()}
            item["image"] = ARM64_IMAGE.format(instance_id=row["instance_id"])
            handle.write(json.dumps(item, default=str) + "\n")

    report_dir = work_root / "reports"
    report_dir.mkdir()
    harness = subprocess.run(
        [sys.executable, "-m", "swebench.harness.run_evaluation", "-d", str(dataset_path),
         "-p", str(preds_path), "-id", run_id, "--max_workers", str(args.concurrency),
         "--report_dir", str(report_dir)],
        cwd=work_root, text=True, capture_output=True,
    )
    reports = list(report_dir.glob("*.json")) + list(work_root.glob(f"*{run_id}*.json"))
    official = json.loads(reports[0].read_text()) if reports else {}
    resolved = set(official.get("resolved_ids", []))
    report = {
        "benchmark": "swe-bench-lite",
        "images": "epoch-research arm64 (official eval_script)",
        "model": model,
        "run_id": run_id,
        "resolved": len(resolved),
        "total": len(rows),
        "elapsed_sec": round(time.monotonic() - started, 1),
        "official_report": official,
        "harness_returncode": harness.returncode,
        "harness_tail": (harness.stdout + harness.stderr)[-3000:],
        "instances": [{**{k: v for k, v in pred.items() if k != "model_patch"},
                       "resolved": pred["instance_id"] in resolved,
                       "patch_lines": pred["model_patch"].count("\n")} for pred in predictions],
        "work_root": str(work_root),
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"neo-swe-{run_id}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"resolved": len(resolved), "total": len(rows), "report": str(out)}))
    return 0 if len(resolved) == len(rows) else 1


if __name__ == "__main__":
    raise SystemExit(main())
