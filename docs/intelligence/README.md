# Neo Agent 智能能力分与选型参考（`docs/intelligence/`）

本目录面向客户、架构师与一线工程团队，将 Neo Agent 的**开放式真实任务能力分体系（`v3-real-open`）**、**实测标定数据**与**多模型选型落地方案**拆分为独立文档，便于按角色查阅与持续更新。

## 文档导航

| 文档 | 适用读者 | 核心内容 |
|------|---------|---------|
| [`score-ladder.md`](score-ladder.md) | 客户、产品、方案架构师 | 开放式能力分（L0–L5）总览，以及 **1 → 1000+ 每一分对应的现实世界任务对照表** |
| [`software-complexity-guide.md`](software-complexity-guide.md) | 业务负责人、研发总监、客户 | **基于能力分（Points）的软件开发能力与复杂度评估指南**（不同分数能写出什么样的软件、多复杂的系统） |
| [`live-benchmarks.md`](live-benchmarks.md) | 研发、测试、售前技术 | 真实模型一手实测报告（本机 LM Studio vs 云端 API 逐项数据、实测边界与复现命令） |
| [`model-selection.md`](model-selection.md) | 架构师、运维、落地团队 | 6 档模型选型矩阵、成本与质量权衡、异构多模型 DAG 生产配置示例 |

## 关联入口

- 真实任务阶梯清单：[bench/tasks.json5](../../bench/tasks.json5)（说明见 [bench/README.md](../../bench/README.md)）
- 出厂参考配置文件：[config/baseline_reference.json5](../../config/baseline_reference.json5)
- 工程化演进总纲：[docs/evolution.md](../evolution.md)
- 基线与实时 Telemetry 设计规格：[docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md](../superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md)
