# Neo 确定性 DAG Workflow

编排路径主张：**拓扑在配置（JSON5）里声明，LLM 只当 Worker**（不参与「下一步走哪」）。  
自然语言 `./neo "..."` 仍可自由对话；`neo dag run`（或 `neo run <已知名>`）走确定性图。

不引入 Temporal / Airflow；引擎就是 `neo` 进程内的小 DAG runner。  
配置迁移见 [migrate-json.md](migrate-json.md)。使用手册见 [manual.md](manual.md)；命令样例见 [examples.md](examples.md)。

## 节点类型

| type | 角色 |
|------|------|
| `tool` | 确定性 / 本地命令算子 |
| `llm` | LLM Worker（步骤字段 `"tools": "on"|"off"`） |
| `loop` | 按 `over`×`max` 重复（兼容旧写法） |
| `route` | **确定性**路由：多路 `cases`，或二路 `match` → `then` / `else` |

## DAG：`depends_on`

存在任一 `depends_on` 或 `type: route` 时进入 **DAG 模式**（拓扑排序执行）。  
否则保持旧的线性 + loop 行为。

```json5
{
  dags: [
    {
      name: "diamond",
      steps: [
        { id: "a", type: "tool", tool: "count_run" },
        { id: "b", type: "tool", tool: "count_run", depends_on: ["a"] },
        { id: "c", type: "tool", tool: "count_run", depends_on: ["a"] },
        { id: "d", type: "tool", tool: "count_run", depends_on: ["b", "c"] },
      ],
    },
  ],
}
```

就绪节点按配置顺序**串行**执行（轻量；依赖正确即可）。

## 确定性 route

二路（兼容旧写法）：

```json5
{
  id: "branch",
  type: "route",
  depends_on: ["classify"],
  on: "{{steps.classify}}",
  match: "pdf",
  then: ["as_pdf"],
  else: ["as_text"],
}
```

多路 `cases`（有序，**首个**子串命中胜出；无 `match` 或空串为默认臂，最多一个）。当 `cases` 非空时，**忽略**顶层 `match` / `then` / `else`：

```json5
{
  id: "branch",
  type: "route",
  depends_on: ["classify"],
  on: "{{steps.classify}}",
  cases: [
    { match: "pdf", then: ["as_pdf"] },
    { match: "docx", then: ["as_docx"] },
    { then: ["as_other"] },
  ],
}
```

未选中分支会 `skip`；**仅当某步的全部 `depends_on` 都被 skip 时**，该步才连带 skip（route 之后的汇合/总结步在另一侧分支被 skip 时仍可执行）。

## tool 步可选 retry

仅 `type: tool` 可写 `retry.max`（首次失败后的额外尝试次数，钳制到 **0..3**；非 tool 配置报错）：

```json5
{
  id: "flaky",
  type: "tool",
  tool: "flaky_count",
  retry: { max: 1 },
  args: {},
}
```

## tool 步可选 timeout_sec

仅 `type: tool`。正整数秒 **1..600** 时覆盖该次 **command** 墙钟超时；`0` 或缺省不覆盖矩阵 / `commands[].timeout_sec`。超时输出为 `ERROR: timeout`，计入失败，进入上方 `retry.max` 与（若开启）`on_tool_fail.llm`。每次 attempt 重新计时。builtin / MCP **不保证**步级超时生效。

```json5
{
  id: "slow",
  type: "tool",
  tool: "sleep_n",
  timeout_sec: 5,
  retry: { max: 1 },
  args: {},
}
```

## tool 失败自动 LLM 热线（可选）

默认**关闭**。打开后：本地 `retry.max` 耗尽仍失败时，引擎自动问一次模型（无 tools）只答 `RETRY` / `ABORT`；`RETRY` 则用**同一 args** 再跑该 tool。模型不改图、不改参数、不选下一步。

```json5
dag: {
  on_tool_fail: {
    llm: true,
    max_calls: 1, // 每步最多问几次，0..2
  },
},
```

与顶层 `dags: [...]` / `dag_directory` 不同：`dag` 是运行时策略对象。

## 副作用审批、运行记录、续跑

三项都默认**关闭**。打开后仍是单机、单用户：不是多级审批流，也不是 SIEM。

```json5
dag: {
  approve: true,                 // write / exec / network 执行前确认；read 放行
  record_dir: ".neo/runs",       // 每次运行一份 JSONL；禁止 ..
  resume: true,                  // 须同时有 record_dir
},
```

| 键 | 行为 |
|----|------|
| `approve` | 对话 tool loop 与 DAG `type: tool` 共用。终端读一行，`y` / `yes` 才执行。脚本可设 `NEO_APPROVE=1` 显式放行；没有回复则拒绝，并且**不重试** |
| `record_dir` | 每次运行新建 `<目录>/<dag名>-<run_id>-<序号>.jsonl`。每行含 `user`、`dag`、`step`、`capability`、`effect`（`read`/`write`/`exec`/`network`）、`ok`、`ms`。`EXIT:` / `ERROR:` 记为失败。不记录参数和文件正文 |
| `resume` | 同名 DAG 跳过检查点里已成功的步骤，并恢复其文本输出供 `{{prev}}` / `{{steps.id}}` 使用。整图成功后删除检查点。`loop` 只在整段成功后才算完成，中途迭代会整段重跑。带 `route` 的图会按当时的分支标签重新跳过未选支 |

`read` 类 builtin（`read_file`、`list_dir`、`grep`、`stat`）在 `approve: true` 时也不询问。命令、`run_command`、`http_get`、`write_file` 以及 MCP 工具都要确认。

## 运行

```bash
./neo dag run show_time
./neo dag run repo_pulse
./neo dag run workspace_brief
./neo dag run list_overview
./neo -p demo dag run demo_loop
./neo -v dag run show_time   # stderr：步骤 type / tool / status
./scripts/neo-ask --dag diamond
```

常用 catalog 图（需 `dag_directory: "dags"`）：`show_time`、`repo_pulse`、**`workspace_brief`**、`list_overview`、`inspect_path`、`search_context`、`append_memo`。研发文本流：`dev_requirements`、`dev_design`、`dev_implement`、`dev_verify`，通过 `project_read` / `project_write` 将阶段结论写入 `projects/<project>/requirements|design|backlog|implementation|testing`（兼容单项目 `project/` 和常见目录别名）。详见 [`../dags/README.md`](../dags/README.md) 与 [`../dags/dev/README.md`](../dags/dev/README.md)。

### 可观测（stderr）

| 开关 | 行为 |
|------|------|
| 默认 | 整图结束 `neo: run done … status=ok`；**任一步失败**另打 `neo: step end … type=… status=fail` |
| `-v` / `--verbose` | 另打每步 `step start` / `step end`，含 `type=tool tool=…` 或 `type=llm tools=on\|off` |

约定：`type:tool` 走 Capability Matrix 本地能力；`type:llm` 才调用远端模型（完整「计算漂移」仍见架构远期路线图）。

## Plan then Run

| 命令 | 行为 |
|------|------|
| `neo run "task"` | 规划 → 校验 → **执行**（stdout 只有执行结果） |
| `neo plan "task"` | 规划 → 校验（stdout 为 `use` 或 dags **JSON**） |
| `neo dag run NAME` | 跑配置 / `dag_directory` 里已声明的图 |
| `neo run NAME` | 若 NAME 为已加载图名则直接跑图；否则 plan+execute |

### DAG 目录（一图一文件）

```json5
dag_directory: "dags",
```

```
dags/
  manifest.json5          #   load: ["baseline", "workspace", "dev"]；不递归
  baseline/*.json5        # 基础层多步编排示范
  workspace/*.json5       # 工作区旁路助手
  dev/*.json5             # 研发阶段：需求、设计、实现、验证
  edge/                   # 预留；默认不在 load 中
  proposed/               # 预留；默认不加载
```

每个 DAG 文件建议写：`description`、`when`、`when_not`、`requires`、`outcome`（见 AGENTS.md §4.1）。这些字段会出现在 planner 的 catalog listing。场景分层见 [`applications.md`](applications.md) 与 [`dags/README.md`](../dags/README.md)。

### `requires` 预检

`requires` 不只是给 planner 看的元数据。在以下路径会**硬校验**：

| 路径 | 行为 |
|------|------|
| `neo dag run` / `dag_run` | 执行前：每个名须在 Capability Matrix 中存在且 enabled |
| `neo plan` / `neo run` 选型 `{"use":[...]}` | 选中 catalog 图后同样预检（即使只 plan 不执行） |
| `neo plan` / `neo run` 现编 `dags` | `plan_materialize_config` 加载后对图内 `requires` 预检 |

缺失时 stderr 形如：

```text
neo run: DAG 'foo' missing required capability 'bar' (not in Capability Matrix or not enabled)
```

进程非 0 退出，不执行该图。无 `requires` 或空数组则跳过。能力名须与矩阵行 `name` 完全一致（builtin / command / `mcp_*`）。

Planner **优先**输出 `{"use":["catalog_name"]}` 选用目录中的图；没有合适的再现编 `{"dags":[...]}`。执行期仍是确定性 runner。

由 LLM **一次性**选型或生成冻结的 DAG；执行期不重规划。规划增强、动态子图与持续流的实施拆分见 [`superpowers/plans/2026-12-20-dag-planning-todo.md`](superpowers/plans/2026-12-20-dag-planning-todo.md)。

### 默认：目标契约驱动的规划

Planner 在生成图之前获得当前工作区的只读文件名快照，包括 branch、项目入口和相关候选路径；快照不读取文件正文，也不跟随符号链接。模型必须区分已观察事实、用户约束和假设。

规划目标是“满足验收条件的最小 DAG”。`--steps` 现在是步骤预算上限，不是要凑满的节点数：

| 任务 | 规划方式 |
|------|----------|
| 可直接回答的知识 / 问答 | 1 个 `llm` 节点、`tools: "off"` |
| 需要外部事实或复核的问题 | 仅为真实证据与检查增加节点 |
| 简单能力调用 | 1 个允许的 `tool` 节点或精确匹配的 catalog DAG |
| 工程任务 | 按实际需要组合检查、变更、验证与汇报；一个节点能完成就不拆成多个 |

现编计划必须带 `plan` 契约：

```json
{
  "plan": {
    "objective": "可验证目标",
    "constraints": ["只读", "不修改文件"],
    "assumptions": [],
    "acceptance": ["列出 README 与配置的实际差异"],
    "budget": { "max_steps": 3 }
  },
  "dags": [{ "name": "planned", "steps": [] }]
}
```

校验失败的计划不会执行。JSON 无法提取、缺少目标契约、预算超限、catalog 选择与任务输入不匹配、材料化失败时，会把具体错误反馈给 planner 并自动修复；初次规划加重修最多调用 3 次。最终计划写入 `plan_id`、`prompt_version: "goal-driven-v1"`、`schema_version` 和 `parent_plan_id`。

只有 catalog DAG 的完整输入、约束和产出都与任务精确匹配时才能选型；不能仅因“最接近”而使用固定路径的单文件 DAG。规划后执行期拓扑仍冻结。

示例：

```bash
./neo run "用一句话说明 Policy 是什么"             # 通常规划为 1 个 LLM 节点
./neo run --steps 12 "完成这个多阶段工程任务"    # 12 是上限，不会强制生成 12 个节点
./neo plan --steps 3 "比较两份文件并输出差异"
```

配置可选：

```json5
{ plan: { target_steps: 10, catalog_only: false } }
```

优先级：`--steps` > `plan.target_steps` > 默认 10；值仍夹紧到 1..32，但现在表示 `budget.max_steps` 的上限。

### catalog-only（半硬）

默认允许「catalog `use` 优先，否则现编 `dags`」。若希望强制只选型：

| 开关 | 效果 |
|------|------|
| `plan.catalog_only: true` | 仅允许 `{"use":[...]}`；现编 / 能力名降级 invent 均失败 |
| `NEO_PLAN_CATALOG_ONLY=1` | 同左（覆盖配置）；`=0` 强制关闭 |

`-v` / `--verbose` 时 stderr 增加：`plan_path=use` 或 `plan_path=invent`（及当前 `catalog_only` 标志）。

```bash
./neo run "用 echo_args 打出 hello，再让 llm 总结一句"
./neo plan -o /tmp/planned.json5 "列出当前目录再写一句说明"
./neo run -o /tmp/planned.json5 "调用 allowlist 里的脚本做两步流水线"
```

Planner 只能引用配置里已声明的 `tools.commands` 以及 builtin `read_file` / `write_file` / `list_dir`。

（旧写法 `neo plan --run` 已移除，请改用 `neo run`。）

## cron

```text
0 * * * * cd /path/to/neoclaw && ./scripts/neo-ask -p demo --dag demo_loop >>/tmp/neo-cron.log 2>&1
```
