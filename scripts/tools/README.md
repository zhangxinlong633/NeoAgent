# scripts/tools/

示例命令工具脚本，路径相对仓库根写入 `capability_matrix.commands[].argv` 或 `capabilities/<场景>/*.json5`。

| 文件 | 用途 |
|------|------|
| `echo-args.sh` | 演示 `pass_args` / `NEO_TOOL_ARGS` |
| `unix-exec.sh` | Unix 能力包参数封装（相对路径沙箱） |
| `weather-wttr.sh` | 按城市查 wttr.in 当前天气（供 `weather_wttr`） |
| `weather_forecast_tomorrow.sh` | 按城市查 wttr.in 明天预报（供 `weather_forecast_tomorrow`） |
| `nyc_weather_forecast.py` | 查纽约明天的 NWS 预报（供 `nyc_weather_forecast`） |
| `cc_build_run.sh` | 编译并运行工作区内 `.c` 源文件（供 `cc_build_run`） |
| `stock_brief.sh` | 查 A 股指数或 6 位代码的最近公开报价（供 `stock_brief`，不预测价格） |
| `gen-unix-pack.py` | 重新生成 `capabilities/unix/` 定义与 `CATALOG.md` |
| `calc.py` | 安全四则运算（供 `calc`） |
| `json_query.py` | 读取 JSON 字段（供 `json_query`） |
| `file_sha256.py` | 计算文件 SHA-256（供 `file_sha256`） |
| `csv_preview.py` | 预览 CSV（供扩展能力 `csv_preview`） |
| `text_diff.py` | 比较两个文本文件（供扩展能力 `text_diff`） |
| `git_diff.py` | 输出相对 HEAD 的补丁（供 `git_diff`） |
| `run_pytest.py` | 运行工作区内的 pytest（供 `run_pytest`） |
| `run_make.py` | 运行一个 make 目标（供 `run_make`）；可选 `report` 在失败时也写入日志 |
| `apply_diff.py` | 应用 unified diff（供 `apply_diff`） |
| `todo_store.py` | 读写 `.neo/todos.json`（供 `todo_read` / `todo_write`） |
| `git_blame.py` | 查看文件 blame（供 `git_blame`） |
| `project_store.py` | 按项目读写需求、设计、待办、实现、测试文本（供 `project_list` / `project_read` / `project_write`） |

用于演示与本地试验；生产部署应改为受控可执行文件，并遵守路径沙箱与 Policy。
