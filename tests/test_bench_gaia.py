#!/usr/bin/env python3
"""GAIA validation adapter for Neo (text subset, unofficial).

Loads the gated GAIA validation split into ~/.cache (never into the repo), keeps questions whose
attachment is absent or a text-like file, runs Neo once per question, and scores with the official
GAIA question_scorer. Neo has no search engine and no image/audio tools, so this is not a
leaderboard-comparable GAIA score.

Requires a Hugging Face token that has accepted the GAIA terms: HF_TOKEN, or `huggingface-cli login`.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import string
import subprocess
import sys
import tempfile
import time
import warnings
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
FETCH_TOOL = ROOT / "tests" / "fixtures" / "bin" / "gaia_fetch.py"
CACHE = Path.home() / ".cache" / "neo-benchmarks" / "gaia"
REPO = "gaia-benchmark/GAIA"
# 纯文本子集：无附件，或附件本身就是文本。图片、音频、PDF、表格另需解析工具，本适配器不跑。
TEXT_SUFFIXES = {".txt", ".csv", ".json", ".jsonld", ".py", ".xml", ".md", ".tsv"}
MULTIMODAL_SUFFIXES = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".mp3", ".wav", ".m4a", ".mp4", ".mov", ".avi"}

PROMPT = """Answer the question below. You may use the file tools on this workspace and fetch_url for https pages.
When you know the answer, reply with exactly one line:
FINAL ANSWER: <answer>
Use a number, a short phrase, or a comma-separated list, matching the question. Do not add extra explanation on that line.

Question:
{question}
{attachment}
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
        raise RuntimeError("GAIA requires configured base_url, model name, and API key")
    return base_url, name, key


# 以下评分函数来自 GAIA 官方 scorer.py（Apache-2.0，gaia-benchmark/leaderboard），去掉未使用的 numpy。
def normalize_number_str(number_str: str) -> float:
    for char in ["$", "%", ","]:
        number_str = number_str.replace(char, "")
    try:
        return float(number_str)
    except ValueError:
        return float("inf")


def split_string(s: str, char_list: list[str] = [",", ";"]) -> list[str]:
    pattern = f"[{''.join(char_list)}]"
    return re.split(pattern, s)


def normalize_str(input_str, remove_punct=True) -> str:
    no_spaces = re.sub(r"\s", "", input_str)
    if remove_punct:
        translator = str.maketrans("", "", string.punctuation)
        return no_spaces.lower().translate(translator)
    return no_spaces.lower()


def question_scorer(model_answer: str, ground_truth: str) -> bool:
    def is_float(element) -> bool:
        try:
            float(element)
            return True
        except ValueError:
            return False

    if model_answer is None:
        model_answer = "None"
    if is_float(ground_truth):
        return normalize_number_str(model_answer) == float(ground_truth)
    if any(char in ground_truth for char in [",", ";"]):
        gt_elems = split_string(ground_truth)
        ma_elems = split_string(model_answer)
        if len(gt_elems) != len(ma_elems):
            warnings.warn("Answer lists have different lengths, returning False.", UserWarning)
            return False
        comparisons = []
        for ma_elem, gt_elem in zip(ma_elems, gt_elems):
            if is_float(gt_elem):
                comparisons.append(normalize_number_str(ma_elem) == float(gt_elem))
            else:
                comparisons.append(
                    normalize_str(ma_elem, remove_punct=False) == normalize_str(gt_elem, remove_punct=False)
                )
        return all(comparisons)
    return normalize_str(model_answer) == normalize_str(ground_truth)


def extract_answer(text: str) -> str:
    matches = re.findall(r"FINAL ANSWER:\s*(.+)", text or "", flags=re.I)
    if matches:
        return matches[-1].strip()
    lines = [line.strip() for line in (text or "").splitlines() if line.strip()]
    return lines[-1] if lines else ""


def hf_token() -> str:
    token = os.environ.get("HF_TOKEN") or os.environ.get("HUGGING_FACE_HUB_TOKEN") or ""
    if token:
        return token
    for path in (Path.home() / ".cache" / "huggingface" / "token", Path.home() / ".huggingface" / "token"):
        if path.exists():
            return path.read_text(encoding="utf-8").strip()
    return ""


def ensure_dataset() -> Path:
    """下载 validation 元数据与附件到缓存。题目与答案不进入仓库。"""
    marker = CACHE / "2023" / "validation" / "metadata.parquet"
    legacy = CACHE / "2023" / "validation" / "metadata.jsonl"
    if marker.exists() or legacy.exists():
        return CACHE
    token = hf_token()
    if not token:
        raise SystemExit(
            "GAIA is gated. Accept the terms at https://huggingface.co/datasets/gaia-benchmark/GAIA "
            "and set HF_TOKEN, or run huggingface-cli login."
        )
    from huggingface_hub import snapshot_download

    CACHE.mkdir(parents=True, exist_ok=True)
    snapshot_download(
        repo_id=REPO,
        repo_type="dataset",
        local_dir=str(CACHE),
        allow_patterns=["2023/validation/*"],
        token=token,
    )
    if not marker.exists() and not legacy.exists():
        raise SystemExit(f"GAIA validation metadata missing under {CACHE}")
    return CACHE


def load_rows(cache: Path) -> list[dict]:
    parquet = cache / "2023" / "validation" / "metadata.parquet"
    jsonl = cache / "2023" / "validation" / "metadata.jsonl"
    if parquet.exists():
        import pandas as pd

        frame = pd.read_parquet(parquet)
        return frame.to_dict("records")
    rows = []
    for line in jsonl.read_text(encoding="utf-8").splitlines():
        if line.strip():
            rows.append(json.loads(line))
    return rows


def is_text_task(row: dict) -> bool:
    name = str(row.get("file_name") or "").strip()
    if not name:
        return True
    suffix = Path(name).suffix.lower()
    if suffix in MULTIMODAL_SUFFIXES:
        return False
    return suffix in TEXT_SUFFIXES


def make_config(base_url: str, model: str, max_rounds: int) -> dict:
    return {
        "model": {"base_url": base_url, "name": model, "max_tokens": 4096, "temperature": 0.0},
        "capability_matrix": {
            "enabled": True,
            "root": ".",
            "shell_enabled": False,
            "universal": False,
            "max_rounds": max_rounds,
            "commands": [{
                "name": "fetch_url",
                "description": "Fetch one https URL and return truncated page text.",
                "when": ["The question needs a public web page and you already know the URL."],
                "when_not": ["Local files: use read_file.", "Non-https URLs."],
                "tags": "web,fetch",
                "argv": [str(FETCH_TOOL)],
                "timeout_sec": 40,
                "max_output_bytes": 240000,
                "pass_args": "env",
                "parameters": {
                    "type": "object",
                    "properties": {"url": {"type": "string", "description": "https URL"}},
                    "required": ["url"],
                },
            }],
        },
        "session": {"max_turns": 2},
    }


def run_task(row: dict, settings: dict, cache: Path, work_root: Path) -> dict:
    task_id = str(row["task_id"])
    workspace = work_root / task_id
    workspace.mkdir(parents=True, exist_ok=True)
    file_name = str(row.get("file_name") or "").strip()
    attachment_note = ""
    if file_name:
        source = cache / "2023" / "validation" / file_name
        if not source.exists():
            source = cache / str(row.get("file_path") or "")
        if source.exists():
            shutil.copy2(source, workspace / Path(file_name).name)
            attachment_note = f"\nAn attachment is in this workspace: {Path(file_name).name}\n"
        else:
            attachment_note = f"\nThe listed attachment {file_name} is missing from the local cache.\n"
    config = workspace / "config.json5"
    config.write_text(json.dumps(make_config(settings["base_url"], settings["model"], settings["max_rounds"])),
                      encoding="utf-8")
    prompt = PROMPT.format(question=row["Question"], attachment=attachment_note)
    env = dict(os.environ, NEO_API_KEY=settings["api_key"])
    started = time.monotonic()
    result = {
        "task_id": task_id,
        "level": int(row["Level"]),
        "passed": False,
        "model_answer": "",
        "error": "",
    }
    try:
        proc = subprocess.run(
            [str(NEO), "-c", str(config), "-j", "--no-render", prompt],
            cwd=workspace, env=env, text=True, capture_output=True, timeout=settings["timeout"],
        )
        result["returncode"] = proc.returncode
        result["tool_calls"] = len(re.findall(r"^neo tool: ", proc.stderr, re.M))
        try:
            reply = json.loads(proc.stdout)["choices"][0]["message"]["content"]
        except (json.JSONDecodeError, KeyError, IndexError, TypeError):
            reply = proc.stdout
        result["model_answer"] = extract_answer(reply or "")
        # 标准答案只用于本地判分，不写进报告。
        result["passed"] = question_scorer(result["model_answer"], str(row["Final answer"]))
    except subprocess.TimeoutExpired:
        result["error"] = f"neo timed out after {settings['timeout']}s"
    result["elapsed_sec"] = round(time.monotonic() - started, 1)
    print(f"{'PASS' if result['passed'] else 'FAIL'} L{result['level']} {task_id} "
          f"tools={result.get('tool_calls')} {result['elapsed_sec']}s {result['error']}", flush=True)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description="Run the GAIA validation text subset through Neo")
    parser.add_argument("--config", default=str(ROOT / "config" / "config.json5"))
    parser.add_argument("--limit", type=int, default=0, help="max tasks after the text filter; 0 = all")
    parser.add_argument("--level", type=int, action="append", default=[])
    parser.add_argument("--concurrency", type=int, default=3)
    parser.add_argument("--max-rounds", type=int, default=30)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    cache = ensure_dataset()
    rows = [row for row in load_rows(cache) if is_text_task(row)]
    if args.level:
        rows = [row for row in rows if int(row["Level"]) in set(args.level)]
    rows.sort(key=lambda row: (int(row["Level"]), str(row["task_id"])))
    if args.limit:
        rows = rows[: args.limit]
    if not rows:
        raise SystemExit("no GAIA text tasks matched the filters")

    base_url, model, api_key = load_model_settings(Path(args.config).resolve())
    settings = {"base_url": base_url, "model": model, "api_key": api_key,
                "max_rounds": args.max_rounds, "timeout": args.timeout}
    work_root = Path(tempfile.mkdtemp(prefix="neo-gaia-"))
    started = time.monotonic()
    with ThreadPoolExecutor(max_workers=args.concurrency) as pool:
        results = list(pool.map(lambda row: run_task(row, settings, cache, work_root), rows))

    by_level = {}
    for row in results:
        bucket = by_level.setdefault(str(row["level"]), {"passed": 0, "total": 0})
        bucket["total"] += 1
        bucket["passed"] += int(row["passed"])
    report = {
        "benchmark": "gaia-validation-text-subset",
        "leaderboard_comparable": False,
        "reason": "text-only subset; Neo has fetch_url but no search engine; validation answers are public",
        "model": model,
        "passed": sum(1 for row in results if row["passed"]),
        "total": len(results),
        "by_level": by_level,
        "elapsed_sec": round(time.monotonic() - started, 1),
        "results": results,
        "work_root": str(work_root),
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"neo-gaia-{int(time.time())}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"passed": report["passed"], "total": report["total"], "by_level": by_level,
                      "report": str(out)}, ensure_ascii=False))
    return 0 if report["passed"] == report["total"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
