# dags/dev/

研发阶段 DAG。每张图读取 `cases/` 里上一阶段的文本，并把本阶段结论写回文本。图本身不负责客户沟通和自动上线。

| 文件 | 图名 | 作用 |
|------|------|------|
| `dev_requirements.json5` | `dev_requirements` | 把 `cases/intake.md` 整理成 `cases/requirements.md` |
| `dev_design.json5` | `dev_design` | 先写 `cases/design.md`，再单独写 `cases/tasks.md` |
| `dev_implement.json5` | `dev_implement` | 按设计和任务改代码，并写 `cases/implement.md` |
| `dev_verify.json5` | `dev_verify` | 运行 `make test`；失败时也先写入 `cases/test-report.md`，再让图失败 |

本目录无子目录。文本约定见 [`../../cases/README.md`](../../cases/README.md)。
