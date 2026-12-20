# tests/

单元测试源码、可执行测试目标，以及 CLI 级冒烟脚本。推荐入口：`make test`（单元 + CLI）、`make test-cli`（仅 CLI）。

## 子目录

| 子目录 | 职责 |
|--------|------|
| `fixtures/` | JSON5 配置、能力包、DAG 包、mock MCP 与辅助可执行文件 |
| `prompts/` | 多领域提示词评测（语料 + runner；**不**并入默认 `make test`） |

领域提示词评测：`python3 tests/prompts/runner/run.py --help`；说明见 [`prompts/README.md`](prompts/README.md)。

规划质量评测：`make test-plan-live`（会调用已配置模型，只执行 `neo plan`，不运行 DAG）。它覆盖简单问答、只读跨文件审计、单文件修复、跨模块预算贯通、持久调度迁移、模糊目标、3 步压缩预算和长期仓库监听，并输出结构化报告路径。

公开 Agent 基准的适配器、评分边界与运行规则见 [`../docs/benchmarks.md`](../docs/benchmarks.md)。`make test-bench-bfcl` 已实现，会用官方 BFCL v4 数据和 AST scorer 跑每类 5 条小样本，需要 Python ≥3.10 和可用模型配置；它不进入默认 `make test`。

`make test-bench-tau` 用 `tests/test_bench_tau.py` 跑 τ²-bench airline（默认 test 划分 20 个任务）：Neo 每轮以正常工具循环应答模拟用户，工具经 `tests/fixtures/bin/tau2_bridge.py` 在影子环境执行，再按序重放给官方编排器，由官方 evaluator 判分。它要求 τ²-bench 安装在 `~/.cache/neo-benchmarks/tau2-bench`（或用 `TAU2_PYTHON=` 指向其 virtualenv 的 python）：

```bash
git clone --depth 1 --filter=blob:none --sparse https://github.com/sierra-research/tau2-bench.git ~/.cache/neo-benchmarks/tau2-bench
cd ~/.cache/neo-benchmarks/tau2-bench
git sparse-checkout set --no-cone '/*' '!/*/' '/src/' '/data/tau2/domains/airline/' '/data/tau2/domains/retail/' \
  '/data/tau2/multilingual/en/' '/data/tau2/multilingual/*.json' '/data/tau2/task_subsets/' '/data/tau2/judge_catalog/' '/data/tau2/benchmarks/'
python3.14 -m venv .venv && .venv/bin/pip install --ignore-requires-python -e . audioop-lts
```

模拟用户与 Neo 使用同一模型配置；告知信息按 τ² 原版子串规则判分。retail 中带自然语言断言的任务会调用评审模型；适配器把官方默认的 OpenAI 评审改成与模拟用户相同的模型，因此仍不需要 OpenAI key。`--domain retail` 跑 retail，默认仍是 airline。

`make test-bench-swe` 用 `tests/test_bench_swe.py` 跑 SWE-bench Lite 的 10 个固定实例：每个实例启动镜像、把 `/testbed` 复制到宿主机工作区，Neo 用文件工具改代码，并通过白名单命令 `run_in_testbed`（`tests/fixtures/bin/swe_testbed.py`）在容器内运行测试；最后收集 `git diff`，只由官方 `swebench.harness.run_evaluation` 判分。Apple 芯片上使用 Epoch AI 的 arm64 镜像（`ghcr.io/epoch-research/swe-bench.eval.arm64.<instance_id>`），评测脚本仍为官方 `eval_script`。前置条件：可用 Docker（`DOCKER_HOST` 指向守护进程）、已拉取上述镜像（每个约 0.7–1 GB），以及：

```bash
mkdir -p ~/.cache/neo-benchmarks/swebench && cd ~/.cache/neo-benchmarks/swebench
python3.14 -m venv .venv && .venv/bin/pip install swebench
curl -L -o lite5_test.parquet https://huggingface.co/datasets/SWE-bench/SWE-bench_Lite/resolve/main/data/test-00000-of-00001.parquet
```

该适配器**尚未端到端验证**：2026-12-20 本机网络无法完成镜像拉取，见 [`../docs/evaluations/2026-12-20-benchmarks.md`](../docs/evaluations/2026-12-20-benchmarks.md)。

`make test-bench-swe-local` 用 `tests/test_bench_swe_local.py` 在**不使用 Docker** 的情况下跑 8 个纯 Python 仓库的 Lite 实例（requests、flask、pytest、pylint、seaborn、xarray、sympy、sphinx），结果**不是官方 SWE-bench 成绩**：

- 环境：每个实例在 base_commit 浅克隆，按 SWE-bench 4.x 的环境规格用 uv 建虚拟环境（用 tox 的仓库改为复制一份独立 Python），放在 `~/.cache/neo-benchmarks/swebench/local/<instance_id>/`。
- 工具：Neo 只有文件工具与白名单命令 `run_in_testbed`（`tests/fixtures/bin/swe_local_run.py`，在该虚拟环境中从仓库根执行；`shell_enabled` 保持关闭）。
- 判分：swebench 5.x 的 `eval_script` 改写为本机路径后执行，用官方日志解析器与 `get_eval_report` 判定。
- 环境校验：每个实例先用参考补丁（gold patch）判分并缓存；FAIL_TO_PASS 未全过的实例记为 `env_invalid`，不计入 Neo 成绩；gold 下也失败的 PASS_TO_PASS（如依赖外网的用例）从该实例的判分集合中剔除，并在报告 `p2p_excluded` 中列出。

额外前置条件（在上述 swebench 虚拟环境基础上）：

```bash
cd ~/.cache/neo-benchmarks/swebench
.venv/bin/pip install uv && .venv/bin/uv python install 3.9 3.10
.venv/bin/pip download swebench==4.1.0 --no-deps -d dl && mkdir -p v4 && unzip -q -o dl/swebench-4.1.0-*.whl -d v4
```

`v4/` 只用于读取 4.x 的环境规格（5.x 已改为预构建镜像，不再携带）；两个版本包名相同，适配器在子进程中单独导入。

`make test-bench-gaia` 用 `tests/test_bench_gaia.py` 跑 GAIA validation 的纯文本子集：无附件，或附件为 txt/csv/json/py/xml/md 等文本文件。数据下载到 `~/.cache/neo-benchmarks/gaia`，不进入仓库。Neo 可用文件工具和基准命令 `fetch_url`（`tests/fixtures/bin/gaia_fetch.py`）；`shell_enabled` 保持关闭。判分使用 GAIA 官方 `question_scorer`。该结果**不能**与 GAIA 榜单直接比较：Neo 没有搜索引擎，也不跑图片、音频、PDF 和表格题。数据集受 Hugging Face 门禁保护，需先在 [gaia-benchmark/GAIA](https://huggingface.co/datasets/gaia-benchmark/GAIA) 接受条款，并设置 `HF_TOKEN` 或执行 `huggingface-cli login`。系统 Python 需能读取 parquet（`pandas`）。

`make test` 还会跑 `tests/test_tool_hist_compact.py`：用本地 OpenAI 兼容 mock 强制检查每条 `tool` 消息都能对上先前的 `tool_calls`，防止历史压缩把工具结果切成孤儿消息。`tests/test_session_tool_digest.py` 检查 `-S` 续聊能看到上一轮的工具结果，且这段摘要不会印到屏幕回复里。

编写或修改矩阵 / workflow 相关行为后，应保证本目录测试通过，且勿对 `make test` 盲目管道截断以致误判挂起。
