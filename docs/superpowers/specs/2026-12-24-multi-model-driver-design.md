# 多模型池、DAG 节点异构路由、Model Driver 与节点门禁设计（Phase 1）

| 属性 | 内容 |
|------|------|
| 日期 | 2026-12-24 |
| 状态 | 设计定稿（Phase 1 实施中） |
| 关联总纲 | [`../../evolution.md`](../../evolution.md) |
| 约束对齐 | 遵循 [`../../../AGENTS.md`](../../../AGENTS.md)：顶层仍用 `capability_matrix`，DAG LLM 步开关仍叫 `tools`，C99 零额外重依赖 |

---

## 1. 目标与非目标

### 目标

1. **解除单模型绑定**：引入顶层 `models` 多模型池与 `default_model`，完全向后兼容既有单 `model` 配置与 `NEO_MODEL` / `NEO_BASE_URL` / `NEO_API_KEY` 环境变量。
2. **引入轻量 Model Driver（模型交互驱动）**：将不同模型的交互习性抽象为少数正交参数，避免用同一套上下文窗口、工具暴露规模与提示词密度硬套强/弱模型。
3. **DAG 节点级异构分工与角色绑定**：`type: "llm"` 节点可显式声明 `model`、`role`、`min_tier` 与 `escalate_to`；`roles.<name>` 也可绑定默认 `model`。
4. **LLM 节点确定性校验门禁与失败升级**：为 `type: "llm"` 节点提供轻量确定性校验（`expect_json`、`expect_contains`、`validator_tool`），未通过时按 `retry.max` 局部重试或自动升级至 `escalate_to` 指定的更强模型，从而在中弱模型上也能拉齐最终交付质量。

### 非目标

- 本期不引入自动调用外部大模型做“路由决策”的额外开销（路由必须是微秒级确定性查表）。
- 本期不修改 `capability_matrix` 的权限边界，不默认开启 `shell_enabled`。
- 实时 1 分钟探针写回 Telemetry 水位表属于 Phase 3；本期先完成静态配置、层级解析、节点门禁与升级骨架，并为 `min_tier` 预留清晰字段与检查点。

---

## 2. 配置契约（JSON5）

### 2.1 多模型池 `models` 与 `default_model`

```json5
{
  // 向后兼容：若只写 model，视为默认模型（别名 "default"）
  default_model: "worker",

  models: {
    worker: {
      provider: "ollama",
      base_url: "http://127.0.0.1:11434/v1",
      name: "qwen3:8b",
      api_key: "",
      max_tokens: 4096,
      temperature: 0.2,
      tier: 2, // 自声明基线档位 L0..L4（Phase 2/3 可由实测 Telemetry 覆盖）
      driver: {
        prompt_style: "scaffolded", // "default" | "concise" | "scaffolded"
        tool_mode: "native",        // "native" | "compact"
        edit_mode: "edit_file",     // "default" | "patch" | "edit_file" | "block"
        max_tools_per_turn: 8,      // 0 = 不限制；>0 时截断/精选送入模型的工具数
        context_chars: 32768,       // 0 = 沿用 capability_matrix.context_chars
      },
    },
    planner: {
      provider: "openrouter",
      base_url: "https://openrouter.ai/api/v1",
      name: "anthropic/claude-sonnet-4",
      api_key: "YOUR_KEY",
      max_tokens: 8192,
      temperature: 0.3,
      tier: 4,
      driver: {
        prompt_style: "concise",
        tool_mode: "native",
        edit_mode: "patch",
        max_tools_per_turn: 0,
        context_chars: 98304,
      },
    },
  },

  roles: {
    architect: {
      description: "负责拆解设计与边界约束",
      model: "planner", // 可选：引用 models 中的别名
      prompt: "只输出清晰的设计约束、接口契约与风险点。",
    },
    coder: {
      description: "负责按契约实现",
      model: "worker",
      prompt: "严格按给定接口修改最小必要代码，不要发散。",
    },
  },
}
```

#### 兼容与优先级规则

1. 若配置了 `models` 且存在 `default_model`：默认运行模型取 `models[default_model]`；若未写 `default_model`，则回退到顶层 `model`（若存在）或 `models` 中的第一项。
2. 若未配置 `models`，仅配置旧键 `model`：完全保持既有行为，零破坏。
3. 命令行 `-m NAME` / 环境变量 `NEO_MODEL`：
   - 若 `NAME` 恰好匹配 `models` 中的某个别名，直接切换为该池内条目（带走其 `base_url`、`api_key`、`driver`）；
   - 否则按既有行为仅覆盖默认模型的 `name` 字段。
4. `roles.<id>.model`：使用 `--role <id>` 或 DAG 步指定 `role` 时，若步骤本身未显式指定 `model`，则优先采用该角色绑定的模型。

---

## 3. Model Driver（模型交互驱动）行为

`model_driver_t` 聚焦 5 个正交旋钮，不按模型名称写硬编码 `if/else`：

| 字段 | 可选值 / 默认值 | 运行时效果 |
|------|-----------------|------------|
| `prompt_style` | `default` / `concise` / `scaffolded`（默认 `default`） | `concise` 面向强推理模型，精简冗余引导；`scaffolded` 面向中弱模型，注入清晰的“单步聚焦、严守契约、遇错止损”脚手架提示 |
| `tool_mode` | `native` / `compact`（默认 `native`） | `compact` 精简发往模型的工具描述长度（缩短长示例/次要说明），降低小上下文模型注意力分散 |
| `edit_mode` | `default` / `patch` / `edit_file` / `block`（默认 `default`） | 在系统提示中明确推荐该模型最稳的编辑原语，减少反复匹配失败 |
| `max_tools_per_turn` | `int >= 0`（默认 `0` 不限） | `>0` 时在 `capability_matrix_tools_json` 暴露上限内按优先级裁剪工具列表，避免弱模型一次面对数十个工具导致选型崩溃 |
| `context_chars` | `int >= 0`（默认 `0` 沿用矩阵配置） | `>0` 时覆盖本模型在 tool loop 中的历史压缩阈值（如本地 8B 模型收紧至 24K–32K） |

---

## 4. DAG 节点异构路由与确定性校验门禁

### 4.1 `dag_step_t` 新增字段（仅限 `type: "llm"`）

```json5
{
  id: "extract",
  type: "llm",
  tools: "off",
  role: "coder",          // 可选：注入对应 roles.<name>.prompt，并可继承其 model
  model: "worker",        // 可选：显式指定 models 中的别名（优先级高于 role.model）
  min_tier: 2,            // 可选：0..4（对应 L0..L4）；低于门槛时告警或按路由策略升级
  escalate_to: "planner", // 可选：执行失败或校验不通过时升级到的模型别名
  retry: { max: 1 },      // 允许 llm 步在开启校验或升级时做有限次局部重试（0..3）
  validate: {
    json: true,           // 可选：要求输出为合法 JSON（自动剥离 ```json 围栏后解析）
    contains: ["status"], // 可选：输出必须包含的关键子串列表（最多 8 项）
    tool: "check_schema", // 可选：调用矩阵内只读校验能力，将本步输出传给 stdin/args 验证
  },
  prompt: "根据上文输出包含 status 字段的 JSON 结论。",
}
```

### 4.2 执行与升级状态机（单节点闭环）

1. **解析目标模型**：`st->model` → `role->model` → `default`；若步骤声明了 `min_tier` 且当前解析模型 `tier < min_tier`：
   - 优先在 `models` 池中寻找满足 `tier >= min_tier`（且同 `escalate_to` 优先）的最低达标模型；
   - 若池内无达标模型，打印明确诊断并拒绝静默降质执行（或在无 `min_tier` 时照常执行）。
2. **执行当前模型**：构造包含 `role->prompt` 与 `driver` 提示词修饰的临时配置视图（不修改全局 `conf`），执行 `llm_chat` 或 `agent_run_with_tools`。
3. **确定性校验（若配置 `validate`）**：
   - `validate.json`：提取正文（兼容 Markdown fenced JSON），用 `yyjson_read` 校验是否为合法 JSON。
   - `validate.contains`：逐项检查必需子串是否全部出现。
   - `validate.tool`：通过 `neo_dispatch_tool` 调用矩阵内校验能力（走 Policy 与沙箱），返回 `ERROR:` 视为校验失败。
4. **失败局部重试与升级（Escalation）**：
   - 校验失败或 LLM 调用失败时，先在当前模型上附带**简短确定性错误原因**重试（最多 `st->retry_max` 次）；
   - 若仍失败且配置了 `st->escalate_to`，自动切换到 `models[escalate_to]`，带上上一轮失败原因再执行一次并重新过校验门禁；
   - 通过则落盘步骤输出、发出事件并继续下游；仍不通过则整步明确失败（保留失败原因与已尝试模型轨迹）。

---

## 5. 验证计划

1. **配置解析单测**：新增 `tests/test_multi_model.c`，覆盖：
   - 仅旧键 `model` 兼容；
   - `models` + `default_model` + `driver` + `tier` 解析与非法值拒绝；
   - `roles.<id>.model` 引用校验（不存在的模型别名报错）；
   - DAG 步 `model` / `role` / `min_tier` / `escalate_to` / `validate` 解析与非法引用校验。
2. **DAG 节点路由、校验与升级测试**：使用本地 mock HTTP 服务（或确定性 stub）测试：
   - 不同 DAG 节点命中不同 `models` 端点与 `driver` 参数；
   - `validate.json` / `validate.contains` 拦截弱模型坏输出；
   - 失败后先局部重试，仍失败则自动 `escalate_to` 强模型并最终通过。
3. **全量回归**：执行 `make test`，确保全部既有 C 单测、CLI 冒烟与 Python 回归零退化。
