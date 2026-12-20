# Neo 工具与能力矩阵（Capability Matrix）

Neo 在配置中启用 `capability_matrix` 后，会构建一张 **能力张量** 的名称视图，配置键仍叫 **Capability Matrix**。每一行是一个可执行能力（builtin / `commands` / MCP）。选型轴是 **domain × effect × place**，同一格里 **cost** 更小的本地能力优先。某一格失败时，对话循环不结束：在已经登记的行里沿同领域、更高 cost 或相邻领域挑下一格，把名字交回模型继续调用。不在矩阵外另起一套工具。`./neo "…"` 的 tool loop、workflow `type: tool`、以及 `neo plan` 的允许工具名，都按这张表的 `name` 分发。顶层键名优先 **`capability_matrix`**；旧键 **`tools`** 仍可读（stderr 提示改名）。

当前内置能力：`read_file`、`read_document`、`write_file`、`append_file`、`edit_file`、`apply_patch`、`delete_file`、`copy_file`、`move_file`、`list_dir`、`stat`、`grep`、`glob`、`outline`、`find_symbol`、`find_references`、`mkdir`；可选 `http_get`（需 `http_fetch_enabled` + `http_allow_hosts`）、`web_search`（需 `web_search_enabled`）、`web_fetch`（需 `web_fetch_enabled`）、`run_command`（需 `shell_enabled`）。

命令行走查样例见 [`manual.md`](manual.md)、[`examples.md`](examples.md)；能力目录布局见 [`../capabilities/README.md`](../capabilities/README.md)。

---

## 1. 配置示例

在 `config.json5` 中启用（路径相对你运行 `./neo` 时的当前工作目录；一般在仓库根执行则 `root: "."` 即可）：

```json5
{
  capability_matrix: {
    enabled: true,
    root: ".",
    directory: "capabilities",
    max_rounds: 1600,
    max_read_bytes: 262144,
    list_dir_max_entries: 256,
    http_fetch_enabled: false,
    http_allow_hosts: "", // 例: "api.github.com,httpbin.org"
    http_fetch_max_bytes: 262144,
    shell_enabled: false,
    commands: [
      {
        name: "echo_args",
        description: "Demo command",
        when: ["Smoke-test tool args"],
        when_not: ["Real domain work"],
        tags: ["demo"],
        outcome: "Args JSON on stdout",
        argv: ["./scripts/tools/echo-args.sh"],
        parameters: {
          type: "object",
          properties: { msg: { type: "string" } },
          required: ["msg"],
        },
      },
    ],
  },
  dag_directory: "dags",
}
```

- **`enabled: false`**（或未写 `capability_matrix:`）：不会发 `tools`，行为与旧版一致。
- **临时关闭工具**：`NEO_DISABLE_TOOLS=1 ./neo "..."`。
- **`commands[].parameters`**：可选 JSON Schema，原样进入 OpenAI `function.parameters`；省略则为 `{"type":"object"}`。
- **选型元数据**（`when` / `when_not` / `tags` / `outcome`）：写入能力文件或 `commands[]`，进入矩阵 listing 与 `function.description`，供 LLM 决定何时调用。见 AGENTS.md §4.1。

完整示例可与仓库内 `config/config.json5.example` 对照。

### 1.1 `list_dir` / `grep` / `stat` / `mkdir` / `append_file` / `http_get`

| 工具 | 说明 |
|------|------|
| `list_dir` | 参数 `path`；非递归列目录。 |
| `outline` | 参数 `path`（文件或目录，默认 `.`）、可选 `glob`（如 `*.c`）、可选 `max`（默认 200，上限 500）。按启发式列出顶层定义（函数、`struct`/`enum`/`union`、`typedef`、有意义的 `#define`、以及 `def`/`class`/`function`/`func` 等关键字），输出 `path:line: 定义`。用来快速摸清一个模块从哪读起，不是语法分析器。 |
| `find_symbol` | 参数 `name`（简单标识符）；可选 `path`、`glob`、`max`。按启发式查找定义位置，输出 `path:line:text`。不是语言服务器。 |
| `find_references` | 参数同 `find_symbol`。按整词查找引用，输出 `path:line:text`。 |
| `grep` | 参数 `pattern`（必填）、可选 `path`（默认 `.`）、可选 `glob`（如 `*.c`）、可选 `regex`（`true` 时按 POSIX 扩展正则）、可选 `context`（0–5，命中行前后各带几行）。输出为 `path:line:text`，命中间隙用 `--` 分隔。行号可直接喂给 `edit_file` 的行号模式。 |
| `stat` | 参数 `path`；返回 `type` / `size` / `mtime`（沙箱内）。 |
| `mkdir` | 参数 `path`；可选 `parents: true` 创建中间目录。 |
| `delete_file` | 参数 `path`。只删除普通文件，不删除目录。 |
| `copy_file` | 参数 `source`、`dest`。复制普通文件；目标已存在则失败。目标父目录不存在时会创建。 |
| `move_file` | 参数 `source`、`dest`。移动或重命名普通文件；目标已存在则失败。 |
| `append_file` | 参数 `path` + `content`；追加写入（文件不存在则创建）。 |
| `edit_file` | 两种模式：**按文本** `path` + `old_string` + `new_string`（可选 `replace_all`，默认 `old_string` 必须恰好出现一次）；**按行号** `path` + `start_line` + `end_line` + `content`（1 起算，含首尾；`content` 为空串即删除这些行，行号越界会报错）。长文件逐字匹配容易对不上时用行号模式。 |
| `glob` | 参数 `pattern`；可选 `path`（默认 `.`）。`*` 不跨 `/`，`**` 跨目录。pattern 不含 `/` 时只匹配文件名。跳过 `.git`。结果数受 `list_dir_max_entries` 限制。 |
| `run_command` | 仅当 `shell_enabled: true`；参数 `argv` 为字符串数组（**无 shell**）。`argv[0]` 规则与 `commands` 相同（相对 root 或显式绝对路径）。 |
| `http_get` | 仅当 `http_fetch_enabled: true` 且配置了 `http_allow_hosts`；HTTPS、最多跟随 3 次跳转，每一跳都重查白名单。 |
| `read_document` | 参数 `path`。从 PDF、xlsx、csv 和纯文本抽出可读文字。图片只返回格式和宽高，并说明看不到像素内容。路径规则与 `read_file` 相同。PDF 抽取是尽力而为，不是完整排版还原。 |
| `web_search` | 仅当 `web_search_enabled: true`。参数 `query`。返回若干条公开网页的标题和链接。默认关闭。 |
| `web_fetch` | 仅当 `web_fetch_enabled: true`。参数 `url`，必须是 https。拒绝回环、内网和链路本地地址。默认关闭。 |

#### 项目材料能力（`capabilities/project/`）

默认加载三行能力，读取和写入当前客户仓库中的敏捷研发文本：

| 能力 | 行为 |
|------|------|
| `project_list` | 列出项目，探测五类材料目录及文本文件数。 |
| `project_read` | 读取某项目某类材料：可读单文件，也可聚合读取一个目录，限制 64 KiB。 |
| `project_write` | 创建、替换或追加 UTF-8 文本；限制 256 KiB，拒绝二进制、绝对路径、`..` 和符号链接逃逸。 |

默认结构：

```text
projects/<project>/
  requirements/     # 用户故事、范围、验收标准
  design/           # 方案、接口、风险
  backlog/          # 待办任务
  implementation/   # 改动说明
  testing/          # 测试记录
```

兼容单项目根目录 `project/`，并识别 `需求`、`需求池`、`设计`、`src`/`源码`、`test`/`测试` 等别名。`project` 参数省略时依次读取 `NEO_PROJECT`、`.neo/current_project`；仍为空且根目录只有一个项目时自动选中该项目。`NEO_PROJECT_ROOT` 可以显式指定项目根目录。全部路径解析与写入仍受当前仓库沙箱限制。

### 1.2 MCP stdio（能力矩阵 loader）

在 `capability_matrix.mcp_servers` 声明本地 MCP 子进程（**仅 stdio**；`url` 字段若填写会告警并跳过）：

```json5
capability_matrix: {
  enabled: true,
  root: ".",
  mcp_servers: [
    {
      name: "mock",
      command: "python3",
      args: ["tests/fixtures/mock_mcp_echo.py"],
    },
  ],
}
```

- 启动时：`initialize` → `tools/list`，工具进入矩阵，对外名为 `mcp_<server>_<tool>`（非法字符变为 `_`）。
- 调用：与其它能力相同，经 OpenAI `tool_calls` 或 DAG `type: tool`。
- 失败：单个 server 跳过，不影响 builtin / commands。

可选行业样例：Blender 交互式 MCP（社区 bridge，不默认开）见 [`example/usage/blender-mcp.md`](../example/usage/blender-mcp.md)。可重复演示优先用 `capabilities/local/blender_*.json5` headless 命令。

### 1.4 能力目录（一文件一能力）

配置 `capability_matrix.directory`（例如 `"capabilities"`）后，Neo 读取该目录下的 **manifest** 与 `load[]` 子目录中的 `*.json5`，合并进矩阵（与内联 `commands` 相同校验）。

```
capabilities/
  manifest.json5       # load: ["local", "git", "unix"]；不递归
  local/*.json5        # 本机轻处理
  git/*.json5          # 仓库探针
  unix/                # Unix 工具集：全量 unix_*.json5 + enabled.json5 白名单 + CATALOG.md
  industry/            # 预留；默认不在 load 中
  proposed/            # propose_capability 草稿；默认不加载
```

- **`propose_capability`**：仅当配置了 `directory` 时出现在矩阵中。草稿写到 `proposed/`。若 `argv[0]` 已经是 `scripts/tools/` 下的脚本，**本进程立刻可调用**；否则仍要先放好脚本。下次启动要保留该能力，再把它移入 `local/` 等已加载目录。
- **`universal_consult`**：`capability_matrix.universal` 默认 **true**。答不上来时会再问一次：让模型写一段 `scripts/tools/<名字>.py`（或 `.sh`），记到 `proposed/`，并在本进程立刻装上、用用户原问题跑一遍。最终回复用这段脚本输出，而不是「没有这个能力」。关掉：

```json5
capability_matrix: {
  universal: false,
}
```
- 场景目录内若存在 **`enabled.json5`**（`{ load: ["cap_name", ...] }`），则只装载名单中的能力定义；文件名茎须与能力 `name` 一致。用于 `unix/` 这类「百余定义、只启用二三十个」的包。
- 内联 `commands` 与目录加载可并存；重名会报错。
- 场景分层与应用定位见 [`applications.md`](applications.md)；目录契约见 [`capabilities/README.md`](../capabilities/README.md)。

### 1.5 `capability_matrix.commands`（自定义命令工具）

在 `capability_matrix:` 下声明 `commands`，无需改 C / 重新 `make`。模型通过 `tool_calls` 调用；Neo **exec 已声明的 `argv`**（不拼 shell）。工作目录为 `capability_matrix.root`。

```json5
{
  capability_matrix: {
    enabled: true,
    root: ".",
    commands: [
      {
        name: "date_iso",
        description: "UTC ISO timestamp",
        when: ["Need current UTC time"],
        argv: ["/bin/date", "-u", "+%Y-%m-%dT%H:%M:%SZ"],
        timeout_sec: 5,
        pass_args: "env",
      },
    ],
  },
}
```

- `argv[0]`：**相对** `capability_matrix.root`（须落在 root 内），或**绝对路径**（须 `realpath` 为可执行普通文件；禁止路径中的 `..` 段）。不支持 PATH 上的裸命令名。
- 读写类 builtin（`read_file` 等）仍只允许相对 root 的路径。
- `pass_args: stdin_json`：arguments JSON 写入子进程 stdin；`pass_args: env`：写入 `NEO_TOOL_ARGS`。`NEO_TOOL_NAME` 始终设置。
- 非 0 退出码：结果前缀 `EXIT:<code>\n`。
- 仓库示例能力包：`capabilities/{local,git,unix}/`（`unix/` 另见 `enabled.json5`）。

---

## 2. 实录：真实命令与输出


| 工具 | 说明 |
|------|------|
| `list_dir` | 参数 `path` 为相对 `capability_matrix.root` 的目录路径；返回该目录下条目名列表（有上限，见 `list_dir_max_entries`）。 |
| `http_get` | 仅当 `http_fetch_enabled: true` 且 `http_allow_hosts` 配置了允许的主机名时出现；参数 `url` 必须为 `https://` 且 URL 的主机名（大小写不敏感）在允许列表中；**逐跳跟随最多 3 次 3xx**，每一跳都重新校验 https 与主机白名单，只跟随 https 绝对地址或同站 `/` 路径；正文截断至 `http_fetch_max_bytes`。 |

---

## 2. 实录：真实命令与输出

以下输出为在本仓库根目录、已 `make`、已启用 `tools`、使用 OpenRouter `qwen/qwen3-32b` 时**实际截取**的文本。**模型与网关不同则内容会变化**，但 `neo tool:` 行是否出现可用来判断是否走到了本地工具逻辑。

### 2.1 启用 tools：读 `README.md` 并概括

**命令（stderr 与 stdout 合并到同一流，便于复制整段输出）：**

```bash
./neo "请使用 read_file，path 为 README.md；根据返回内容用三句中文概括。" 2>&1
```

**实录（OpenRouter `qwen/qwen3-32b`，仓库根目录，修复 `arguments` JSON 反转义之后）：**

```text
neo tool: read_file
1. **Neo 是一个用 C 语言编写的命令行 AI 助手**，HTTPS 经内置 BearHttpsClient（`neo_http`），通过 OpenAI 兼容 API 提供服务。 
2. **功能通过 YAML 配置注入技能（如南京旅游数据）**，支持单次查询和多轮对话模式，适合本地/边缘部署，资源占用低。  
3. **项目特点包括轻量级设计、多技能扩展、会话模式灵活**，可运行在树莓派等 IoT 设备，适合开发者和需要本地化部署的场景。
```

- 第一行 **`neo tool: read_file`** 表示 Neo 已执行本地读文件；其后均为 **stdout** 上的模型回复（合并 `2>&1` 时顺序即如此）。
- 若将 stderr / stdout **分开重定向**，仍应能在 stderr 中看到 `neo tool: read_file`；模型若发起第二轮带工具的对话，可能出现**多行** `neo tool:`。

**历史问题（已修复）：** 旧版未对 API 返回的 `tool_calls[].function.arguments` 做 JSON **字符串反转义**（线路上常为 `{\"path\":\"README.md\"}`），解析不到 `path` 会导致读失败、模型误报「找不到文件」。当前实现见 `src/agent_tools.c` 中的 `neo_json_unescape_slice` 及对 `id` / `name` / `arguments` 的应用。

---

### 2.1b 小文件：`MEMORY.md`（一轮 tool 的简短验证）

**命令：**

```bash
./neo "只调用一次 read_file，path 用 MEMORY.md。用一句话说明文件里第一行写了什么。" 2>&1
```

**实录：**

```text
neo tool: read_file
文件第一行是标题说明：`# Memory (context for Neo)`，表明这是Neo的记忆上下文配置文件。
```

---

### 2.2 关闭 tools：环境变量 `NEO_DISABLE_TOOLS=1`

**命令：**

```bash
NEO_DISABLE_TOOLS=1 ./neo "只回复一个词：pong" 2>&1
```

**合并输出（stdout + stderr，本次无额外 stderr）：**

```text
pong

```

此时请求中**不会**附带 `tools`，也不会出现 `neo tool:` 行。

---

### 2.3 写后读：`demo-tool.txt`（write_file + read_file）

**命令：**

```bash
./neo "调用 write_file：path 为 demo-tool.txt，content 为一行 Neo tool demo。然后 read_file 读回 demo-tool.txt，只输出工具读到的原文一行。" 2>&1
```

**终端实录（`2>&1`，OpenRouter `qwen/qwen3-32b`，仓库根）** — 拆成两段代码块，避免在围栏内再写 \`\`\`，否则预览会断掉、后面「磁盘文件」一节渲染不出来。

*stderr（Neo）：*

```text
neo tool: write_file
neo tool: read_file
```

*stdout（模型；工具读到的正文即下一行，终端里有时会多包一层 \`\`\`text 围栏）：*

```text
Neo tool demo
```

**仓库根目录下的 `demo-tool.txt`（磁盘上的实际内容，与 `write_file` 写入一致）：**

```text
Neo tool demo
```

本地核对：

```bash
cat demo-tool.txt
```

说明：更长、更绕的指令可能触发**多轮** tool call（stderr 出现多行 `neo tool:`）；若不需要保留演示文件，可在仓库根执行 `rm -f demo-tool.txt`。本仓库 `.gitignore` 已忽略 `demo-tool.txt`，避免误提交生成文件。

---

## 3. 结果形态小结

| 项目 | 说明 |
|------|------|
| 工具是否执行 | 以 stderr 是否出现 `neo tool: <name>` 为准 |
| 最终给用户的话 | 一律在 **stdout** |
| 工具返回给模型的内容 | 纯文本；错误时多为 `ERROR: ...` 前缀 |
| 路径规则 | `read_file` / `write_file` / `append_file` / `edit_file` / `apply_patch` / `list_dir` / `stat` / `mkdir` / `grep` / `glob`：相对 `capability_matrix.root`；禁止绝对路径、禁止路径段中出现 `..` |

### 1.6 长程上下文

工具结果超过 `capability_matrix.offload_bytes`（默认 **16384**，`0` 关闭）时，正文写入 `.neo/offload/tool-*.txt`，返回给模型的是路径、字节数和约 400 字预览。对话工具循环的历史超过 `context_chars`（默认 **98304**，`0` 关闭）时，整段历史卸到 `.neo/offload/hist-*.txt`，请求里只保留后半段。这是长程执行的上下文卸载，不是自动摘要，也不是子代理。

### 1.7 大文件分段读

`read_file` 支持按行取一段，不必整读也不需把整文件卸到 offload：

```json5
{ "path": "src/capability/agent_tools.c", "offset": 680, "limit": 60 }
```

- `offset`：0 起的起始行；`limit`：取多少行。只传其一即可。
- 不带 `offset`/`limit` 时整读；超过 `max_read_bytes` 会返回错误并**给出分段读示例**，而不是只报「file too large」。
- 到达 `max_read_bytes` 上限时截断并提示用 `offset` 续读；`offset` 越界返回总行数。
- 分段读不计入「同一路径反复访问」的绕圈判定（上限从 4 次放宽到 40 次），因为它正是读大文件的正确方式。

### 1.8 工具轮次用尽

`capability_matrix.max_rounds`（默认 **1600**）是工具循环上限。用尽时不会再整轮丢弃：

1. 先**不带工具**再问一次模型，用已经拿到的材料作答；
2. 若这次也失败，才回落成一句如实说明（写成功了就说写了什么，没写成就说明没能在限定次数内得出结论）。

因此 `max_rounds` 设小只会让答案变短，不会把已查到的事实一起丢掉。

### 1.9 抓取护栏
同一次任务里，抓取类调用（`http_get` / `unix_curl` / `weather_wttr` / `stock_brief`）：

- 完全相同的请求最多 2 次，第三次会被拦下；
- 整轮总量上限 8 次。模型靠换 UA、换 `m.` 子域、换查询参数绕过精确匹配时，按总量兜底。

被拦时的提示会要求它停止重试、给出手上已确认的结论。典型场景是目标站点挂验证码：继续换参数不会改变结果。

---

## 4. 常见问题

**Q：模型仍只给 `echo`/`cat` 和「我无法执行命令」**  
**A：** 多数是 **`capability_matrix.enabled` 未为 true** 或未写该段。确认 JSON5 已保存，并在仓库根执行 `./neo`。若已启用仍无 `neo tool:`，请换用**明确支持 function calling** 的模型或检查网关是否支持 `tools` / `tool_calls` 字段。

**Q：`path not allowed` / `ERROR: path not allowed`**  
**A：** 路径越出 `capability_matrix.root` 的 realpath 范围，或使用了 `/`、`..`。

**Q：daemon 模式是否支持工具？**  
**A：** 支持；同样依赖 `config.json5` 中 `capability_matrix.enabled`，且可用 `NEO_DISABLE_TOOLS` 关闭。

**Q：出现 `neo tool: read_file` 后立刻 `neo: LLM request failed`、stdout 为空**  
**A：** 多为**第二轮 POST** 失败（网络抖动、网关限流、请求体过大等）。可重试；若只读大文件，可适当降低 `max_read_bytes` 或换用较小测试文件（见 §2.1b）。

---

## 5. 与代码的对应关系

- 工具循环与 HTTP：`src/capability/agent_tools.c`、`src/llm/llm.c`（`llm_post_chat_completions_json`）
- 配置解析：`src/core/config.c`（`capability_matrix:` 段，兼容旧键 `tools`）
- 单次 / daemon 入口：`src/cli/main.c`、`src/core/daemon.c`
- JSON 解析：内置 `src/vendor/yyjson.c` / `src/vendor/yyjson.h`（MIT；LLM 与 tool_calls）
- Capability Matrix：`src/capability/capability_matrix.c`；MCP loader：`src/capability/mcp_stdio.c`

更多整体说明见仓库根目录 `README.md`。
