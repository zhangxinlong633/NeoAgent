#!/usr/bin/env python3
"""BFCL v4 subset adapter for Neo using the official AST checker.

The model receives BFCL functions through a temporary Capability Matrix. Capture-only
tools record arguments locally; the official BFCL ast_checker performs scoring.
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
import types
import urllib.request
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
CAPTURE_TOOL = ROOT / "tests" / "fixtures" / "bin" / "bfcl_capture.py"
BFCL_COMMIT = "6ea57973c7a6097fd7c5915698c54c17c5b1b6c8"
BFCL_RAW = (
    "https://raw.githubusercontent.com/ShishirPatil/gorilla/"
    f"{BFCL_COMMIT}/berkeley-function-call-leaderboard"
)

CATEGORIES = {
    "simple_python": {"file": "BFCL_v4_simple_python.json", "score_category": "simple_python"},
    "multiple": {"file": "BFCL_v4_multiple.json", "score_category": "multiple"},
    "parallel": {"file": "BFCL_v4_parallel.json", "score_category": "parallel"},
}

OFFICIAL_FILES = [
    "bfcl_eval/__init__.py",
    "bfcl_eval/constants/__init__.py",
    "bfcl_eval/constants/enums.py",
    "bfcl_eval/constants/type_mappings.py",
    "bfcl_eval/eval_checker/__init__.py",
    "bfcl_eval/eval_checker/ast_eval/__init__.py",
    "bfcl_eval/eval_checker/ast_eval/ast_checker.py",
    "bfcl_eval/eval_checker/ast_eval/type_convertor/__init__.py",
    "bfcl_eval/eval_checker/ast_eval/type_convertor/java_type_converter.py",
    "bfcl_eval/eval_checker/ast_eval/type_convertor/js_type_converter.py",
]

TYPE_MAP = {
    "dict": "object",
    "object": "object",
    "tuple": "array",
    "list": "array",
    "ArrayList": "array",
    "Array": "array",
    "float": "number",
    "double": "number",
    "any": "string",
    "Any": "string",
    "String": "string",
}


def config_field(text: str, key: str) -> str:
    match = re.search(r"\b" + re.escape(key) + r"\s*:\s*[\"']([^\"']*)[\"']", text)
    return match.group(1) if match else ""


def load_model_settings(config_path: Path):
    text = config_path.read_text(encoding="utf-8", errors="replace")
    base_url = config_field(text, "base_url")
    name = os.environ.get("NEO_MODEL") or config_field(text, "name")
    key = os.environ.get("NEO_API_KEY") or config_field(text, "api_key")
    if not base_url or not name or not key:
        raise RuntimeError("BFCL requires configured base_url, model name, and API key")
    return base_url, name, key


def ensure_file(path: Path, relative: str):
    if path.exists():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    url = f"{BFCL_RAW}/bfcl_eval/{relative}"
    with urllib.request.urlopen(url, timeout=30) as response:
        path.write_bytes(response.read())


def prepare_bfcl(cache: Path):
    cache.mkdir(parents=True, exist_ok=True)
    for relative in OFFICIAL_FILES:
        ensure_file(cache / "bfcl_eval" / relative[len("bfcl_eval/"):], relative[len("bfcl_eval/"):])
    for category in CATEGORIES.values():
        name = category["file"]
        ensure_file(cache / "bfcl_eval" / "data" / name, f"data/{name}")
        ensure_file(cache / "bfcl_eval" / "data" / "possible_answer" / name, f"data/possible_answer/{name}")
    # The full model registry imports every vendor SDK. AST scoring only needs a config
    # with underscore_to_dot=True for Neo's sanitized BFCL function names.
    fake_config = cache / "bfcl_eval" / "constants" / "model_config.py"
    fake_config.write_text(
        "from dataclasses import dataclass\n"
        "@dataclass\nclass ModelConfig:\n    underscore_to_dot: bool = True\n"
        "MODEL_CONFIG_MAPPING = {'neo/adapter': ModelConfig()}\n",
        encoding="utf-8",
    )


def load_official_checker(cache: Path):
    sys.path.insert(0, str(cache))
    from bfcl_eval.constants.enums import Language  # type: ignore
    from bfcl_eval.eval_checker.ast_eval.ast_checker import ast_checker  # type: ignore

    return ast_checker, Language


def jsonl(path: Path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]


def convert_schema(value):
    if isinstance(value, list):
        return [convert_schema(item) for item in value]
    if not isinstance(value, dict):
        return value
    converted = {}
    for key, item in value.items():
        if key == "type" and isinstance(item, str):
            converted[key] = TYPE_MAP.get(item, item)
        else:
            converted[key] = convert_schema(item)
    return converted


def sanitize_name(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_-]", "_", name)[:64]


def make_config(functions: list[dict], capture_path: Path, base_url: str, model: str) -> dict:
    commands = []
    seen = set()
    for function in functions:
        original = function["name"]
        name = sanitize_name(original)
        if name in seen:
            raise RuntimeError(f"BFCL function name collision after sanitizing: {original}")
        seen.add(name)
        parameters = convert_schema(function.get("parameters", {"type": "object", "properties": {}}))
        commands.append({
            "name": name,
            "description": function.get("description", ""),
            "when": f"Use when the user asks for {original}.",
            "argv": [str(CAPTURE_TOOL), str(capture_path)],
            "timeout_sec": 10,
            "max_output_bytes": 4096,
            "pass_args": "env",
            "parameters": parameters,
        })
    return {
        "model": {
            "base_url": base_url,
            "name": model,
            "max_tokens": 2048,
            "temperature": 0.0,
        },
        "capability_matrix": {
            "enabled": True,
            "root": ".",
            "shell_enabled": False,
            # BFCL function-calling scoring evaluates the model's first assistant response.
            # One tool round records exactly that response and prevents post-tool self-correction.
            "max_rounds": 1,
            "commands": commands,
        },
        "session": {"max_turns": 2},
    }


def sample_indices(total: int, limit: int):
    if limit <= 0 or limit >= total:
        return list(range(total))
    return sorted({round(i * (total - 1) / (limit - 1)) if limit > 1 else 0 for i in range(limit)})


def run_case(case: dict, category: dict, base_url: str, model: str, api_key: str):
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="neo-bfcl-case-") as tmp:
        workspace = Path(tmp) / "workspace"
        workspace.mkdir()
        capture = Path(tmp) / "calls.jsonl"
        config_data = make_config(case["function"], capture, base_url, model)
        config = Path(tmp) / "config.json5"
        config.write_text(json.dumps(config_data, ensure_ascii=False, indent=2), encoding="utf-8")
        messages = case["question"][0]
        question = next((item.get("content", "") for item in reversed(messages) if item.get("role") == "user"), "")
        env = dict(os.environ)
        env["NEO_API_KEY"] = api_key
        env["NEO_LLM_RETRY_BASE_MS"] = "0"
        proc = subprocess.run(
            [str(NEO), "-c", str(config), "-j", "--no-render", "-S", "bfcl", question],
            cwd=workspace,
            env=env,
            text=True,
            capture_output=True,
            timeout=120,
        )
        calls = jsonl(capture) if capture.exists() else []
        model_output = [dict([(call["name"], call["arguments"])]) for call in calls]
        return {
            "model_output": model_output,
            "calls": calls,
            "elapsed_sec": round(time.monotonic() - started, 2),
            "returncode": proc.returncode,
            "stdout": proc.stdout[:2000],
            "stderr": proc.stderr[:2000],
        }


def main() -> int:
    parser = argparse.ArgumentParser(description="Run a BFCL v4 subset through Neo")
    parser.add_argument("--config", default=str(ROOT / "config" / "config.json5"))
    parser.add_argument("--per-category", type=int, default=5)
    parser.add_argument("--category", action="append", choices=list(CATEGORIES), default=[])
    parser.add_argument("--case-id", action="append", default=[], help="Run exact BFCL case id(s)")
    parser.add_argument("--cache", default=str(Path.home() / ".cache" / "neo-benchmarks" / "bfcl" / BFCL_COMMIT))
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    if sys.version_info < (3, 10):
        raise SystemExit("BFCL scorer requires Python >=3.10 (try /opt/homebrew/bin/python3.14)")
    base_url, model, api_key = load_model_settings(Path(args.config).resolve())
    cache = Path(args.cache).expanduser()
    prepare_bfcl(cache)
    ast_checker, Language = load_official_checker(cache)
    selected_categories = args.category or list(CATEGORIES)
    results = []

    for category_name in selected_categories:
        category = CATEGORIES[category_name]
        prompts = jsonl(cache / "bfcl_eval" / "data" / category["file"])
        answers = jsonl(cache / "bfcl_eval" / "data" / "possible_answer" / category["file"])
        if args.case_id:
            indices = [i for i, prompt in enumerate(prompts) if prompt["id"] in args.case_id]
        else:
            indices = sample_indices(len(prompts), args.per_category)
        for index in indices:
            case = prompts[index]
            answer = answers[index]
            print(f"RUN {case['id']} ...", flush=True)
            run = run_case(case, category, base_url, model, api_key)
            try:
                scored = ast_checker(
                    case["function"], run["model_output"], answer["ground_truth"],
                    Language.PYTHON, category["score_category"], "neo_adapter",
                )
            except Exception as error:
                scored = {"valid": False, "error": [f"scorer exception: {type(error).__name__}: {error}"], "error_type": "adapter:scorer_exception"}
            row = {
                "id": case["id"],
                "category": category_name,
                "valid": bool(scored.get("valid")),
                "error": scored.get("error", []),
                "error_type": scored.get("error_type", ""),
                "model_output": run["model_output"],
                "returncode": run["returncode"],
                "elapsed_sec": run["elapsed_sec"],
            }
            if run["returncode"] != 0:
                row["neo_error"] = run["stderr"]
            results.append(row)
            print(f"  {'PASS' if row['valid'] else 'FAIL'} calls={len(row['model_output'])}"
                  f" {'' if row['valid'] else row['error_type']}", flush=True)

    counts = {}
    for category_name in selected_categories:
        rows = [row for row in results if row["category"] == category_name]
        counts[category_name] = {
            "passed": sum(row["valid"] for row in rows),
            "total": len(rows),
        }
    report = {
        "benchmark": "BFCL-v4",
        "bfcl_commit": BFCL_COMMIT,
        "scorer": "official bfcl_eval.eval_checker.ast_eval.ast_checker",
        "model": model,
        "counts": counts,
        "results": results,
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"neo-bfcl-{int(time.time())}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"counts": counts, "report": str(out)}, ensure_ascii=False))
    return 0 if all(item["passed"] == item["total"] for item in counts.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
