#!/usr/bin/env python3
"""SWE-bench Lite adapter for Neo without Docker (unofficial).

For pure-Python repositories only: each instance gets a shallow checkout at base_commit and a uv
virtualenv built from the SWE-bench 4.x environment specs. Neo edits the checkout with its file tools
plus one allowlisted command (run_in_testbed) that runs inside that virtualenv. The eval script from
swebench 5.x is localized (venv instead of conda, checkout path instead of /testbed) and graded with
the official log parser and swebench.harness.grading.get_eval_report.

Results are NOT official SWE-bench numbers: host OS, Python builds, and unpinned transitive
dependencies differ from the reference images. `--gold` validates each environment by grading the
reference patch first; instances that fail it are reported as env_invalid, not as Neo failures.
Must run with the swebench virtualenv python (tests/README.md).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_bench_swe import load_model_settings  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
RUN_TOOL = ROOT / "tests" / "fixtures" / "bin" / "swe_local_run.py"
CACHE = Path.home() / ".cache" / "neo-benchmarks" / "swebench"
DATASET = CACHE / "lite5_test.parquet"
V4 = CACHE / "v4"
LOCAL = CACHE / "local"
UV = Path(sys.executable).parent / "uv"
# 只选无需编译 C 扩展、且 Python ≥3.9 能装的仓库；django（3.6）、astropy/matplotlib/sklearn（编译）本机不稳。
DEFAULT_IDS = [
    "psf__requests-1963", "pallets__flask-4045", "pytest-dev__pytest-11143",
    "pylint-dev__pylint-5859", "mwaskom__seaborn-2848", "pydata__xarray-3364",
    "sympy__sympy-11400", "sphinx-doc__sphinx-10325",
]

PROMPT = """You are working in a checkout of the {repo} repository (your workspace root).
Resolve the issue below by editing the repository's source code.

- Read and edit files with the file tools (grep, outline, read_file, edit_file, apply_patch).
- Use run_in_testbed to run Python or pytest in the project's virtualenv from the repository root: reproduce the problem first, then verify your fix.
- Do not modify or delete existing tests. Keep the change minimal and focused on the issue.
- When the fix is done and verified, reply with a short summary of the change.

<issue>
{problem_statement}
</issue>
"""

# 4.x 与 5.x 的包都叫 swebench，不能同进程导入；在子进程里把 v4 放到 sys.path 最前面读规格。
SPEC_SCRIPT = r"""
import json, sys
sys.path.insert(0, sys.argv[1])
from swebench.harness.constants import MAP_REPO_VERSION_TO_SPECS
from swebench.harness.test_spec.python import get_requirements
inst = json.load(sys.stdin)
spec = dict(MAP_REPO_VERSION_TO_SPECS[inst["repo"]][inst["version"]])
if spec.get("packages") == "requirements.txt":
    spec["requirements_text"] = get_requirements(inst)
print(json.dumps(spec))
"""


def sh(cmd, cwd=None, env=None, check=True, timeout=None):
    proc = subprocess.run(cmd, cwd=cwd, env=env, text=True, capture_output=True, errors="replace",
                          timeout=timeout, shell=isinstance(cmd, str), executable="/bin/bash" if isinstance(cmd, str) else None)
    if check and proc.returncode != 0:
        raise RuntimeError(f"{cmd if isinstance(cmd, str) else ' '.join(map(str, cmd))[:200]} failed "
                           f"(rc={proc.returncode}): {(proc.stdout + proc.stderr)[-1500:]}")
    return proc


def base_env(row: dict | None = None) -> dict:
    env = dict(os.environ, GIT_PAGER="cat", PAGER="cat", PIP_DISABLE_PIP_VERSION_CHECK="1")
    if row:
        # 浅克隆没有 tag，setuptools_scm 会算出 0.1.devN，触发 pytest 的 minversion 等版本检查；
        # 用数据集的 version 冒充（官方镜像里是完整克隆，版本号同属该系列）。
        env["SETUPTOOLS_SCM_PRETEND_VERSION"] = row["version"] + ".0" * (2 - row["version"].count("."))
    return env


def load_spec(row: dict) -> dict:
    inst = {k: row[k] for k in ("repo", "version", "base_commit", "environment_setup_commit", "instance_id")}
    proc = subprocess.run([sys.executable, "-c", SPEC_SCRIPT, str(V4)], input=json.dumps(inst),
                          text=True, capture_output=True, check=True)
    return json.loads(proc.stdout)


def in_venv(venv: Path, repo: Path, command: str) -> str:
    return f"source {venv}/bin/activate && cd {repo} && {command}"


def localize(command: str) -> str:
    # GNU sed 的 `-i` 在 macOS BSD sed 上需要显式空后缀。
    if sys.platform == "darwin":
        command = re.sub(r"\bsed -i ", "sed -i '' ", command)
    return command


def make_env(spec: dict, venv: Path, env: dict) -> None:
    """建测试环境。默认 uv venv；用 tox 的仓库改为复制一份独立 Python。

    tox-current-env 会把 .tox/<env>/bin/python 软链到当前解释器；venv 解释器靠同目录的 pyvenv.cfg
    认出环境，经软链调用就退回基础 Python、看不到已装的包。独立安装的 Python 与 conda 环境一样不依赖
    pyvenv.cfg，所以对这类仓库复制 uv 管理的 python-build-standalone（可重定位）。
    """
    sh(["rm", "-rf", str(venv)])
    if "tox" not in spec.get("test_cmd", ""):
        sh([str(UV), "venv", "-q", "--seed", "--python", spec["python"], str(venv)], env=env)
        return
    found = sh([str(UV), "python", "find", "--managed-python", spec["python"]], env=env).stdout.strip()
    prefix = Path(found).resolve().parent.parent
    sh(["cp", "-R", str(prefix), str(venv)])
    sh(["rm", "-f", *[str(p) for p in venv.glob("lib/python*/EXTERNALLY-MANAGED")]])
    if not (venv / "bin" / "python").exists():
        (venv / "bin" / "python").symlink_to(f"python{spec['python']}")
    (venv / "bin" / "activate").write_text(f'export PATH="{venv}/bin:$PATH"\nhash -r 2>/dev/null\n',
                                          encoding="utf-8")
    sh([str(venv / "bin" / "python"), "-m", "ensurepip"], env=env)


def prepare(row: dict, log) -> dict:
    """建 checkout + venv；已有 .prepared 标记则只重置工作树。不做：编译型依赖、conda 包名映射。"""
    iid = row["instance_id"]
    work = LOCAL / iid
    repo, venv = work / "repo", work / "venv"
    stamp = work / ".prepared"
    env = base_env(row)
    if stamp.exists():
        reset(repo, row["base_commit"])
        return {"repo": repo, "venv": venv}
    work.mkdir(parents=True, exist_ok=True)
    spec = load_spec(row)
    if not (repo / ".git").exists():
        repo.mkdir(exist_ok=True)
        sh(["git", "init", "-q"], cwd=repo)
        sh(["git", "remote", "add", "origin", f"https://github.com/{row['repo']}.git"], cwd=repo)
    # eval script 会 `git checkout <base_commit> <tests>`，所以必须真的取到这个提交。
    sh(["git", "fetch", "-q", "--depth", "1", "origin", row["base_commit"]], cwd=repo, env=env, timeout=1800)
    sh(["git", "checkout", "-q", "-f", row["base_commit"]], cwd=repo)
    sh(["git", "config", "core.fileMode", "false"], cwd=repo)
    with (repo / ".git" / "info" / "exclude").open("a", encoding="utf-8") as handle:
        handle.write("\n.neo/\n")

    make_env(spec, venv, env)
    # 旧版 sdist（如 PyYAML 5.x）与 Cython 3 不兼容；构建期约束到 cython<3，只影响源码构建。
    # --compile-bytecode 对齐 pip 行为：旧包的无效转义警告在安装时编译掉，不会在 pytest -W error 下炸。
    build_constraints = work / "build-constraints.txt"
    build_constraints.write_text("cython<3\n", encoding="utf-8")
    uv_pip = [str(UV), "pip", "install", "-q", "--python", str(venv / "bin" / "python"),
              "--build-constraint", str(build_constraints), "--compile-bytecode", "--break-system-packages"]
    packages = spec.get("packages", "")
    if packages == "requirements.txt":
        reqs = work / "requirements.txt"
        reqs.write_text(spec["requirements_text"], encoding="utf-8")
        sh(uv_pip + ["-r", str(reqs)], env=env, timeout=1800)
    elif packages and packages != "environment.yml":
        sh(uv_pip + packages.split(), env=env, timeout=1800)
    # environment.yml（xarray）只装 pip_packages：conda 包名与 PyPI 不一一对应，靠 --gold 校验兜底。
    if spec.get("pip_packages"):
        sh(uv_pip + list(spec["pip_packages"]), env=env, timeout=1800)
    for command in spec.get("pre_install", []):
        sh(in_venv(venv, repo, localize(command)), env=env, timeout=1800)
    sh(in_venv(venv, repo, spec["install"]), env=env, timeout=1800)
    # pre_install 改过的文件（如 sphinx 的 tox.ini）要算进基线，否则会被 reset 冲掉或混进补丁。
    sh(["git", "-c", "user.name=swe", "-c", "user.email=swe@local", "commit", "-qam", "local env baseline",
        "--allow-empty"], cwd=repo)
    stamp.write_text(sh(["git", "rev-parse", "HEAD"], cwd=repo).stdout.strip(), encoding="utf-8")
    log(f"PREPARED {iid} python={spec['python']}")
    return {"repo": repo, "venv": venv}


def baseline(repo: Path) -> str:
    return (repo.parent / ".prepared").read_text(encoding="utf-8").strip()


def reset(repo: Path, base_commit: str) -> None:
    head = baseline(repo)
    sh(["git", "reset", "-q", "--hard", head], cwd=repo)
    # 不加 -x：保留 egg-info 等被 .gitignore 的安装产物，否则 editable 安装会失效。
    sh(["git", "clean", "-q", "-fd", "-e", ".neo"], cwd=repo)


def eval_script(row: dict, repo: Path, venv: Path, baseline_commit: str) -> str:
    """把 5.x 的容器 eval script 改成本机：conda→venv、/testbed→checkout、去掉全局 git 配置。"""
    from swebench.harness.utils import make_test_spec

    lines = []
    # 用完整 eval_script（含 `set -uxo pipefail`）：Start/End 标记是 `:` 空命令，只靠 -x 跟踪才进日志。
    for line in make_test_spec(row).eval_script.splitlines():
        if line.startswith("source /opt/miniconda3/bin/activate"):
            lines.append(f"source {venv}/bin/activate")
            continue
        if line.startswith("conda activate") or line.startswith("git config --global"):
            continue
        lines.append(localize(line.replace("/testbed", str(repo))))
    script = "\n".join(lines) + "\n"
    # 本机 checkout 在 base_commit 之上多了一个 baseline 提交（pre_install 改动），diff 以它为准。
    return script.replace(f"git -c core.fileMode=false diff {row['base_commit']}",
                          f"git -c core.fileMode=false diff {baseline_commit}")


def grade(row: dict, patch: str, env_paths: dict, log_path: Path, label: str, exclude=()) -> dict:
    """应用补丁→跑本地化 eval script→官方解析器判分。

    exclude：gold 补丁在本机都跑不过的 PASS_TO_PASS（外网、宿主差异），从判分集合里剔除；
    FAIL_TO_PASS 从不剔除，gold 过不了 F2P 的实例整体记为 env_invalid。
    """
    from swebench.harness.grading import get_eval_report
    from swebench.harness.utils import make_test_spec

    repo, venv = env_paths["repo"], env_paths["venv"]
    reset(repo, row["base_commit"])
    applied = True
    if patch.strip():
        proc = subprocess.run(["git", "apply", "-v", "-"], cwd=repo, input=patch, text=True, capture_output=True)
        if proc.returncode != 0:
            proc = subprocess.run(["patch", "--batch", "--fuzz=5", "-p1"], cwd=repo, input=patch,
                                  text=True, capture_output=True)
        applied = proc.returncode == 0
    if not applied:
        reset(repo, row["base_commit"])
        return {"resolved": False, "patch_applied": False, "label": label}
    script = eval_script(row, repo, venv, baseline(repo))
    started = time.monotonic()
    try:
        # stderr 必须并入 stdout 保持时序，否则测试输出会落到 Start/End 标记之外。
        proc = subprocess.run(["bash", "-c", script], env=base_env(row), stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=1800)
        output = proc.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired as error:
        output = f"{(error.stdout or b'').decode('utf-8', 'replace')}\n>>>>> Tests Timed Out\n"
    log_path.write_text(output, encoding="utf-8")
    prediction = {"instance_id": row["instance_id"], "model_name_or_path": label, "model_patch": patch}
    graded_row = dict(row, PASS_TO_PASS=[t for t in row["PASS_TO_PASS"] if t not in set(exclude)])
    report = get_eval_report(make_test_spec(graded_row), prediction, str(log_path), True)[row["instance_id"]]
    reset(repo, row["base_commit"])
    status = report.get("tests_status", {})
    return {
        "label": label,
        "patch_applied": True,
        "resolved": bool(report.get("resolved")),
        "f2p_failed": status.get("FAIL_TO_PASS", {}).get("failure", []),
        "p2p_failed": status.get("PASS_TO_PASS", {}).get("failure", []),
        "p2p_excluded": list(exclude),
        "eval_sec": round(time.monotonic() - started, 1),
        "log": str(log_path),
    }


def make_config(settings: dict, repo: Path, venv: Path) -> dict:
    return {
        "model": {"base_url": settings["base_url"], "name": settings["model"], "max_tokens": 8192, "temperature": 0.0},
        "capability_matrix": {
            "enabled": True,
            "root": ".",
            "shell_enabled": False,
            "universal": False,
            "max_rounds": settings["max_rounds"],
            **({"context_chars": settings["context_chars"]} if settings.get("context_chars") else {}),
            "commands": [{
                "name": "run_in_testbed",
                "description": "Run one shell command from the repository root with the project's virtualenv "
                               "activated. Returns exit_code and the last 12000 characters of output.",
                "when": ["Reproduce the issue with a small Python snippet or an existing test.",
                         "Run the relevant pytest selection to verify a fix."],
                "when_not": ["Editing files: use edit_file/apply_patch so the change is tracked.",
                             "Reading source code: use read_file/grep, which are faster."],
                "tags": "code,exec,test",
                "argv": [str(RUN_TOOL), str(venv), str(repo)],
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


def run_neo(row: dict, settings: dict, env_paths: dict) -> dict:
    repo, venv = env_paths["repo"], env_paths["venv"]
    work = repo.parent
    reset(repo, row["base_commit"])
    sh(["rm", "-rf", str(repo / ".neo")])
    config = work / "config.json5"
    config.write_text(json.dumps(make_config(settings, repo, venv), indent=2), encoding="utf-8")
    env = dict(base_env(row), NEO_API_KEY=settings["api_key"])
    prompt = PROMPT.format(repo=row["repo"], problem_statement=row["problem_statement"])
    result = {"returncode": None, "error": ""}
    started = time.monotonic()
    try:
        proc = subprocess.run([str(NEO), "-c", str(config), "-j", "--no-render", "-S", "swe", prompt],
                              cwd=repo, env=env, text=True, capture_output=True, timeout=settings["timeout"])
        result["returncode"] = proc.returncode
        result["tool_calls"] = len(re.findall(r"^neo tool: ", proc.stderr, re.M))
        result["stderr_tail"] = proc.stderr[-3000:]
        try:
            result["reply"] = json.loads(proc.stdout)["choices"][0]["message"]["content"][:2000]
        except (json.JSONDecodeError, KeyError, IndexError, TypeError):
            result["reply"] = proc.stdout[-2000:]
    except subprocess.TimeoutExpired:
        result["error"] = f"neo timed out after {settings['timeout']}s"
    sh(["git", "add", "-A"], cwd=repo)
    diff = sh(["git", "diff", "--cached", baseline(repo)], cwd=repo)
    result["model_patch"] = diff.stdout
    result["neo_sec"] = round(time.monotonic() - started, 1)
    sh(["git", "reset", "-q"], cwd=repo)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description="Run SWE-bench Lite instances through Neo locally (unofficial)")
    parser.add_argument("--config", default=str(ROOT / "config" / "config.json5"))
    parser.add_argument("--instance-id", action="append", default=[])
    parser.add_argument("--gold", action="store_true", help="re-grade the reference patch even if a cached result exists")
    parser.add_argument("--no-neo", action="store_true", help="only prepare (and --gold), do not run Neo")
    parser.add_argument("--concurrency", type=int, default=4)
    parser.add_argument("--max-rounds", type=int, default=120)
    parser.add_argument("--timeout", type=int, default=1800, help="seconds per Neo run")
    parser.add_argument("--context-chars", type=int, default=0,
                        help="capability_matrix.context_chars for Neo (0 = Neo default)")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    import pandas as pd

    ids = args.instance_id or DEFAULT_IDS
    frame = pd.read_parquet(DATASET)
    rows = [{k: (v.tolist() if hasattr(v, "tolist") else v) for k, v in row.items()}
            for row in frame.to_dict("records") if row["instance_id"] in ids]
    if len(rows) != len(ids):
        raise SystemExit(f"unknown instance ids: {sorted(set(ids) - {row['instance_id'] for row in rows})}")
    settings = {}
    if not args.no_neo:
        base_url, model, api_key = load_model_settings(Path(args.config).resolve())
        settings = {"base_url": base_url, "model": model, "api_key": api_key,
                    "max_rounds": args.max_rounds, "timeout": args.timeout,
                    "context_chars": args.context_chars}

    run_id = f"neo-local-{int(time.time())}"
    logs = LOCAL / "runs" / run_id
    logs.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()

    def one(row: dict) -> dict:
        iid = row["instance_id"]
        item = {"instance_id": iid}
        try:
            env_paths = prepare(row, lambda msg: print(msg, flush=True))
        except Exception as error:  # noqa: BLE001 — 环境失败按实例记录，不中断整批
            item["env_error"] = str(error)[-1500:]
            print(f"ENV-FAIL {iid}: {str(error)[-300:]}", flush=True)
            return item
        # gold 校验结果按实例缓存；环境重建（删 .prepared）或 --gold 时重跑。
        gold_cache = LOCAL / iid / "gold.json"
        if args.gold or not gold_cache.exists() or gold_cache.stat().st_mtime < (LOCAL / iid / ".prepared").stat().st_mtime:
            gold = grade(row, row["patch"], env_paths, logs / f"{iid}.gold.log", "gold")
            gold_cache.write_text(json.dumps(gold, indent=2), encoding="utf-8")
        item["gold"] = gold = json.loads(gold_cache.read_text(encoding="utf-8"))
        # 有效环境：gold 补丁能应用、F2P 全过，且要么全过、要么只挂了若干 P2P（日志确实被解析到了）。
        exclude = gold.get("p2p_failed", [])
        valid = gold.get("patch_applied") and not gold.get("f2p_failed") and (gold.get("resolved") or exclude)
        if not valid:
            item["env_invalid"] = True
        print(f"GOLD {iid} valid={bool(valid)} p2p_excluded={len(exclude)}", flush=True)
        if not args.no_neo and not item.get("env_invalid"):
            neo = run_neo(row, settings, env_paths)
            item.update({k: v for k, v in neo.items() if k != "model_patch"})
            item["patch_lines"] = neo["model_patch"].count("\n")
            (logs / f"{iid}.patch").write_text(neo["model_patch"], encoding="utf-8")
            item["eval"] = grade(row, neo["model_patch"], env_paths, logs / f"{iid}.neo.log", "neo", exclude)
            item["resolved"] = item["eval"]["resolved"]
            print(f"DONE {iid} resolved={item['resolved']} tools={item.get('tool_calls')} "
                  f"lines={item['patch_lines']} {item['neo_sec']}s {item['error']}", flush=True)
        return item

    # 环境准备走网络且 uv 有全局缓存锁，先串行准备，再并发跑 Neo。
    for row in rows:
        try:
            prepare(row, lambda msg: print(msg, flush=True))
        except Exception:  # noqa: BLE001 — 由 one() 重新记录
            pass
    with ThreadPoolExecutor(max_workers=args.concurrency) as pool:
        items = list(pool.map(one, rows))

    valid = [it for it in items if not it.get("env_error") and not it.get("env_invalid")]
    report = {
        "benchmark": "swe-bench-lite (local, unofficial)",
        "model": settings.get("model", ""),
        "max_rounds": args.max_rounds,
        "context_chars": args.context_chars or "neo default",
        "run_id": run_id,
        "resolved": sum(1 for it in valid if it.get("resolved")),
        "valid_envs": len(valid),
        "total": len(rows),
        "elapsed_sec": round(time.monotonic() - started, 1),
        "instances": items,
        "logs": str(logs),
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"{run_id}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: report[k] for k in ("resolved", "valid_envs", "total")} | {"report": str(out)}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
