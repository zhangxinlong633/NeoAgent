# capabilities/git/

仓库探针类命令能力：向模型与 DAG 暴露受控的 git 只读查询，对应 [`docs/applications.md`](../../docs/applications.md) 基础层中的**工具调用工程化**示范（白名单 argv，而非任意 shell）。

| 文件 | 能力名 | 说明 |
|------|--------|------|
| `git_status_short.json5` | `git_status_short` | `git status -sb` |
| `git_log_five.json5` | `git_log_five` | 近 5 条 oneline log |
| `git_diff_stat.json5` | `git_diff_stat` | 相对 HEAD 的变更统计，不输出完整补丁 |
| `git_diff.json5` | `git_diff` | 相对 HEAD 的补丁；可选 `path` 限定文件或目录 |
| `git_blame.json5` | `git_blame` | 一个文件的逐行归属；可选行号范围 |

本目录无子目录。勿在此扩展为通用 shell。
