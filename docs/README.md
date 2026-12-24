# docs/

面向使用者与协作者的产品文档，以及较长篇幅的设计稿。实现细节以源码与 [`AGENTS.md`](../AGENTS.md) 为准；本目录描述**对外行为**与迁移指引。

## 建议阅读顺序

1. 仓库根 [`README.md`](../README.md) / [`README_zh.md`](../README_zh.md) — 产品一句话、架构图、Features、安装
2. **[`manual.md`](manual.md) — 使用手册（推荐主入口）**
3. [`../example/usage/`](../example/usage/) — 可复制短命令
4. [`examples.md`](examples.md) — 开箱组合、长样例、排错表
5. [`tool.md`](tool.md) / [`dag.md`](dag.md) / [`claw.md`](claw.md) — 子系统细则
6. [`applications.md`](applications.md) / [`architecture.md`](architecture.md) — 场景与目标架构
7. [`evolution.md`](evolution.md) — 工程化演进总纲（柔性软件工程、路标参数、多模型与白盒自我迭代）
8. [`intelligence/`](intelligence/) — **智能能力分与客户选型文档集**（1→1000+ 开放分制与现实任务对照、本机/云端一手实测、异构多模型选型指南）
9. [`evaluations/`](evaluations/) — 阶段性系统评价（按日期归档，定期新增）
10. [`benchmarks.md`](benchmarks.md) — 公开 Agent 基准适配、首批范围、指标与复现规则

## 主要文档

1. `manual.md` — **使用手册**（安装、CLI、会话、JSON 对接、矩阵、DAG、记忆、排错）
2. `examples.md` — 命令行样例与开箱组合
3. `tool.md` — Capability Matrix、commands、MCP、能力目录
4. `dag.md` — DAG、plan/run、目录包
5. `claw.md` — soul / bootstrap / rules / memory
6. `applications.md` — 应用场景与生态位
7. `architecture.md` — 目标架构与实现对照
8. `evolution.md` — 面向概率智能的柔性软件工程与四阶段演进蓝图
9. `migrate-json.md` — YAML → JSON5 迁移
10. `neo-architecture-*.svg` / `.png` / `.webp` — 运行时图：shell、DAG、能力张量、矩阵、Policy、Memory
11. `shell-help.png` / `shell-ls.png` / `shell-builtins.png` / `shell-reply.png` — `neo shell` 样例截图（见 `manual.md` §4.5）
12. `benchmarks.md` — BFCL、τ²-bench、SWE-bench、GAIA 等公开基准的接入说明

## 子目录

1. `intelligence/` — 面向客户的智能能力分体系、每分现实任务对照、一手实测标定与模型选型指南（索引见该目录 `README.md`）
2. `evaluations/` — 阶段性系统评价纪要（`YYYY-MM-DD.md`；索引见该目录 `README.md`）
3. `superpowers/` — 设计规格与实施计划（**不是**日常用户手册）
