# src/core/

运行时核心模块：JSON5 配置加载（含 `capability_matrix` 与 dag 解析）、daemon 多轮会话状态（交互式 stdin 下 `User>` / `neo>` 提示符 + Markdown 渲染；`NEO_SHELL` 时提示符为缩短路径加 `neo%`，内建命令、Tab 补全和 `.neo/shell_history` 在进模型前处理，回复不印 `neo>`）、具名会话持久化 `neo_session`、结构化事件 `neo_events`（`NEO_EVENTS=1` JSONL；另有与之独立的 `dag.record_dir` 运行记录）、HTTPS 门面 `neo_http`（封装 vendor BearHttpsClient），以及 `neo_md_term`（vendored md4c → 终端 Markdown；CLI **默认渲染**，`--no-render` 关闭，`-R` / `--render` 显式打开）。Prompt 拼装中的 claw 块（soul / bootstrap / rules / memory）在 `cli/main.c` 与 `daemon.c` 完成。样例见 `docs/manual.md` §4.5 与 `docs/shell-*.png`。

对外配置键名约定见 [`AGENTS.md`](../../AGENTS.md) §3。本目录无子目录。Skills 子系统已移除。
