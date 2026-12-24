# Neo 工程化演进总纲：面向概率智能的柔性软件工程

| 属性 | 内容 |
|------|------|
| 文档版本 | 1.0 |
| 发布日期 | 2026-12-24 |
| 文档状态 | 演进蓝图（设计指导） |
| 关联架构 | [`architecture.md`](architecture.md)、[`applications.md`](applications.md)、[`benchmarks.md`](benchmarks.md) |
| 实施清单 | [`../todo.md`](../todo.md) |

---

## 1. 行业背景：主流 Coding Agent 的结构性困境

将当前主流 Agent 形态（AI 原生 IDE 如 Cursor/Windsurf、终端原生 CLI 如 Claude Code/Codex CLI/Gemini CLI、全表面编排平台如 Google Antigravity、云端异步代理如 Devin/Copilot Cloud，以及开源 BYOK 与微内核插件框架如 Cline/OpenCode/DeepSeek Harness）放在同一坐标系下审视，可以归纳出 5 个共性困境：

1. **头部封闭，护城河绑死在“模型-Harness 共训”**：商业产品的真正优势往往不在通用循环外壳，而在私有模型针对自家工具格式、补丁原语与上下文压缩的后训练闭环。
2. **Agent 自身能力空心化**：主流“薄壳 ReAct”将规划、状态追踪、代码定位、失败归因与止损几乎全部外包给大模型，运行时本身极少沉淀确定性工程智能。
3. **弱模型断崖式崩盘**：在带反馈的闭环循环中，单步正确率 $p$ 的误差会指数放大。高于临界基线时纠错大于产错（负反馈收敛），低于基线时上下文腐化与盲目重试触发正反馈发散，换上中等或本地轻量模型即失去可用性。
4. **“万物皆插件”的泛化框架难以产出稳定结果**：仅做微内核与全解耦插件总线，解决的是框架扩展性而非系统自身能力问题；默认运行的依然是靠强模型硬扛的通用循环。
5. **缺乏可度量、可预期、可开放复用的工程标杆**：用户接入任意模型时，不知道它能跑出多少智能、大致需要多少步与多少时间、上线后模型静默降智何时发生。

---

## 2. 理论基石：面向概率智能的软件工程扩展

大模型是一种新的**概率计算部件**，但由它组装出的 Agent 本质上依然是**软件产品**，必须接受软件工程体系的抽象、封装、模块整合与全生命周期治理。同时，传统软件工程建立在“确定性函数、二值断言、静态依赖能力”之上，面向概率智能需补充 5 块新基石：

| 扩展支柱 | 传统软件工程 | 面向 Agent 的扩展 |
|----------|--------------|-------------------|
| **路标与坍缩契约** | 类型系统、接口前置/后置条件 | 在无限语义空间中钉下确定性路标（DAG 节点、Policy 沙箱、Schema/测试门禁），路标间放权推理，到路标处坍缩回确定性契约 |
| **统计型基线验证** | 单次 `assert` 二值通过 | 4 维原子能力分（契约遵循 / 工具选型 / 状态传递 / 归因止损）+ 连续稳定度（`pass^k`）+ Step 与耗时画像 |
| **认知可观测性** | 可用性、延迟、错误率（RED/USE） | 实时智能健康度（Live Intelligence Score ↔ 真实任务等级 `L0`–`L4`），主动捕获“HTTP 200 但静默降智” |
| **异构认知调度** | CPU / IO 调度与负载均衡 | 模型交互驱动（Model Driver）、按 DAG 节点/角色动态配脑、降智切流、失败逐级升级（Escalation）与异构复核 |
| **漂移下的发布与闭环** | 源码与二进制版本管理 | 将内核、DAG、能力包、规则、Driver Profile、基线要求打包为版本快照；黑匣子现场快照直接沉淀为永久回归探针 |

### 2.1 五组“路标参数”

把概率系统收敛为“像程序一样输入输出相对可控”，依靠 5 组固定路标参数：

1. **拓扑路标**：DAG 节点与依赖边（`depends_on` / `route` / `loop` / `resume`）。
2. **边界路标**：Capability Matrix、副作用等级（`read`/`write`/`exec`/`network`）、Policy 沙箱与 `dag.approve`。
3. **驱动路标**：Model Interaction Profile（屏蔽不同模型在工具协议、编辑粒度、Prompt 密度、上下文窗口上的差异）。
4. **能力路标**：出厂参考标定表 + 1 分钟实时智能分 Telemetry ↔ `L0`–`L4` 任务级别。
5. **裁判路标**：节点级确定性校验器、编译/单测门禁、失败局部重试/升级与异构模型复核。

---

## 3. 柔性软件形态：源码与运行时共生、白盒自我迭代

当软件工程成功驯服概率智能后，软件不再局限于标准服务器与 PC 的刚性温室，而演进为**柔中带刚的柔性软件**——可按不同风格与能力调配成不同“岗位人员”，拼装为研发、运营或机载机器人任务系统。

其运行时形态不是单一冻死的黑盒二进制，而是**双层共生结构**：

- **不可变硬底座（C99 轻内核）**：克制、可移植、低依赖，守住沙箱、Policy 红线、拓扑调度、状态快照、回滚与基线门禁，**绝不允许运行期随意自改底线**。
- **可读多模块活体（源码/声明与运行时共生）**：`capabilities/`、`dags/`、`rules/`、`config/`、`proposed/` 与基线测试集以可读文本形态随运行时存在。

每一次演化或修复都必须保持**白盒可追溯（人类与其他异构 AI 均可读懂）**：

1. **What（Diff）**：明确落盘到具体模块、DAG 节点、选型元数据或 Driver 参数。
2. **Why（Lineage）**：关联线上黑匣子快照、Telemetry 跌分记录或用户反馈。
3. **Evidence（Bench Diff）**：附改前 `vN` 与改后 `v(N+1)` 在同一基线上的智能分、Step 与耗时对比。
4. **Reversibility（Rollback）**：支持版本化切换、灰度对比与一键回退；且系统知识不锁死在单一模型私有状态中，任意异构 AI 接手皆可读史继任。

---

## 4. Neo Agent 的落地方案与四阶段蓝图

Neo 现行产品三角 **DAG ∥ Capability Matrix ∥ Policy** 与已有机制（`capabilities/proposed/` 不热加载、`dag.approve`、`dag.resume`、`NEO_EVENTS`、`dag.record_dir`、`dags/dev/`）天然契合本路线。

演进严格遵守一条工程纪律：**C99 内核只补最小必要确定性原语；上层的 AI 辅助归因、提案生成与回归验收尽量用 Neo 自己的 `dags/` 与 `capabilities/` 实现。**

| 阶段 | 目标 | 核心交付物 | 状态 | 专项设计文档 |
|------|------|------------|------|--------------|
| **Phase 1** | **多模型池 + Model Driver + DAG 节点门禁升级** | `models` 模型池（兼容单 `model`）、`driver` 交互配置、DAG 步 `model`/`role`/`escalate_to`/`validate`、`roles.<id>.model` | **已交付** | [`superpowers/specs/2026-12-24-multi-model-driver-design.md`](superpowers/specs/2026-12-24-multi-model-driver-design.md) |
| **Phase 2** | **内置微基线 + 出厂参考标定表** | `config/baseline_reference.json5` 出厂标定表、`neo bench` 内置 4 维微探针与本地缓存 | **已交付** | [`superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md`](superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md) |
| **Phase 3** | **实时认知 Telemetry + 动态路由与降智熔断** | `daemon` 轮转微探针 + 被动校验统计 → `.neo/telemetry.jsonl`；`neo telemetry [-j\|--prom]`；DAG 步 `min_tier` 认知熔断切流 | **已交付** | [`superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md`](superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md) |
| **Phase 4** | **白盒自我迭代、v1→vN 发布治理与黑匣子缺陷闭环** | `neo release` 脱敏清单、`neo verify-proposal` / `neo promote` 门禁晋升、`neo shadow` 影子双跑、`.neo/incidents/` 快照与 `dev_distill_incident` DAG | **已交付** | [`superpowers/specs/2026-12-24-whitebox-self-iteration-release-design.md`](superpowers/specs/2026-12-24-whitebox-self-iteration-release-design.md) |

各项具体拆解与验收状态见仓库根 [`../todo.md`](../todo.md)。
