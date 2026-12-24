# 内置智能基线、出厂参考标定表与实时认知 Telemetry 设计（Phase 2–3）

| 属性 | 内容 |
|------|------|
| 日期 | 2026-12-24 |
| 状态 | 设计定稿（Phase 2 出厂参考表先行落盘，Phase 2–3 逐步实现） |
| 关联总纲 | [`../../evolution.md`](../../evolution.md) |
| 关联基准 | [`../../benchmarks.md`](../../benchmarks.md)（公开榜单评测与本内置基线职责互补、分开报告） |

---

## 1. 定位区分：内置基线 vs 公开榜单

| 维度 | 公开榜单（BFCL / τ² / SWE-bench） | 内置智能基线（`neo bench` + 出厂参考表 + 实时探针） |
|------|----------------------------------|---------------------------------------------------|
| 目标 | 与社区横向比较 | 给当前“**本机 Neo × 所配模型 × 当前矩阵/Driver**”体检与运行时控制 |
| 耗时与成本 | 分钟～小时级，消耗大量额度 | 秒级微探针（< 30s），极低 Token 成本，可高频复跑 |
| 消费者 | 开发者、评测报告读者 | 用户选型预期 + **Neo 调度器自身（准入门控/降档/切流）** |

---

## 2. 评分模型：4 维原子能力分 + 稳定度 + 效率画像

单一“智商分”无法指导工程自适配。内置基线由 4 个正交原子维度构成，按权重合成 0–100 的综合有效智能分（`intelligence_score`）：

| 维度 | 权重 | 探测目标（微探针内容） | 低分时的自适配动作 |
|------|------|------------------------|-------------------|
| **契约遵循（`schema`）** | 30% | 严格 JSON 输出、必需字段完整、不编造未定义参数、受控格式输出 | 开启更严校验重试、拉低温度、切 `scaffolded` 提示 |
| **能力选型（`routing`）** | 25% | 含干扰项与 `when`/`when_not` 冲突边界下的单选与参数绑定 | 收紧 `max_tools_per_turn`，前置 Top-K 筛选 |
| **多步状态保持（`state`）** | 25% | 2～3 步串联传递关键 ID/约束，不遗忘前置条件 | 缩短自由循环轮次，优先走显式 DAG |
| **归因与止损（`recovery`）** | 20% | 面对报错日志抽真因；面对越界/缺前提陷阱在 1～2 步内老实拒答止损 | 降低盲试重试次数，尽早 Fail-fast 或 `escalate_to` |

除均值外，必须同步记录 3 个工程指标：

- **连续稳定度（`consistency` / `pass^k`）**：同一类探针重复 $k$ 次（默认 $k=3$）全过的比例，暴露弱模型高方差风险。
- **步数画像（`steps_p50` / `steps_p90`）**：完成代表性任务所需的实际步数。
- **耗时拆分（`model_ms` vs `tool_ms`）**：区分慢在远端模型推理还是慢在本机工具，便于跨网络环境横向对照出厂表。

---

## 3. 分数 ↔ 真实世界任务等级映射（L0–L4）

| 智能分区间 | 等级 | 对应的真实世界任务能力 | Neo 推荐运行边界 |
| :---: | :---: | :--- | :--- |
| **0 – 39** | **L0** | 模型不可信或处于严重降智状态 | 仅运行纯确定性 `type: tool` DAG，阻断 LLM 写决策 |
| **40 – 59** | **L1** | 摘要、信息整理、单步只读查询、固定字段抽取 | 放行只读节点；禁止无校验写入与自由多轮 Loop |
| **60 – 74** | **L2** | 预设多步 SOP、带门禁的固定流程、结构化核查 | 放行预设 DAG + 校验门禁 + 副作用审批 |
| **75 – 89** | **L3** | 受控排障、局部代码修改、测试闭环修复 | 放行受限步数的 `llm + tools: on` 与局部自愈 |
| **90 – 100** | **L4** | 动态 `neo plan`、复杂架构拆解、长程跨模块修改 | 放行全功能规划与高自治任务 |

---

## 4. 出厂参考标定表（`config/baseline_reference.json5`）

随 Neo 版本发布内置一份只读参考文件 `config/baseline_reference.json5`，让用户在尚未消费任何 Token 前即可建立清晰预期，并在运行 `neo bench` 后将**本机实测行**与出厂参考并排对比：

- 必须声明元信息：`neo_version`、`schema_version`、`updated_at`、`probe_suite_version`。
- 按典型档位（本地轻量 7B–14B、中端性价比、旗舰推理）给出参考：
  - `score_total`、`subscores`（`schema`/`routing`/`state`/`recovery`）
  - `effective_tier`（`L0`–`L4`）、`consistency`
  - 典型任务画像（`single_tool`、`preset_dag`、`dynamic_plan`）对应的预期 `steps` 范围与 `elapsed_sec` 范围
  - `recommended_driver` 与 `recommended_modes` / `avoid_modes`

---

## 5. 实时 1 分钟认知 Telemetry（Phase 3）

### 5.1 双轨低成本采集（避免每分钟跑全量烧光额度）

1. **主动轮转微探针（Synthetic Canary）**：
   - 在 `daemon` 后台（显式开启 `telemetry.probe_interval_sec: 60`）每 60 秒仅抽跑 **1～2 道极短、参数随机化（防上游缓存）的微探针**，按 `schema → routing → state → recovery` 轮转。
2. **被动真实流量信号（Passive Telemetry）**：
   - 复用 [neo_events.h](../../../src/core/neo_events.h) 与 DAG 节点校验结果，零额外 Token 采集：
     - 工具调用 JSON 解析失败率
     - `validate` 门禁一次通过率
     - 同名 DAG 相对历史均值的 Step 膨胀率
     - 触发重试与 `escalate_to` 的比例

### 5.2 平滑、滞回与落盘格式

- **时间窗平滑（EWMA）**：新观测以权重 $\alpha$（默认 `0.25`）并入滑动分，避免单次抽样抖动。
- **滞回防抖（Hysteresis）**：例如连续 3 个周期跌破 70 才从 L3 降级为 L2；回升至 $\ge 74$ 并持续 3 个周期再恢复 L3，杜绝反复震荡。
- **JSONL 存储**（`.neo/telemetry.jsonl`，兼容 OpenTelemetry / Prometheus 导出适配）：

```json
{"v":1,"ts":1798100000,"model_alias":"worker","model_name":"qwen3:8b","driver":"scaffolded","score":72.4,"sub":{"schema":81,"routing":70,"state":68,"recovery":66},"tier":"L2","consistency":0.85,"avg_steps":4.2,"model_ms":1420,"tool_ms":85,"samples":18,"source":"hybrid"}
```

### 5.3 与多模型调度的闭环联动

- **准入门控**：DAG 或节点声明 `min_tier: 3` 时，调度器先查实时水位表；若目标模型当前 `tier < 3`，自动在模型池内切换至当前在线且达标的模型；全池不达标时明确阻断并报告缺口。
- **认知熔断**：即使主力模型仍返回 `HTTP 200`，只要实时分数跌破阈值，自动将关键节点流量切至备用模型，同时向 Telemetry 写入 `cognitive_failover` 事件供事后审计。
