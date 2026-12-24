# 白盒自我迭代、版本治理（v1→vN）与缺陷闭环设计（Phase 4）

| 属性 | 内容 |
|------|------|
| 日期 | 2026-12-24 |
| 状态 | 架构设计规格（Phase 4 实施依据） |
| 关联总纲 | [`../../evolution.md`](../../evolution.md) |
| 关联机制 | `capabilities/proposed/`、`dags/proposed/`、`dag.record_dir`、`NEO_EVENTS` |

---

## 1. 核心原则：硬底座不变、软模块受控演进、变化对人与 AI 共可读

自我迭代不是“线上直接覆写自己”或“往黑盒记忆里堆隐式文本”，而是把完整的软件工程发布与缺陷管理闭环嵌入 Neo 运行时：

1. **双层隔离**：
   - **硬内核**（`src/` 编译产物 `./neo`）：负责沙箱、Policy、调度、快照与门禁，运行期不可被 Agent 自行修改。
   - **软模块源码层**（`capabilities/`、`dags/`、`rules/`、`config/`、`tests/regression/`）：以可读文本与运行期共生，允许按规范提案、验证、版本化晋升。
2. **白盒可读性**：每一次变化都产出一份同时面向**人类审阅者**与**异构接手 AI**的完整证据链（Diff + Why + Bench Diff + Rollback 锚点），不依赖任何单一模型的私有上下文。

---

## 2. 版本快照模型（Release Bundle：v1 → vN）

从 `v1` 演进到 `vN`，不能只给 C 代码打 tag。一个可复现的 Neo 业务发布包（Release Bundle）由 `release.manifest.json5` 锚定以下制品的哈希与版本：

- `kernel_version` / `git_commit`：硬内核版本
- `capabilities_digest`：已启用能力目录与矩阵契约清单
- `dags_digest`：已启用 DAG 目录清单
- `rules_digest`：`soul` / `bootstrap` / `rules` / `roles` 哈希
- `models_profile`：模型别名、交互 `driver` 与 `min_tier` 门槛（**脱敏，不含 `api_key`**）
- `baseline_snapshot`：发版前通过门禁的 `neo bench` 分数、Step、耗时与回归集通过摘要

任意线上运行记录（`dag.record_dir` / `NEO_EVENTS` / Telemetry）均附带 `release_id`，实现毫秒级问题定位与一键回滚至 `v(N-1)`。

---

## 3. 提案晋升闭环（`proposed/` → 沙箱门禁 → `promote`）

沿用 Neo 既有“提案不热加载”的铁律，建立标准 4 步晋升流：

```text
1. 提案生成（capabilities/proposed/ 或 dags/proposed/）
      │  附带变更说明（why / 关联 run_id / 预期改善维度）
      ▼
2. 沙箱静态与门禁验证（neo verify-proposal）
      │  - JSON5 语法与 Schema 校验
      │  - Policy 边界核查（禁止引入越界路径或隐式开 shell）
      │  - 选型元数据自检（when / when_not / requires / outcome）
      │  - 在隔离临时配置中运行基线微探针 + 关联回归用例
      ▼
3. 变更证据报告（Evidence Card）
      │  对比 vN vs 提案：智能分 Δ、Step Δ、耗时 Δ、安全拒答检查
      ▼
4. 审阅与晋升（neo promote / Git Commit）
         低风险文档/元数据可按策略灰度；写/执行类能力须人工或上位审批；
         晋升后写入版本变更轨迹，支持一键回退
```

---

## 4. 黑匣子缺陷反馈与回归沉淀

当线上执行失败、触发校验打回、降智熔断或用户提交问题反馈时：

1. **自动采集黑匣子快照（`.neo/incidents/<run_id>.json5`）**：
   - 记录 `release_id`、`dag_name`、`failed_step_id`、`model_alias`、`driver`、脱敏输入摘要、确定性校验报错、以及当时最近 5 分钟的实时智能分 Telemetry。
   - **严守安全边界**：默认脱敏，不写入 `api_key` 与敏感文件原文。
2. **分层根因定界**：
   - 区分 **模型瞬时降智 / Driver 不匹配 / 能力契约模糊 / DAG 粒度过粗 / 内核 Bug** 五类根因，避免盲目修改全局 Prompt。
3. **Bad Case 自动蒸馏为永久回归用例**：
   - 通过 Neo 自身的“缺陷蒸馏 DAG”（位于 `dags/dev/`），读取黑匣子快照，生成一条脱敏的最小可复现回归用例落盘至 `tests/regression/`（或 `proposed/` 等待确认）。
   - 修复上线前必须通过该回归用例，确保从 `vN` 起的后续所有版本与新接入模型永不重蹈覆辙。

---

## 5. 上线治理：影子对比与灰度回滚

- **影子模式（Shadow Run）**：新版 DAG、新调优的角色配置或新接入模型，可在不影响生产输出的前提下对同一输入并行跑一份，对比产物 Diff、校验通过率、Step 数与耗时。
- **灰度与熔断回滚**：切换流量后持续观察 1 分钟 Telemetry；若智能分跌穿该 Release 声明的 `min_score` 或错误率异常，自动切回上一版 `Release Bundle` 并生成事故快照。
