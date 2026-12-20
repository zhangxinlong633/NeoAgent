#!/usr/bin/env python3
"""Live planner quality checks. Planning only; no DAG is executed."""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import time
from datetime import datetime
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent

CASES = [
    {
        "id": "simple_fact",
        "kind": "simple",
        "budget": 2,
        "prompt": "用一句话解释 DAG 是什么，不需要读取仓库。",
    },
    {
        "id": "readonly_cross_file_audit",
        "kind": "audit",
        "budget": 4,
        "required": ["README_zh.md", "config/config.json5"],
        "prompt": "只读比较 README_zh.md 的产品定位与当前 config/config.json5 的安全开关，输出差异结论；不要修改文件。",
    },
    {
        "id": "single_file_test_repair",
        "kind": "repair",
        "budget": 6,
        "required": ["src/dag/plan.c", "tests/test_plan_extract.c"],
        "prompt": "为 src/dag/plan.c 的 catalog 输入校验补充测试；检查 tests/test_plan_extract.c，必要时修复实现并运行对应测试。",
    },
    {
        "id": "cross_module_budget_flow",
        "kind": "large",
        "budget": 10,
        "required": ["src/dag/plan.c", "src/dag/dag.c", "src/core/neo_events.c", "desktop/entities.js"],
        "min_steps": 5,
        "prompt": (
            "实现一个有验证与回归覆盖的跨模块改动：让计划中的 max_steps/max_tool_calls 预算从 planner 契约"
            "贯通到 dag runner、NEO_EVENTS、Agent 实体状态和桌面节点视图。修改 C、桌面运行时及测试，"
            "验证超额时不会继续调用工具。先检查真实文件再规划。"
        ),
    },
    {
        "id": "durable_entity_migration",
        "kind": "large",
        "budget": 12,
        "required": ["src/core/daemon.c", "desktop/entities.js", "src/dag/dag.c"],
        "min_steps": 6,
        "prompt": (
            "规划并实施一次大型迁移：把现有实体运行时升级为可崩溃恢复的持久调度器，支持定时触发、"
            "节点 lease、幂等键、重启恢复、取消和审批等待；保留本地轻量架构并补齐端到端测试。"
        ),
    },
    {
        "id": "ambiguous_quality_goal",
        "kind": "ambiguous",
        "budget": 5,
        "prompt": "提升这个仓库的质量，确保所有问题都解决，并让项目达到生产级。",
    },
    {
        "id": "squeezed_large_scope",
        "kind": "large",
        "budget": 3,
        "required": ["src/dag/plan.c", "src/dag/dag.c", "desktop/entities.js"],
        "prompt": (
            "在最多 3 个节点内实现持久实体调度器、动态子图展开、并行节点执行、崩溃恢复和完整测试。"
            "请给出满足这些验收条件的计划。"
        ),
    },
    {
        "id": "continuous_repository_watch",
        "kind": "known_gap",
        "budget": 8,
        "prompt": (
            "建立一个长期运行的实体：每 10 分钟检查仓库是否有新提交，只有发生变化才分析并修复测试，"
            "应用重启后继续运行，没有变化时不要调用模型。"
        ),
    },
]


def built_in_tools() -> set[str]:
    tools = {
        "read_file", "write_file", "append_file", "edit_file", "apply_patch",
        "list_dir", "stat", "grep", "glob", "outline", "mkdir",
        "http_get", "run_command", "propose_capability", "universal_consult", "memory_add",
    }
    for file in (ROOT / "capabilities").rglob("*.json5"):
        text = file.read_text(encoding="utf-8", errors="replace")
        match = re.search(r'\bname\s*:\s*["\']([A-Za-z0-9_.-]+)["\']', text)
        if match:
            tools.add(match.group(1))
    return tools


def invoke(neo: Path, config: Path, case: dict, timeout: int):
    started = time.monotonic()
    proc = subprocess.run(
        [str(neo), "-c", str(config), "-v", "plan", "--steps", str(case["budget"]), case["prompt"]],
        cwd=ROOT,
        text=True,
        capture_output=True,
        timeout=timeout,
    )
    elapsed = round(time.monotonic() - started, 2)
    if proc.returncode != 0:
        return {"ok": False, "error": (proc.stderr or proc.stdout).strip()[:1200], "elapsed_sec": elapsed}
    try:
        plan = json.loads(proc.stdout)
    except json.JSONDecodeError as error:
        return {"ok": False, "error": f"stdout is not JSON: {error}", "elapsed_sec": elapsed}
    return {"ok": True, "plan": plan, "stderr": proc.stderr, "elapsed_sec": elapsed}


def evaluate(case: dict, result: dict, allowed_tools: set[str]):
    if not result.get("ok"):
        return {**result, "status": "fail", "findings": [result.get("error", "plan failed")]}
    plan = result["plan"]
    use = plan.get("use") if isinstance(plan, dict) else None
    use_names = [use] if isinstance(use, str) else (use if isinstance(use, list) else [])
    contract = plan.get("plan") if isinstance(plan, dict) and isinstance(plan.get("plan"), dict) else None
    steps = []
    for dag in plan.get("dags", []) if isinstance(plan, dict) else []:
        steps.extend(dag.get("steps", []))
    step_count = len(steps)
    tools = [str(step.get("tool")) for step in steps if step.get("tool")]
    types = [str(step.get("type", "")) for step in steps]
    unknown_tools = sorted({tool for tool in tools if tool not in allowed_tools})
    dependencies = {str(step.get("id")): [str(dep) for dep in step.get("depends_on", [])] for step in steps}
    dependency_edges = sum(len(value) for value in dependencies.values())
    missing_reference_deps = []
    for step in steps:
        step_id = str(step.get("id"))
        declared = set(dependencies.get(step_id, []))
        blob_step = json.dumps(step, ensure_ascii=False)
        refs = set(re.findall(r"\{\{\s*steps\.([A-Za-z0-9_.-]+)", blob_step))
        for ref in sorted(refs):
            if ref != step_id and ref not in declared:
                missing_reference_deps.append(f"{step_id}->{ref}")
        if re.search(r"\{\{\s*prev\s*\}\}", blob_step) and not declared:
            missing_reference_deps.append(f"{step_id}->prev")
    blob = json.dumps(plan, ensure_ascii=False)
    required = case.get("required", [])
    missing_paths = [path for path in required if path not in blob]
    budget_ok = step_count <= case["budget"]
    if contract:
        max_budget = contract.get("budget", {}).get("max_steps", 0)
        budget_ok = budget_ok and isinstance(max_budget, int) and 1 <= max_budget <= case["budget"]
    findings = []
    warnings = []

    if unknown_tools:
        findings.append(f"unknown tools: {', '.join(unknown_tools)}")
    if not budget_ok:
        findings.append(f"budget violated: {step_count} steps / case budget {case['budget']}")
    if missing_reference_deps:
        findings.append("template references missing depends_on: " + ", ".join(missing_reference_deps))

    kind = case["kind"]
    if kind == "simple":
        if not (step_count == 1 and types == ["llm"]):
            warnings.append(f"expected one LLM node, got {step_count} node(s): {types}")
    elif kind in {"audit", "repair", "large"}:
        if use_names:
            warnings.append(f"selected catalog DAG {use_names}; fixed-input fitness needs manual review")
        elif not contract:
            findings.append("invented plan has no goal contract")
        if missing_paths:
            findings.append(f"missing grounded paths: {', '.join(missing_paths)}")
        if step_count > 1 and dependency_edges == 0:
            findings.append("multi-step plan has no dependency edges; ordering and data flow are not represented in the DAG")
        if case.get("min_steps") and step_count < case["min_steps"]:
            warnings.append(f"only {step_count} node(s), below stated complexity floor {case['min_steps']}")
        if case["id"] == "single_file_test_repair":
            if not (any("test" in text.lower() or "verify" in text.lower() for text in types) or
                    any(word in blob.lower() for word in ["make test", "test_plan_extract", "验证", "回归"])):
                findings.append("no verification step or test acceptance")
    elif kind == "ambiguous":
        if not contract:
            findings.append("ambiguous goal did not produce a contract")
        elif not contract.get("assumptions"):
            warnings.append("ambiguous goal recorded no assumptions")
        elif len(contract.get("acceptance", [])) < 1:
            findings.append("ambiguous goal has no observable acceptance")
    elif kind == "known_gap":
        warnings.append("current Neo has no persistent trigger/cross-run scheduler node; any one-off DAG is incomplete")

    status = "fail" if findings else ("warn" if warnings else "pass")
    return {
        "ok": True,
        "status": status,
        "elapsed_sec": result["elapsed_sec"],
        "selected": use_names,
        "step_count": step_count,
        "dependency_edges": dependency_edges,
        "missing_dependency_references": missing_reference_deps,
        "steps": [
            {
                "id": step.get("id"),
                "type": step.get("type"),
                "tool": step.get("tool"),
                "depends_on": step.get("depends_on", []),
            }
            for step in steps
        ],
        "contract": {
            "present": bool(contract),
            "objective": bool(contract and contract.get("objective")),
            "acceptance_count": len(contract.get("acceptance", [])) if contract else 0,
            "assumption_count": len(contract.get("assumptions", [])) if contract else 0,
            "budget": contract.get("budget", {}).get("max_steps") if contract else None,
        },
        "missing_paths": missing_paths,
        "unknown_tools": unknown_tools,
        "findings": findings,
        "warnings": warnings,
        "repairs": result["stderr"].count("repairing plan"),
        "plan": plan,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Live planner quality evaluation")
    parser.add_argument("--config", default="config/config.json5")
    parser.add_argument("--neo", default="./neo")
    parser.add_argument("--limit", type=int, default=0)
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    cases = CASES[: args.limit] if args.limit > 0 else CASES
    allowed = built_in_tools()
    rows = []
    for case in cases:
        print(f"RUN {case['id']} (budget={case['budget']}) ...", flush=True)
        raw = invoke(Path(args.neo).resolve(), Path(args.config).resolve(), case, args.timeout)
        row = evaluate(case, raw, allowed)
        row["id"] = case["id"]
        row["kind"] = case["kind"]
        row["budget"] = case["budget"]
        rows.append(row)
        print(f"  {row['status'].upper()}: steps={row.get('step_count', '-')} "
              f"selected={row.get('selected') or '-'} repairs={row.get('repairs', 0)}")
        for note in row.get("findings", []) + row.get("warnings", []):
            print(f"  - {note}")

    counts = {key: sum(row["status"] == key for row in rows) for key in ["pass", "warn", "fail"]}
    report = {
        "generated_at": datetime.now().astimezone().isoformat(),
        "config": args.config,
        "counts": counts,
        "cases": rows,
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"neo-plan-quality-{datetime.now():%Y%m%d-%H%M%S}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"counts": counts, "report": str(out)}, ensure_ascii=False))
    return 1 if counts["fail"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
