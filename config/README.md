# config/

存放 Neo 的运行配置模板、本地配置（常被 gitignore）以及命名 **profile**。

默认优先路径为 `config/config.json5`；示例见 `config.json5.example`。配置格式为 **JSON5 only**（见 [`docs/migrate-json.md`](../docs/migrate-json.md)）。

## 文件说明

| 文件 / 目录 | 职责 |
|-------------|------|
| `config.json5.example` | 完整配置示例（含 `model` / `capability_matrix` / `dag_directory` / `roles`） |
| `baseline_reference.json5` | 出厂基线参考标定表（`L0–L4` 等级映射、典型模型档位的智能分 / Step / 耗时 / 推荐 `driver`） |
| `profiles/` | 命名 profile 根；`./neo -p NAME` 会切换至对应子目录 |

顶层键优先使用 `capability_matrix`；旧键 `tools` 仅兼容读取。支持多模型池 `models{}` 与 `default_model`（详见 [`docs/superpowers/specs/2026-12-24-multi-model-driver-design.md`](../docs/superpowers/specs/2026-12-24-multi-model-driver-design.md)）。建议同时设置 `dag_directory: "dags"` 以启用 DAG catalog。详见 [`docs/tool.md`](../docs/tool.md)、[`docs/examples.md`](../docs/examples.md)。
