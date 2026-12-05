# dags/workspace/

工作区旁路助手 DAG：面向单机仓库内的读览、定位与短记忆写入，体现「本机执行 + 可选 LLM 整理」的组合。

| 文件 | 图名 | 主要能力 |
|------|------|----------|
| `inspect_path.json5` | `inspect_path` | `stat` + `read_file` + LLM |
| `list_overview.json5` | `list_overview` | `list_dir` + LLM |
| `search_context.json5` | `search_context` | `grep` + LLM |
| `append_memo.json5` | `append_memo` | LLM 起草 + `append_file` |
| `workspace_brief.json5` | `workspace_brief` | `list_dir` + LLM + 落盘 `WORKSPACE_BRIEF.md` |
| `host_snapshot.json5` | `host_snapshot` | 时间、主机、git 事实落盘 `.neo/cases/HOST_SNAPSHOT.md`（不调模型） |
| `ship_check.json5` | `ship_check` | git 事实 + LLM 交接备忘落盘 `.neo/cases/SHIP_CHECK.md` |

本目录无子目录。深度代码编辑 / IDE 级 apply_patch 非目标。
