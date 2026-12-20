# BFCL v4 与内部规划测试基线（2026-12-20）

| 属性 | 值 |
|------|----|
| 日期 | 2026-12-20 |
| 基准 | BFCL v4 |
| 官方代码 commit | `6ea57973c7a6097fd7c5915698c54c17c5b1b6c8` |
| 模型 | `deepseek-chat` |
| 适配入口 | `tests/test_bench_bfcl.py` / `make test-bench-bfcl` |
| 判分 | 官方 `bfcl_eval.eval_checker.ast_eval.ast_checker` |
| 样本 | BFCL `simple_python`、`multiple`、`parallel` 各 5/10/30 条；内部规划 8 场景 |
| 效力 | 固定版本的小样本工具调用基线；不是 BFCL 完整榜单成绩 |

## BFCL：每类 5 条校准

| 类别 | 通过 / 总数 | 通过率 |
|------|-------------|--------|
| `simple_python` | 5 / 5 | 100% |
| `multiple` | 5 / 5 | 100% |
| `parallel` | 4 / 5 | 80% |
| **合计** | **14 / 15** | **93.3%** |

15 条运行总墙钟时间约 19 秒。Neo 当前机读 `usage` 仍固定为零，因此本次没有可靠的 token 与费用数据。

## BFCL：每类 10 条稳定性和扩展

使用等距采样把每类扩大到 10 条，共 30 条，并在相同固定配置下重复一次：

| 类别 | 第一次 | 第二次 | 两批合并 |
|------|--------|--------|----------|
| `simple_python` | 10 / 10 | 10 / 10 | 20 / 20（100%） |
| `multiple` | 10 / 10 | 9 / 10 | 19 / 20（95%） |
| `parallel` | 9 / 10 | 9 / 10 | 18 / 20（90%） |
| **合计** | **29 / 30（96.7%）** | **28 / 30（93.3%）** | **57 / 60（95%）** |

两批各约 43 秒和 41 秒。即使 `temperature: 0`，`multiple_133` 只在其中一批失败，说明上游采样仍存在少量非确定性；`parallel_44` 两批都失败，属于稳定失败。

## BFCL：每类 30 条扩展

Neo commit `49432d0`，同一固定配置，等距采样每类 30 条，共 90 条，墙钟约 132 秒：

| 类别 | 通过 / 总数 | 通过率 |
|------|-------------|--------|
| `simple_python` | 28 / 30 | 93.3% |
| `multiple` | 29 / 30 | 96.7% |
| `parallel` | 28 / 30 | 93.3% |
| **合计** | **85 / 90** | **94.4%** |

5 条失败均为 `returncode=0`，即 Neo 运行与工具捕获正常，失败来自模型输出与评分约定不符，分两类：

| 失败类型 | 样例 | 现象 |
|----------|------|------|
| 字符串取值不符 | `simple_python_55`、`parallel_89`、`parallel_185` | 把 `human` 写成 `human cell`、`San Francisco` 写成 `San Francisco, CA`、`African Elephants` 写成 `African Elephant`；函数与其余参数正确 |
| 调用次数过多 | `simple_python_234`、`multiple_7` | 前者把“欧洲”拆成东南西北 4 次调用（官方答案为任一 region 的单次调用）；后者额外调用了 `ecological_impact_analyze`（官方答案只要求增长评估） |

报告保存于 `/tmp/neo-bfcl-30x3.json`。

### 修复与复测

把工具参数取值规则抽成共享片段 `NEO_PROMPT_TOOL_ARG_RULE`（`src/core/neo_prompt.h`），单次聊天与 `neo shell` 共用（此前 shell 侧缺失）。新增内容：实体取值照抄用户原词，不追加用户没说的州/国家/类别后缀，保留单复数；只对用户逐项点名的条目拆分调用，不对未点名的 enum 全量展开，不追加请求不需要的函数。规则刻意不引用具体题目。

同配置复测每类 30 条：`simple_python` 28/30、`multiple` 29/30、`parallel` 29/30，合计 **86 / 90（95.6%）**，无新增失败。`parallel_89` 修复。剩余 4 条与官方答案约定冲突，不再针对性调参：

| 样例 | 不修原因 |
|------|----------|
| `parallel_185` | 用户要求 2023 年，官方答案却要求老虎那组省略 `year`（`year: [""]`）；模型取值已正确 |
| `simple_python_55` | 用户原话为 “human cell”，官方只接受 `human` |
| `simple_python_234` | “欧洲”拆成四个方位调用在语义上合理；官方只接受单次调用 |
| `multiple_7` | 问题同时提到增长与生态影响，额外调用合理；官方只接受增长评估 |

复测报告保存于 `/tmp/neo-bfcl-30x3-v2.json`。

## BFCL：每类 50 条

同一配置（含 `NEO_PROMPT_TOOL_ARG_RULE`），共 150 条，墙钟约 243 秒：`simple_python` 48/50、`multiple` 48/50、`parallel` 47/50，合计 **143 / 150（95.3%）**。报告 `/tmp/neo-bfcl-50x3.json`。

7 条失败单独重跑一次，`simple_python_269`、`parallel_32`、`parallel_77` 通过，属于采样波动。稳定失败 4 条：

| 样例 | 原因 |
|------|------|
| `multiple_53` | **适配器环境干扰**：Neo 内置 builtin（`list_dir` 等）与 BFCL 函数一同暴露，模型先调用 `list_dir` 找数据，单轮预算用尽后零调用。当前配置无法关闭 builtin |
| `simple_python_130` | 官方要求省略可选参数 `years`，模型填了 `[0..5]` |
| `multiple_24` | 额外调用了 `chess_club_details.find`；官方只接受路线规划 |
| `parallel_183` | 无人机题需 3 次 `hypot`（官方把三个点直接当向量），模型按位移语义算了 2 段 |与 10 条批次相比，失败形态一致：没有出现函数选错、工具名无效或 schema 转换错误，主要是参数表示约定与“是否拆分/追加调用”的判断。

## 失败样例

### `parallel_100`：并行调用拆分不足

在 15 条校准批中，`parallel_100` 的问题是：

> What are the boiling and melting points of water and iron at sea levels of 0 meters and 1000 meters respectively?

官方 `possible_answer` 包含 4 组调用：

1. water / 0
2. iron / 1000
3. water / 1000
4. iron / 0

DeepSeek 经 Neo 只生成了前两组。官方 scorer 返回 `parallel_function_checker_no_order:wrong_count`。`parallel_149` 等通过样例说明适配器能捕获一轮响应中的多次并行工具调用。

### `parallel_44`：相对日期被规范化

在两次 30 条扩展运行中，`parallel_44` 均失败。用户要求“next Friday”，官方 BFCL 答案要求参数保留 `next Friday`；模型把它规范化成 `2026-12-25`。函数名、城市、类型和 amenities 均正确，失败来自日期表示不符合评分约定。

### `multiple_133`：百分比单位解释

第二次 30 条运行中，`multiple_133` 把 `annual_yield` 写成 `5`，官方答案要求 `0.05`。这与相对日期类似：模型理解了语义，但没有遵守测试约定的参数表示方式。

## 适配器协议校准

最初适配器保留了 Neo 默认多轮工具循环，结果为 13/15。两个失败案例中，模型在工具返回后再次调用工具进行自我修正；这不属于 BFCL FC 单轮评分协议。适配器随后把临时配置的 `max_rounds` 固定为 1，只评分模型第一次 assistant 响应中的工具调用，再跑同一批样本得到 14/15。

校准前后的差异记录在这里，避免把“截掉额外调用”误写成模型能力提升。BFCL 测的是函数选择与参数生成，不测工具真实执行、DAG 拓扑和恢复能力。

## Neo 适配方式

- 官方 BFCL 数据与 AST scorer 首次运行时下载到 `~/.cache/neo-benchmarks/bfcl/<commit>/`，不向仓库提交大型榜单数据。
- 每条用例的函数定义临时转换成 `capability_matrix.commands`；`parameters` 从 Gorilla 类型映射到 JSON Schema。
- 工具执行体是 `bfcl_capture.py`，只记录参数并返回 `ok`，不调用真实外部 API。
- 函数名中的点号临时改为下划线；官方 scorer 使用同一转换规则校验。
- 模型与 API Key 来自本机 Neo 配置/环境变量；API Key 仅通过子进程环境传递，不写入临时配置和报告。

## 解读与下一步

这个结果说明 DeepSeek 在当前 BFCL 基础函数调用样本上，经 Neo 的 OpenAI tools 与命令能力映射能较稳定地给出正确调用。它不能证明：

- 长时间多轮场景中的 Policy 遵守与状态恢复；
- DAG planner 能生成正确的任务拓扑；
- Neo 能在真实仓库里完成代码修改并通过测试；
- 所有 400 + 200 + 200 条类别数据都保持相同通过率。

下一阶段仍应并行推进：

1. 每类 30 条已完成（修复后 86/90）；继续扩到每类 50 条或全量，并增加 live、Multi-Turn 与格式敏感性子集；
2. 接入 τ²-bench 的 airline/retail 工具与 Policy；
3. 使用 Docker 和官方 SWE-bench harness 跑 10 个 Lite/Verified 实例，采集 git diff 后由官方测试判定。本机当前有 Docker CLI，但 daemon 未运行；正式运行前需要先启动 Docker。

`make test-bench-bfcl` 当前会在任一失败样例时返回非零；运行报告保存到 `/tmp/neo-bfcl-<timestamp>.json`，可通过 `--out` 指定固定路径。

## 内部规划套件：8 个场景

`python3 tests/test_plan_live.py` 调用真实模型，只执行 `neo plan`。最新一轮结果：

| 场景 | 结果 | 节点 / 依赖边 | 说明 |
|------|------|---------------|------|
| 简单事实问答 | PASS | 1 / 0 | 最小 LLM 单节点 |
| 跨文件只读审计 | PASS | 3 / 2 | 修复后引用两个真实文件 |
| 单文件测试修复 | PASS | 4 / 3 | 修复后形成检查→修改→验证链 |
| 模糊质量目标 | PASS | 4 / 4 | 两次修复后形成假设、验收和显式拓扑 |
| 跨模块预算贯通 | FAIL | 6 / 5 | 遗漏 `desktop/entities.js` |
| 持久实体调度迁移 | FAIL | 5 / 4 | 遗漏桌面实体路径，低于复杂度下界 |
| 3 步压缩大范围任务 | FAIL | 3 / 2 | 遗漏桌面实体路径，范围仍过于笼统 |
| 每 10 分钟持续监听仓库 | WARN | 6 / 6 | 拓扑已形成，但当前没有跨 run 触发器节点 |

合计 **4 PASS / 1 WARN / 3 FAIL**。相比加入依赖校验前，所有被检查的多步计划都产生了显式依赖边；planner 对契约、模板引用和隐式顺序错误会触发修复。失败集中在大型工程计划的路径覆盖与范围完整性，符合当前“中等复杂任务可用、跨模块长任务仍不足”的判断。

同日（加入 `NEO_PROMPT_TOOL_ARG_RULE` 后）复跑为 **6 PASS / 0 WARN / 2 FAIL**：跨模块预算贯通、3 步压缩大范围任务转为 PASS；`durable_entity_migration` 仍遗漏 `src/core/daemon.c`；`continuous_repository_watch` 三次修复后仍失败（首次输出不是完整 dags JSON，随后缺显式依赖、遗漏 `desktop/README.md` 与 `desktop/test/entities.test.js`）。报告 `/tmp/neo-plan-quality-20261220-140015.json`。

本轮内部规划报告保存于 `/tmp/neo-plan-live-20261220-final.json`；它是诊断数据，不进入公开榜单，也不作为默认 CI 门禁。
