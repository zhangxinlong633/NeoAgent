# capabilities/local/

本机轻量命令能力：优先在本地完成、无需远端大模型即可产出结果，对应 [`docs/applications.md`](../../docs/applications.md) 基础层中的**成本与时延可控**路径。

| 文件 | 能力名 | 说明 |
|------|--------|------|
| `date_iso.json5` | `date_iso` | UTC ISO-8601 时间戳 |
| `calc.json5` | `calc` | 四则运算与括号，不执行代码 |
| `json_query.json5` | `json_query` | 读取工作区 JSON 文件中的一个字段 |
| `file_sha256.json5` | `file_sha256` | 计算工作区文件的 SHA-256 |
| `run_pytest.json5` | `run_pytest` | 在工作区内运行 pytest，不开放任意命令 |
| `run_make.json5` | `run_make` | 运行一个 make 目标，不接受额外参数；可选 `report` 在失败时也写入日志 |
| `apply_diff.json5` | `apply_diff` | 应用 unified diff；任一 hunk 失败则不改文件 |
| `todo_read.json5` | `todo_read` | 读取 `.neo/todos.json` 任务清单 |
| `todo_write.json5` | `todo_write` | 整表替换任务清单 |
| `uname_info.json5` | `uname_info` | `uname -a` |
| `pwd_print.json5` | `pwd_print` | 沙箱 cwd（`capability_matrix.root`） |
| `weather_wttr.json5` | `weather_wttr` | 经 `scripts/tools/weather-wttr.sh` 查询 wttr.in 当前天气 |
| `weather_forecast_tomorrow.json5` | `weather_forecast_tomorrow` | 经 `scripts/tools/weather_forecast_tomorrow.sh` 查某城市明天的天气 |
| `nyc_weather_forecast.json5` | `nyc_weather_forecast` | 经 `scripts/tools/nyc_weather_forecast.py` 查纽约明天的 NWS 预报 |
| `train_query.json5` | `train_query` | 经 `scripts/tools/train_query.sh` 查询 12306 指定日期两站间 G/D/C 车次摘要 |
| `cc_build_run.json5` | `cc_build_run` | 经 `scripts/tools/cc_build_run.sh` 编译并运行工作区内 `.c` 源文件，回传 stdout/stderr 与退出码 |
| `stock_brief.json5` | `stock_brief` | 经 `scripts/tools/stock_brief.sh` 查 A 股指数或单只代码的最近公开报价，并说明明天是否为周末 |
| `blender_showcase.json5` | `blender_showcase` | 本机 Blender 后台渲染展示静帧（金属环+玻璃球）；脚本见同目录 `blender_showcase.py` |
| `blender_cup.json5` | `blender_cup` | 本机 Blender 画简单陶瓷杯并渲染；脚本见 `blender_cup.py` |
| `blender_watermelon.json5` | `blender_watermelon` | 本机 Blender 画西瓜并渲染；脚本见 `blender_watermelon.py` |
| `blender_product_turntable.json5` | `blender_product_turntable` | 转盘上的简易产品静帧；脚本见 `blender_product_turntable.py` |
| `blender_export_glb.json5` | `blender_export_glb` | 生成网格并导出 GLB（附预览图）；脚本见 `blender_export_glb.py` |

本目录无子目录。选型元数据见 [`AGENTS.md`](../../AGENTS.md) §4.1。
