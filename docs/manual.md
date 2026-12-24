# Neo Agent 使用手册

面向使用者的完整操作说明。安装与命令以本仓库现行实现为准；设计愿景见 [`applications.md`](applications.md) / [`architecture.md`](architecture.md)。

- 可复制短命令：[`../example/usage/`](../example/usage/)
- 更长样例与排错：[`examples.md`](examples.md)
- 矩阵 / DAG / Claw 细则：[`tool.md`](tool.md)、[`dag.md`](dag.md)、[`claw.md`](claw.md)

---

## 1. 它是什么

Neo Agent 是面向**明确目标**的可移植 Agent 运行时：在可控边界内完成核查、整理、SOP 运维、仓库旁路执行等一类工作。不是闲聊机器人，也不是最强编码 IDE。

产品三角：

1. **DAG** — 编排怎么走（确定性拓扑）
2. **Capability Matrix** — 能调用什么（白名单能力表）
3. **Policy** — 许不许、贵不贵（shell / HTTPS / 路径沙箱 / 轮次上限等）

LLM 做决策与规划；Memory 在本机留存与召回。当前交付以本机 CLI 为主。

---

## 2. 安装与配置

### 2.1 构建

需要 macOS 或 Linux，以及可达的 OpenAI 兼容大模型 API。

```bash
cd /path/to/neoclaw   # 或 NeoAgent 仓库根
make
cp config/config.json5.example config/config.json5
# 填写 model.api_key / model.name，或 export NEO_API_KEY=...
./neo "你是谁"
```

测试：`make test`（不含可选的 `make test-prompts*`）。

### 2.2 安装到系统

```bash
make install PREFIX="$HOME/.local"     # 装到 /usr/local 需要 sudo
```

装两样东西：

1. `$(PREFIX)/bin/neo` —— 二进制；
2. `$(PREFIX)/share/neo/` —— `capabilities/`、`dags/`、`scripts/`、`rules/`，以及一份示例配置。

装完把这两行加进 shell 启动文件：

```bash
export NEO_HOME="$HOME/.local/share/neo"
```

之后在**任意项目目录**里 `neo "…"` 都能用：

- 配置读 `$NEO_HOME/config/config.json5`（首次由示例生成，记得填 `model.api_key`）；
- 资产（能力目录、DAG、脚本）先在当前目录找，找不到回退到 `$NEO_HOME`，再回退到配置文件所在仓库根 —— 所以配置里写相对名 `capabilities` / `dags` / `./scripts/tools/x.sh` 即可；
- 沙箱 root 仍是**你运行 `neo` 的那个目录**，读写落在你的项目里，不会跑进安装目录。

卸载：`make uninstall PREFIX="$HOME/.local"`。

### 2.3 配置要点

配置为 **JSON5 only**（见 [`migrate-json.md`](migrate-json.md)）。默认路径：`config/config.json5`，也可用 `-c` / `NEO_CONFIG`。

常用顶层键：

1. `model` — `base_url` / `name` / `api_key` / `max_tokens` / `temperature`
2. `capability_matrix` — 能力矩阵（勿再写新配置的顶层 `tools`）
3. `dag_directory` — DAG catalog，如 `"dags"`
4. `session.max_turns` — 会话保留轮数（默认 10）
5. `roles` — 可选，供 `--role` 使用
6. `soul` / `bootstrap` / `rules` / `memory` — Claw 拼装（见 [`claw.md`](claw.md)）

开箱能力包与 DAG 包说明见 [`examples.md`](examples.md)「开箱组合」。

### 2.4 桌面应用

```bash
make
make gui
```

`make gui` 打开本机 Electron 窗口；首次执行会按 `desktop/package-lock.json` 安装桌面依赖。窗口左侧读取当前工作区的 `.neo/sessions/`，可新建、搜索、切换和删除会话；底部支持三种模式：

1. **对话** — 调用 `neo -j -S <session>`，继续完整的工具循环并写回 CLI 会话；
2. **规划** — 调用 `neo plan`，只生成并校验 DAG；
3. **执行** — 调用 `neo run`，优先运行同名 DAG，否则规划后执行。

工作区可通过左下角切换、添加或移除，并可同时保留多个。设置页可保存多套模型档案（base_url、模型名、API Key），并给每个工作区绑定一套档案。密钥只存在本机，界面不回填原文。子进程以当前工作区为目录，Configuration 默认仍取本仓库的 `config/config.json5`；桌面层不另行维护能力表。规划与执行结果不写入聊天会话。桌面端约定、环境变量和测试命令见 [`../desktop/README.md`](../desktop/README.md)。

输入框支持 `@` 搜索并引用工作区文件，回形针可选择原生附件；`/` 可调用 `/plan`、`/run`、`/new`、`/files`、`/changes` 等快捷命令。`CmdOrCtrl+Shift+P` 打开命令面板，`CmdOrCtrl+P` 快速打开文件，`CmdOrCtrl+Shift+G` 在当前窗口右侧查看 Git 改动与 unified diff。文件搜索与附件都限制在当前工作区内，Git 面板只做只读查询。

桌面端还提供 **Agent 实体** 工作台。输入一个目标后，Neo 会把它物化为一个持久实体和一次 DAG run；右侧实时画布根据 `NEO_EVENTS` 显示规划、节点排队/执行/完成/失败、能力调用、耗时和审批，结果保存在当前工作区的 `.neo/entities/`。实体可暂停、继续、停止、批准或拒绝操作，关闭窗口后还能恢复事件与结果。当前动态能力限于执行 planner 已物化的主 DAG，执行中途自动追加子图尚未实现。

---

## 3. 命令行总览

```text
./neo [OPTIONS] "your message"
./neo [OPTIONS] daemon|-D|--daemon [--socket PATH]
./neo [OPTIONS] dag run NAME
./neo [OPTIONS] plan [--steps N] [-o FILE] "task"
./neo [OPTIONS] run NAME|"task" [--steps N] [-o FILE]
./neo [OPTIONS] memory recall|store "…"
```

常用选项：

1. `-c` / `--config` — 配置文件
2. `-C` / `--chdir` — 先切到该目录再运行：沙箱 root 跟着走，配置仍按启动目录解析
3. `-p` / `--profile` — 切换到 `config/profiles/NAME/`
4. `-m` / `--model` — 覆盖模型名
5. `-v` / `-d` — 详细 / 调试（stderr）；**`-D` 是 daemon**，不是 debug
6. `-R` / `--render` — Markdown 渲染（**默认已开**）
7. `--no-render` — 输出原文
8. `-S` / `--session` — 会话 id（可 `a,b` 混合）；省略则用 `default`
9. `-N` / `--session-new` — 归档 `default` 后新开
10. `--session-list` / `--session-clear`
11. `--role NAME` — 本轮角色（需配置 `roles`）
12. `-j` / `--json` — OpenAI `chat.completion` JSON
13. `-o` / `--output` — 聊天写回复/JSON；`plan`/`run` 写规划 DAG
14. `-D` / `--daemon` — 同子命令 `daemon`（stdin 多轮）

诊断与进度在 **stderr**；程序对接请用 stdout 或 `-o` 文件。

### 3.1 分析工作目录之外的仓库

读写类 builtin 只能访问 `capability_matrix.root`（默认是运行 `neo` 的目录）。要分析另一个仓库，用 `-C` 切过去，而不是把仓库搬进来：

```bash
neo -C /Users/me/git/other-repo "用 outline 看下结构，再说明它是什么"
```

`-C` 只改变沙箱根与 `.neo/` 的位置，配置仍按**启动时**的目录解析 —— 所以你在 A 仓库里配好的 `config/config.json5`（含 api_key、能力包）照常生效，只是读写落在 B 仓库。

在 `neo shell` 里也可以直接 `cd /Users/me/git/other-repo`，沙箱根会跟着变。

提示里给出的 `neo -C …` 命令可以原样粘回 `neo shell`：shell 会在**当前进程**里解析出目录与问题，先切过去再继续分析 —— 既不会 fork 一个可能是旧版本的 `neo`，也不会把它当成一句普通中文再问一遍模型。

---

## 4. 对话与会话

Neo 有两套多轮机制。**默认彼此独立**；可选在 daemon 上挂载 `-S` 落盘会话（见下表与 §4.5）。

| | 具名会话 `-S`（chat） | Daemon `-D`（无 `-S`） | Daemon `-D -S id` |
|--|---------------------|------------------------|-------------------|
| 入口 | `./neo [-S id] "…"`（省略 ≡ `-S default`） | `./neo -D` | `./neo -D -S id`（或 `-S a,b`） |
| 存储 | 落盘 `.neo/sessions/<id>.json` | **仅进程内存**；退出即丢 | 启动灌入内存；每轮写回 **第一个** id |
| 跨进程续聊 | 可以 | 不可以 | 可以（经落盘文件） |
| 轮次上限 | `session.max_turns`（默认 10） | 同左（内存 trim） | 同左（内存 + 落盘 trim） |
| 典型场景 | 隔天续聊、脚本多次调用 | 本机 REPL、不关心落盘 | 交互 REPL **且**要可恢复 |

**推荐路径**

1. **脚本 / 非交互可恢复多轮** → `./neo -S id "…"`（或默认 `default`）。
2. **本机 REPL、不在乎落盘** → `./neo -D`。
3. **本机 REPL 且要写回落盘** → `./neo -D -S id`（多 id 时与 chat 相同：按序加载，只写第一个）。

`-N` / `--session-list` / `--session-clear` 不能与 daemon 同用。

### 4.1 单次与续聊

```bash
./neo "用三句话介绍产品三角"
./neo "根据上面继续展开第二点"    # 默认写入会话 default
```

历史文件：`.neo/sessions/default.json`。若该轮调用了工具，落盘的助手正文后面会附上截断后的工具结果摘要，下一轮 `-S` 续聊能看到这些结果。屏幕上打印的仍是模型原回复，不含这段摘要。

### 4.2 新开默认会话

```bash
./neo -N "换个话题"              # 将 default 归档为 YYYYMMDD-HHMMSS，再聊
./neo -N                         # 只归档
```

### 4.3 具名与混合

```bash
./neo -S ship "飞船怎么做"
./neo -S ship,cook "结合两个会话继续"   # 按序注入；本轮只写回第一个 id
./neo --session-list
./neo --session-clear ship
```

### 4.4 同会话角色

配置示例：

```json5
roles: {
  researcher: { prompt: "本轮只做调研，不写终稿。" },
  writer: { prompt: "本轮只写终稿，沿用历史调研。" },
}
```

```bash
./neo -S demo --role researcher "先调研…"
./neo -S demo --role writer "写成短文"
```

落盘 assistant 会带 `[researcher] ` 等前缀。细则设计见 `docs/superpowers/specs/2026-09-12-session-roles-design.md`。

### 4.5 Daemon 多轮

```bash
./neo daemon
./neo -D                    # 同 daemon（注意：-d 是 debug）
./neo -D -S ship            # 挂载落盘会话 ship：启动加载，每轮写回
./neo -D -S a,b             # 按序注入 a+b 历史，只写回 a
./neo --daemon --socket /tmp/neo.sock
./neo --daemon -S ship --socket /tmp/neo.sock
```

无 `-S` 时**仅内存轮次**，进程结束历史消失。带 `-S` 时 stderr 会打印 `neo daemon: session=…`；交互提示符为 `User[id]>`。管道 / `--socket` 仍为无前缀原文。交互输入会打开终端 `IUTF8`，退格按 UTF-8 字符删除（而非按字节）。

开机之后的默认交互壳是 `neo shell`，不是内核。终端里不带参数直接运行 `./neo` 也会进入它。

提示符是当前目录加 `neo%`（家目录收成 `~`）。启动时不印说明，也不印 `session=shell`。说一句要做的事，这一轮就落地一块；没做完的留在会话 `shell` 里，下一句接着做。回复直接出正文：Markdown 会渲染（粗体、编号、行内代码），不显示 `结果` / `总结` 标题，也不显示 `neo>`。模型若仍写出「总结」那一段，显示时整段丢掉。

内建命令在进模型之前处理，输出按列上色。`help` 顶层先展示 10 条常用命令（目录、读取、创建、`commands`、`dags`、`cap`、`build/test`、Shell 与 AI 路由），再展示 5 个彩色下级主题：`help shell`（本地内建）、`help matrix`（Capability Matrix）、`help dag`（DAG）、`help project`（敏捷项目材料）、`help ai`（AI Shell 路由）；`help all` 可展开全部。`commands [过滤] [页码]` 是完整矩阵二级页，每页最多 10 条，例如 `commands project`、`commands git`、`commands read 2`；`dags [过滤] [页码]` 同样每页 10 条并显示下一页命令。`cap <能力名> [JSON参数]` 不经过模型直接调用矩阵能力，但仍执行 Policy、审批和路径沙箱，例如 `cap project_list {}`。`cd` 不带参数回家目录，`cd -` 回到上一处。`history` 写在 `.neo/shell_history`，最多保留 200 条，重启后上下方向键还能翻到。Tab 补全命令和路径；Ctrl-U 清掉当前行，Ctrl-L 清屏，Ctrl-C 取消本行，空行 Ctrl-D 退出。以 `!` 开头的一行交给 `/bin/sh`。

![help](shell-help.png)

![ls](shell-ls.png)

![builtins](shell-builtins.png)

![reply](shell-reply.png)

要把它设成登录壳：

```bash
echo "$(pwd)/neo" | sudo tee -a /etc/shells
chsh -s "$(pwd)/neo"
```

配置仍从当前目录的 `config/config.json5` 读取；登录后若工作目录不是仓库，先设置 `NEO_CONFIG`。

---

## 5. 机读输出（对接程序）

### 5.1 OpenAI `chat.completion` JSON

```bash
./neo -j "用一句话介绍 Neo"
./neo -j "…" | jq -r '.choices[0].message.content'
```

成功时包含：`id`、`object`（`chat.completion`）、`created`、`model`、`choices[0].message.content`、`finish_reason`、`usage`（当前为占位 0）、扩展字段 `neo.session` / `neo.role` / `neo.tools`（本轮工具及关键参数，如 `write_file path=hello.c`）。

本轮调用过工具时，`content` 是这些工具输出按执行顺序拼接的原文，不是模型最后复述的那段话。没有工具调用时，`content` 仍是模型回复。

失败时：

```json
{ "error": { "message": "…", "type": "neo_error", "code": "llm_request_failed", "param": null } }
```

进程 exit 非 0。

### 5.2 写文件

```bash
./neo -o /tmp/reply.txt "原文写入文件，不刷终端"
./neo -j -o /tmp/reply.json "chat.completion JSON 写入文件"
```

`neo plan -o FILE` 仍表示保存**规划 DAG**，与聊天模式按子命令区分。

### 5.3 结构化运行事件（JSONL）

默认关闭。设置 `NEO_EVENTS=1`（或 `true`/`yes`/`on`）后，向 **stderr** 写一行一事件；若设 `NEO_EVENTS_PATH=文件` 则追加到该文件。

```bash
NEO_EVENTS=1 ./neo dag run show_time
NEO_EVENTS=1 NEO_EVENTS_PATH=.neo/events.jsonl ./neo dag run cli_count
```

| 字段 | 含义 |
|------|------|
| `v` | schema 版本（当前 **1**；破坏性改字段再 bump） |
| `ts` | unix 秒 |
| `run_id` | 本进程内关联 id（首次 emit 懒生成，不跨进程） |
| `name` | 事件名 |
| `ok` | `0` / `1` |
| `ms` | 耗时毫秒（未知可为 0） |
| `detail` | 短摘要（截断并 JSON 转义） |

事件名：`session_start`、`tool_call`、`tool_result`、`dag_step`、`llm_done`、`error`。`-v` 仍是人类可读步骤日志，可与事件流同时开。

### 5.4 审批、运行记录与续跑

与 `NEO_EVENTS` 分开，由顶层 `dag` 控制，默认关：

```json5
dag: {
  approve: true,
  record_dir: ".neo/runs",
  resume: true,
},
```

`approve` 在写文件、执行命令、访问网络前要求确认。`record_dir` 为每次 DAG 运行留一份 JSONL。`resume` 在失败后跳过已经成功的步骤。字段说明与边界见 [`dag.md`](dag.md)。仍缺的企业审计总线、连接器市场与编码席位见 [`architecture.md`](architecture.md) §8.2。

---

## 6. 能力矩阵（能调用什么）

启用 `capability_matrix` 后，对话 tool loop、`dag` 的 `type: tool`、`neo plan` 允许名共用一张表。

1. **Builtin** — 如 `read_file`、`write_file`、`grep`、`http_get`（需打开 Policy）
2. **commands / 能力目录** — `capabilities/` 下 JSON5 + 脚本（如 `train_query`、`weather_wttr`）
3. **MCP stdio** — `mcp_servers` → 对外名 `mcp_<server>_<tool>`

Policy 示例：`shell_enabled` 默认关；`http_fetch_enabled` + `http_allow_hosts` 才暴露 `http_get`；路径相对 `capability_matrix.root`。

权威说明：[`tool.md`](tool.md)。目录契约：[`../capabilities/README.md`](../capabilities/README.md)。

高铁查询示例（站名可用中文）：

```bash
./neo "看一下明天南京到北京的高铁信息"
```

Blender：**优先** headless 套餐（`./neo dag run blender_cup` 等，见 `capabilities/local/`）。可选交互式 MCP 登记样例（须本机 Blender + addon，**不默认开**，含 `execute_code` 风险说明）见 [`example/usage/blender-mcp.md`](../example/usage/blender-mcp.md)。

---

## 7. DAG 与规划（怎么编排）

```bash
./neo dag run show_time
./neo dag run workspace_brief
./neo run show_time                 # 名命中 catalog 则直接跑图
./neo run "查看系统时间"             # 否则 plan + 执行
./neo plan "梳理仓库近期重点"         # 只出 DAG JSON
./neo plan -o /tmp/plan.json5 "…"
```

节点类型概要：`tool` / `llm`（步骤字段 `"tools": "on"|"off"`）/ `loop` / `route`。

Planner 会先建立当前工作区的只读路径快照，再生成“满足验收条件的最小 DAG”。`--steps` 是预算上限而不是必须凑满的步数；可直接回答的问题通常只规划 1 个 LLM 节点。现编计划必须包含 `plan.objective`、`constraints`、`assumptions`、`acceptance` 与 `budget.max_steps`。无效 JSON、缺契约、预算超限、catalog 固定输入不匹配或 DAG materialize 失败会携带具体错误自动请求修复，最多修复 2 次。执行期拓扑目前仍冻结。

敏捷项目材料通过能力矩阵的 `project_list` / `project_read` / `project_write` 管理。默认客户仓库布局为 `projects/<项目名>/{requirements,design,backlog,implementation,testing}`；单项目仓库可以直接使用 `project/{需求,需求池,设计,src,test}`，能力会识别这些目录别名并继续限制在当前仓库内。多项目仓库执行 `dags/dev/` 前用 `NEO_PROJECT` 或 `.neo/current_project` 指定项目。

可选收紧规划（默认仍允许现编 `dags`）：

```json5
{ plan: { catalog_only: true } }
```

或环境变量 `NEO_PLAN_CATALOG_ONLY=1`（`0` 强制关闭）。开启后模型只能输出 `{"use":["catalog_name"]}`，禁止现编完整 `dags`。`-v` 时 stderr 会打印 `plan_path=use|invent`。

权威说明：[`dag.md`](dag.md)。目录：[`../dags/README.md`](../dags/README.md)。

---

## 8. 记忆与 Claw

### 8.1 本机向量记忆

配置 `memory.vector.enabled` 后可召回注入、启发式自动写入、`memory_add`：

```bash
./neo memory store "用户偏好深色模式"
./neo memory recall "深色模式"
./neo -v "请记住我喜欢大号字体"
```

### 8.2 Claw 拼装顺序

system prompt 大致顺序：开场 → UTC 时间 →（可选 cwd）→ Soul → Bootstrap → Rules → Memory → 能力矩阵说明。

演示配置：[`../example/`](../example/)。全文：[`claw.md`](claw.md)。

---

## 9. Profile 与脚本入口

```bash
./neo -p demo dag run demo_loop
./scripts/neo-ask -p demo --dag demo_loop
```

见 [`../config/profiles/`](../config/profiles/)、[`../scripts/README.md`](../scripts/README.md)。

---

## 9.1 多模型、基线标定、实时 Telemetry 与白盒治理

```bash
# 查看出厂参考标定表（零 Token，列出 L0–L4 与典型档位预期 Step / 耗时）
./neo bench --ref-only

# 运行内置 4 维微探针（单模型 / 池内全部模型 / 自动优选 driver.prompt_style）
./neo bench --runs 3
./neo bench --all --no-cache
./neo bench --tune-driver

# 查看实时认知 Telemetry 水位（文本 / JSON / Prometheus 指标）
./neo telemetry
./neo telemetry -j
./neo telemetry --prom

# 生成脱敏版本快照（绝不含 api_key）
./neo release --tag v1.0.0 -o release.manifest.json5

# 影子双跑对比（基线模型 vs 候选模型；候选回退时返回非零退出码）
./neo shadow workspace_brief --baseline worker --candidate planner -j

# 提案门禁验证、白盒晋升与一键回滚（遵循 proposed/ 不热加载原则）
./neo verify-proposal capabilities/proposed/demo.json5 -j
./neo promote capabilities/proposed/demo.json5 --reason "verified on local bench"
./neo rollback --name demo
```

多模型池 `models{}`、Model Driver、节点级 `min_tier` / `escalate_to` / `validate` 与白盒演进详见 [`evolution.md`](evolution.md) 及 [`config/config.json5.example`](../config/config.json5.example)。

---

## 10. 排错速查

1. **从不调工具** — 检查 `capability_matrix.enabled`；是否设了 `NEO_DISABLE_TOOLS=1`
2. **unknown DAG** — 配置 `dag_directory: "dags"`，在仓库根执行
3. **高铁/天气空结果** — 看 stderr 是否有 `ERROR:`；网络/限流；`train_query` 已支持中文站名
4. **zsh：`no matches found`** — 问句含 `?` 时请加引号：`./neo "……？"`
5. **想看完整 system** — `./neo -d "…"`（stderr）
6. **JSON5 / 旧 YAML** — [`migrate-json.md`](migrate-json.md)
7. **模型调用失败** — `-j` 的 `error` 会返回 `llm_auth`、`llm_model_not_found`、`llm_rate_limited`、`llm_context_limit`、`llm_upstream`、`llm_transport` 等分类，以及 `http_status`、`retryable`、`attempts`、`hint`、`request_id`。网络错误、408/409、429 与 5xx 最多尝试 3 次并使用指数退避；401/403/404 不重试。桌面聊天失败时可用“放回输入框”恢复原任务，脱敏摘要记录在 `.neo/logs/desktop-llm-errors.jsonl`。

更多现象表：[`examples.md`](examples.md) 末节。

---

## 11. 文档地图

1. **本手册** — 日常怎么用
2. [`examples.md`](examples.md) — 可复现样例与开箱组合
3. [`../example/usage/`](../example/usage/) — 更短的命令清单
4. [`tool.md`](tool.md) / [`dag.md`](dag.md) / [`claw.md`](claw.md) — 子系统细则
5. [`applications.md`](applications.md) / [`architecture.md`](architecture.md) — 定位与目标架构
6. [`superpowers/`](superpowers/) — 设计稿与实施计划（非用户手册）
7. [`../AGENTS.md`](../AGENTS.md) — 给改代码的人 / agent 的仓库约束
