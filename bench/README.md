# Real-Task Benchmark 目录（`bench/`）

本目录存放 Neo Agent 的**开放式真实任务能力分（Intelligence Points）**定义与扩展槽位，供 `neo bench` 加载与对照。

## 目录职责

- 定义面向真实世界工程任务的基准梯队（`1 → 10 → 20 → 50 → 100 → 200 → 500 → 1000+` 分，**不设 100 分天花板**）。
- 保证每一分都对应明确、可复现、可确定性验真的真实任务（文件读取、策略审计、真实沙箱工具循环 + 编译运行、DAG 内核校验、`neo plan` 拆图、事故提案验真等），而非脱离业务的合成文字题。
- 为团队提供可扩展的业务实题挂载口：在 `tasks.json5` 中追加 `200 / 500 / 1000+` 分级自定义任务（`verify_cmd` 确定性判分），即可让评分体系随真实业务难度持续向上生长。

## 文件说明

| 文件 | 职责 |
|------|------|
| `README.md` | 本目录契约与评分梯队说明 |
| `tasks.json5` | 真实任务阶梯清单（内置 1–100 分可即时执行任务索引 + 200–1000+ 分可扩展任务槽位） |

## 关联入口

- 出厂参考档案与等级阈值：[config/baseline_reference.json5](../config/baseline_reference.json5)
- 架构与设计规格：[docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md](../docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md)
- 基线执行内核：[src/core/neo_bench.c](../src/core/neo_bench.c)
