# Neo Desktop

`desktop/` 提供 Neo Agent 的本机桌面客户端。它使用 Electron 承载原生窗口，通过主进程调用同仓库的 `neo` 可执行文件。设置页可以保存多套模型档案（base_url、模型名、API Key），并给每个工作区绑定一套档案。密钥只写在本机用户数据目录，公开摘要不返回密钥原文。界面不自行实现模型、Capability Matrix、DAG 或 Policy。

![Neo Desktop Agent 实体实时 DAG 界面](preview.png)

## 目录职责

| 路径 | 职责 |
|------|------|
| `main.js` | Electron 窗口、原生菜单、IPC、工作区选择和本地状态。 |
| `preload.js` | 向页面暴露最小且固定的 IPC 接口；页面不能直接访问 Node.js。 |
| `backend.js` | 会话文件读取、配置摘要、`neo` 子进程执行与取消。 |
| `settings.js` | 多套模型档案与工作区绑定；密钥落盘权限为 `0600`。 |
| `entities.js` | Agent 实体、DAG run、节点事件、审批、暂停恢复和结果留痕。 |
| `src/` | 桌面界面；只通过 `preload.js` 的接口与主进程通信。 |
| `test/` | 不启动 Electron 的 Node.js 后端测试。 |
| `preview.png` | 桌面客户端 Agent 实体与实时 DAG 的静态预览。 |

## 本地运行

在仓库根目录执行：

```bash
make gui
```

首次执行会安装 `desktop/package-lock.json` 锁定的 Electron，随后打开 Neo 窗口。也可以直接执行：

```bash
npm --prefix desktop install
npm --prefix desktop start
```

Neo 本体需先通过 `make` 构建，并准备可用的 `config/config.json5`。桌面客户端遵循 `NEO_CONFIG`、`NEO_MODEL`、`NEO_BASE_URL`、`NEO_API_KEY`、`NEO_HOME` 和 `NEO_BINARY` 环境变量。设置页保存的档案会在启动 Neo 时写入这些环境变量。界面只显示模型名、密钥是否已保存和末四位，不回填密钥原文。

## 行为约定

- 对话继续调用 `neo -j -S <session>`，因此会话格式、上下文裁剪和继承规则与 CLI 一致。
- “规划”调用 `neo plan`，“执行”调用 `neo run`；这两类结果不写入聊天会话。
- 可以同时保留多个工作区，并在左下角切换、添加或移除。工作区决定子进程的当前目录和 `.neo/sessions/` 位置；Configuration 默认仍取本仓库的 `config/config.json5`。跨工作区运行时，Neo 以本仓库作为 `NEO_HOME` 的默认回退来解析自带能力与 DAG。
- 设置页可新增多套模型档案。未单独绑定的工作区使用当前启用的档案；绑定后，该工作区使用自己的 base_url、模型名和 API Key。
- 模型、工具、MCP、DAG 和 Policy 都由 Neo 本体执行；桌面层只负责交互与展示。
- 停止按钮会向模型请求对应的子进程组发送终止信号。
- 模型错误会显示分类、HTTP 状态、自动重试次数、处理建议、上游错误码和请求 ID；失败任务可把原输入与附件放回输入框，不会自动重复可能有副作用的操作。

## 工作流快捷能力

| 入口 | 行为 |
|------|------|
| 输入 `@` | 搜索当前工作区文件并插入 `@相对路径` 引用；忽略 `.git`、`.neo`、`node_modules` 和常见构建目录。 |
| 回形针 / `CmdOrCtrl+O` | 通过系统文件选择器附加工作区文件；工作区之外的路径会被拒绝。发送时文件以明确清单交给 Neo。 |
| `/` | 快速切换 `/chat`、`/plan`、`/run`，或执行 `/new`、`/files`、`/changes`。 |
| `CmdOrCtrl+Shift+P` | 打开命令面板，统一执行模式切换、工作区、文件、改动和上下文动作。 |
| `CmdOrCtrl+P` | 快速打开并引用工作区文件。 |
| `CmdOrCtrl+Shift+G` | 打开工作区改动面板，显示 Git 文件状态以及 staged / unstaged unified diff。 |

文件索引和 Git 面板都只读取当前工作区。Git 面板调用本机 `git` 的只读查询；它不是第二套版本控制执行器，也不会暂存、提交或回滚文件。附件引用只是补充任务上下文，真正如何读取文件仍由 Neo 的工具与 Policy 决定。

## Agent 实体与实时 DAG

侧栏可以在“会话”和“Agent 实体”之间切换。在实体工作台输入目标后，桌面端调用：

```text
neo -c <config> run -v -o <run>/dag.json "<goal>"
```

Neo 仍负责规划、DAG 校验、能力调度和 Policy。实体运行时只消费 `NEO_EVENTS` 的结构化事件（`dag_materialized`、`dag_step_start`、`dag_step_end`、`tool_call`、`tool_result` 等），维护界面快照并发出事件：

- 规划阶段先显示“规划并校验 DAG”节点；
- 主 DAG 写盘并通过校验后，节点按依赖拓扑出现在实时画布；
- 节点开始、能力调用、失败、重试与完成随真实事件更新；
- `approval` 提示会进入“等待审批”，批准或拒绝通过同一 Neo 子进程 stdin 返回；
- macOS / Linux 上暂停与继续分别使用进程组 `SIGSTOP` / `SIGCONT`；停止使用 `SIGTERM`；
- 节点快照、时间线、结果和 stderr 保存在工作区，不写入模型密钥。

目录约定：

```text
.neo/entities/<entity-id>/
  state.json
  runs/<run-id>/
    dag.json
    events.jsonl
    nodes.jsonl
    stderr.log
    result.md
```

窗口重启时，仍然显示为运行中的失联进程会标记为“已中断”，不会假装继续推进。当前版本由 planner 在开始执行前一次性物化主 DAG；实时节点事件和界面已经支持后续新增节点，但 Neo 本体尚未实现执行期间向当前 DAG 动态追加子图的策略。实体化仍是本机轻量运行时，不引入分布式调度器。

## 模型错误与重试

`neo -j` 的失败响应保留 OpenAI `error.message` / `code` 形状，并附加 `retryable`、`http_status`、`attempts`、`hint`、`provider_code` 和 `request_id`。Neo 对传输失败、408/409、429 与 5xx 最多尝试 3 次；默认退避为 0.5 秒、1.5 秒并加入抖动，若服务端给出 30 秒内的整数 `Retry-After` 则优先采用。鉴权、余额、模型不存在、上下文超限和无效响应不会盲目重试。

桌面端把脱敏错误摘要追加到工作区的 `.neo/logs/desktop-llm-errors.jsonl`，不保存 API Key 和请求正文。测试环境可用 `NEO_LLM_RETRY_BASE_MS` 调整首次退避毫秒数；正常使用无需设置。

## 验证

```bash
make test-gui
```

该命令运行 `desktop/test/` 下的 Node.js 测试。涉及真实模型调用的手工验证需要已配置的 Neo 运行环境；后端测试使用临时工作区和假 `neo` 进程，不消耗模型额度。

权威配置与运行说明见根目录 [`README_zh.md`](../README_zh.md)、[`docs/manual.md`](../docs/manual.md) 与 [`docs/tool.md`](../docs/tool.md)。
