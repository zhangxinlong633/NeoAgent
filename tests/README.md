# tests/

单元测试源码、可执行测试目标，以及 CLI 级冒烟脚本。推荐入口：`make test`（单元 + CLI）、`make test-cli`（仅 CLI）。

## 子目录

| 子目录 | 职责 |
|--------|------|
| `fixtures/` | JSON5 配置、能力包、DAG 包、mock MCP 与辅助可执行文件 |
| `prompts/` | 多领域提示词评测（语料 + runner；**不**并入默认 `make test`） |

领域提示词评测：`python3 tests/prompts/runner/run.py --help`；说明见 [`prompts/README.md`](prompts/README.md)。

规划质量评测：`make test-plan-live`（会调用已配置模型，只执行 `neo plan`，不运行 DAG）。它覆盖简单问答、只读跨文件审计、单文件修复、跨模块预算贯通、持久调度迁移、模糊目标、3 步压缩预算和长期仓库监听，并输出结构化报告路径。

公开 Agent 基准的适配器、评分边界与运行规则见 [`../docs/benchmarks.md`](../docs/benchmarks.md)。`make test-bench-bfcl` 已实现，会用官方 BFCL v4 数据和 AST scorer 跑每类 5 条小样本，需要 Python ≥3.10 和可用模型配置；它不进入默认 `make test`。`make test-bench-tau`、`make test-bench-swe` 仍待实施。

编写或修改矩阵 / workflow 相关行为后，应保证本目录测试通过，且勿对 `make test` 盲目管道截断以致误判挂起。
