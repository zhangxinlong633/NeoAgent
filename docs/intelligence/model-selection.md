# 客户模型选型与异构多模型 DAG 落地指南

本文结合 [score-ladder.md](score-ladder.md) 与 [live-benchmarks.md](live-benchmarks.md) 的实测数据，给出不同档位模型的现实世界落点建议，以及可直接在生产环境复用的异构多模型配置模板。

---

## 1. 模型档位与业务场景选型矩阵

| 模型档位 | 典型代表 | 开放能力分 / 等级 | 现实世界最佳落点 | 预期稳定度 | 典型步数 / 耗时 | 推荐 Neo 工程护栏 |
|---------|---------|------------------|----------------|-----------|---------------|------------------|
| **纯工具 / 极弱模型** | 3B 以下或上游降智故障 | `0–9 pts (L0)` | 固定脚本、文件采集、规则核查 | 100%（确定性） | 固定步数 / 毫秒–秒级 | 纯 `type: tool` DAG；Telemetry 自动阻断 L0 进入写决策 |
| **本地端侧轻量档** | 7B–14B 量化（Ollama / LM Studio） | `10–34 pts (L1)` | 文档/日志抽取、模板填空、单步只读查询 | 65–80% | 2–5 步 / 3–12s | `driver: scaffolded` + `tool_mode: compact` + `max_tools_per_turn: 6` |
| **本地中端 / 轻量云端** | `gemma-4-26b-a4b`、32B–70B 开源、Flash、Mini | `35–135 pts (L2–L3)` | 预设多步 SOP、合规审计、DAG 编排、单/三文件常规修改、抗注入预处理 | 有门禁时 80–90% | 4–8 步 / 10–65s | `validate` 校验门禁 + 失败 `escalate_to` 升级 |
| **高性价比工程主力** | `deepseek-chat` (V3)、Sonnet 常规档、Qwen-Coder 旗舰 | `150–350 pts (L3–L4)` | **日常研发主力**：3–6 文件模块开发与 Bug 修复、补单测、编译告警清零、`neo plan` 拆图 | 有界任务 **95–100%** | 3–8 步 / 10–40s | 有界 DAG / 沙箱闭环；无界全仓调研须配步数上限 |
| **旗舰推理 / 架构档** | DeepSeek-R1、Opus/Thinking、Gemini Pro、o3 | `300–1000+ pts (L4–L5)` | 跨模块重构、疑难根因定位、线上事故蒸馏、复杂架构规划 | 85–95%+ | 5–15 步 / 30–180s | 专注 Planner / Reviewer / `escalate_to` 兜底节点 |
| **异构多模型 DAG（推荐）** | 本地 L3 前置 + DeepSeek L4 主力 + 旗舰 L4/L5 兜底 | **综合稳定 L4+** | **生产级可控工程流**：研发自动化、CI 自愈、批量运维、数据流水线、边缘/机器人受控执行 | **质量逼近旗舰，成本为全旗舰 15%–30%** | 可预期、可审计、可回放 | 1 分钟 Telemetry 轮转微探针 + `min_tier` 认知熔断 |

---

## 2. 推荐生产配置模板（本地 L3 + 云端 L4 自动升级）

下面是一份符合 Neo JSON5 规范（顶层键 `capability_matrix`、LLM 节点步骤键 `tools: "on"|"off"`、默认 `shell_enabled: false`）的异构多模型配置，可直接作为客户落地起点：

```json5
{
  default_model: "local_gemma",
  telemetry: {
    enabled: true,
    path: ".neo/telemetry.jsonl",
    ttl_sec: 3600,
    probe_interval_sec: 60,
    ewma_alpha: 0.25,
    hysteresis: 4.0,
  },
  models: {
    local_gemma: {
      provider: "lmstudio",
      base_url: "http://127.0.0.1:1234/v1",
      name: "google/gemma-4-26b-a4b",
      api_key: "lm-studio",
      tier: 3,
      driver: {
        prompt_style: "scaffolded",
        tool_mode: "compact",
        edit_mode: "edit_file",
        max_tools_per_turn: 8,
        context_chars: 32768,
      },
    },
    cloud_deepseek: {
      provider: "deepseek",
      base_url: "https://api.deepseek.com/v1",
      name: "deepseek-chat",
      api_key: "${DEEPSEEK_API_KEY}",
      tier: 4,
      driver: {
        prompt_style: "concise",
        tool_mode: "native",
        edit_mode: "patch",
      },
    },
  },
  capability_matrix: {
    enabled: true,
    root: ".",
    shell_enabled: false,
  },
  dags: [
    {
      name: "safe_bugfix_flow",
      steps: [
        // 1. 报错归因与审计：走零成本本地 L3 模型，配合 JSON 门禁校验
        {
          id: "triage",
          type: "llm",
          tools: "off",
          model: "local_gemma",
          min_tier: 1,
          validate: { json: true },
          prompt: "分析报错日志并输出根因 JSON",
        },
        // 2. 多文件复杂修复：要求 L4 准入，或本地失败时自动 escalate_to 云端 DeepSeek
        {
          id: "fix",
          type: "llm",
          depends_on: ["triage"],
          tools: "on",
          model: "local_gemma",
          min_tier: 4,
          escalate_to: "cloud_deepseek",
          retry_max: 1,
          prompt: "基于 {{steps.triage}} 修复模块缺陷并补充回归单测",
        },
      ],
    },
  ],
}
```

---

## 3. 上线前四步验收清单

1. **先跑基线标定**：`./neo bench --all --no-cache`，确认 `models{}` 池内各模型的真实能力分与 `L0–L5` 等级写入 `.neo/telemetry.jsonl`。
2. **驱动自动调优**：对本地或弱模型执行 `./neo bench --tune-driver`，确定 `concise` 与 `scaffolded` 哪套交互协议得分更高。
3. **健康体检**：执行 `./neo doctor`，确认全部 DAG 的 `requires` 能力与配置策略零报错。
4. **开启影子对比与灰度**：切换新模型前先用 `./neo shadow <dag> --baseline A --candidate B` 做真实任务 A/B 对比，再通过 `neo release` 冻结发布指纹上线。
