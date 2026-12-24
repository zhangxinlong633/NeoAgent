# TODO

基准测试之后要补的 Neo 能力。默认 Policy 不变：`shell_enabled` 仍关闭，不把搜索和任意抓取默认打开。

## 已完成

- [x] `-S` 会话保留上一轮工具结果摘要，避免跨 turn 丢失付款 ID 这类工具输出。

## 待实现

- [x] `web_search`：按查询词返回标题、链接和摘要。仅当 `capability_matrix.web_search_enabled: true` 时注册。
- [x] `web_fetch`：抓取一个 https 页面正文。仅当 `capability_matrix.web_fetch_enabled: true` 时注册；拒绝非 https、回环和内网地址。
- [x] `read_document`：读取工作区内的 PDF、xlsx、csv 和纯文本，抽出可读文字；图片只报告格式和尺寸，不假装看见图中内容。
- [x] 文档与测试：`docs/tool.md`、配置示例、能力矩阵单测、`make test`。
- [ ] 本机实测 `web_search`：当前环境解析 `html.duckduckgo.com` 超时，搜索请求没有拿到结果页。

## 常用与扩展能力

- [x] 默认装载：`calc`、`json_query`、`file_sha256`、`git_diff_stat`。
- [x] 扩展包 `capabilities/extensions/`：`csv_preview`、`text_diff`。默认不装载，把 `extensions` 加入 `manifest.load` 后重启即可。

## Coding agent 缺口

已有读、改、补丁、检索和结构大纲。还缺不打开 shell 也能完成的文件操作和验证：

- [x] `delete_file` / `copy_file` / `move_file`：只在工作区内操作普通文件，目标已存在则失败。
- [x] `git_diff`：输出指定路径或整个仓库的补丁，不只是统计。
- [x] `run_pytest`：只跑工作区内的相对测试路径，不开放任意命令。
- [x] 文档与测试。

不做全仓索引，也不做多文件补丁界面。`shell_enabled` 仍默认关闭。

## 编码助手方向

- [x] `find_symbol` / `find_references`：按符号找定义和整词引用。
- [x] `apply_diff`：应用 unified diff，失败则不改文件。
- [x] `todo_read` / `todo_write`：多步任务清单。
- [x] `git_blame`、`run_make`：看行归属，并运行一个 make 目标。

## 柔性软件工程化演进（多模型 · 基线 · Telemetry · 白盒自我迭代）

总纲见 [`docs/evolution.md`](docs/evolution.md)；专项设计见 `docs/superpowers/specs/2026-12-24-*.md`。坚持 C99 内核克制、默认 Policy 不放松、`capability_matrix` 唯一注册表。

### Phase 1：多模型池、Model Driver 与 DAG 节点门禁升级

设计稿：[`docs/superpowers/specs/2026-12-24-multi-model-driver-design.md`](docs/superpowers/specs/2026-12-24-multi-model-driver-design.md)

- [x] 顶层 `models` 多模型池与 `default_model`（完全兼容旧键 `model` 与 `NEO_MODEL` / `-m` 别名覆盖）。
- [x] `model_driver_t` 交互驱动配置（`prompt_style`、`tool_mode`、`edit_mode`、`max_tools_per_turn`、`context_chars`）及在 `agent_tools` / 矩阵中的生效逻辑。
- [x] `roles.<name>.model` 角色绑定模型（`--role` 与 DAG `role` 步自动继承模型）。
- [x] DAG `llm` 步支持 `model`、`role`、`min_tier`（L0–L4）、`escalate_to`、`retry.max`（0..3）与 `validate`（`json` / `contains` / `tool`）确定性门禁及失败重试/升级闭环。
- [x] 多模型与门禁升级单测（`tests/test_multi_model.c` 与 `tests/test_dag_multi_model.py` 端到端 mock 校验升级测试）纳入 `make test`。

### Phase 2：内置智能基线与出厂参考标定表

设计稿：[`docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md`](docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md)

- [x] 出厂参考标定表 `config/baseline_reference.json5`（覆盖典型模型档位的智能分、稳定度、典型任务 Step 与耗时预期、推荐 Driver 与适用边界）。
- [x] 内置轻量微探针命令 `neo bench`（测 4 维原子能力：契约遵循 / 能力选型 / 多步状态保持 / 归因止损，输出综合分、`pass^k` 稳定度、Step 与模型耗时，支持 `--ref-only` 与出厂表并排对比）。
- [x] 支持按 `(model_alias, model_name, base_url, driver, runs)` 本地缓存实测基线（`.neo/bench_cache.json`），避免重复消耗 Token。

### Phase 3：实时 1 分钟认知 Telemetry 与动态调度熔断

设计稿：[`docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md`](docs/superpowers/specs/2026-12-24-intelligence-baseline-telemetry-design.md)

- [x] `daemon` 可选轮转微探针（默认关闭，可配 `telemetry.probe_interval_sec: 60`），每次仅抽跑 1 维防缓存短探针，结合 EWMA 与滞回防抖更新实时智能分与 `L0–L4` 等级。
- [x] 被动业务信号融合：DAG LLM 步执行与 `validate` 门禁结果经 EWMA 写入 `.neo/telemetry.jsonl`，并提供 `neo telemetry [-j]` 实时水位查看。
- [x] 动态认知路由与熔断：DAG 步 `min_tier` 优先读取实时水位表，主力模型静默降智时自动切流至模型池内在线达标模型，并记录 `cognitive_failover` 事件。
- [x] Prometheus 文本指标导出适配（`neo telemetry --prom`）。

### Phase 4：白盒自我迭代、v1→vN 发布治理与黑匣子缺陷闭环

设计稿：[`docs/superpowers/specs/2026-12-24-whitebox-self-iteration-release-design.md`](docs/superpowers/specs/2026-12-24-whitebox-self-iteration-release-design.md)

- [x] 版本快照 `release.manifest.json5`（`neo release [--tag TAG] [-o FILE]` 脱敏锚定模型池、实时水位、能力目录、DAG 目录、规则与角色；绝不含 `api_key`）。
- [x] 提案门禁验证与晋升命令（`neo verify-proposal FILE [-j]` / `neo promote FILE [--target-dir DIR] [--reason TEXT] [--force]`）：对 `capabilities/proposed/` 与 `dags/proposed/` 执行语法、Policy 红线、选型元数据与 `requires` 预检，输出 Evidence Card、落盘 `.neo/promotions.jsonl` 追溯链并支持带备份回滚。
- [x] 黑匣子事故快照 `.neo/incidents/inc-*.json5`（DAG 失败时自动采集含 `release_id` 与实时水位的脱敏现场包）与 Neo 自驱动的“缺陷蒸馏”软模块 [`dags/dev/dev_distill_incident.json5`](dags/dev/dev_distill_incident.json5)。
- [x] 影子对比（Shadow Run：`neo shadow DAG --candidate ALIAS [--baseline ALIAS] [-j] [-o FILE]`），透明双跑并输出成败、耗时差、行级 Diff、verdict 门禁退出码与 `.neo/shadow_runs.jsonl` 审计轨迹。
- [x] 全链路闭环补强：Top-K 任务相关性能力预筛（`capability_matrix_tools_json_for_task`）、`plan_materialize_config` 透传多模型/角色/Telemetry/Policy、全链路 `release_id` 关联（`NEO_EVENTS` / `dag.record_dir` / Telemetry）、一键回滚 `neo rollback`、`neo bench --all` 与 `--tune-driver`、`verify-proposal` 深层 DAG 拓扑/模型引用校验，以及 `daemon --socket` 空闲周期微探针。

## 明确不做

- 不为演示默认打开 `shell_enabled`。
- 不做通用浏览器点击，也不做图片 / 音频理解。当前模型链路只收文本。
