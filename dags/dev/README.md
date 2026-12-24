# dags/dev/

研发阶段 DAG。项目材料只通过 Capability Matrix 的 `project_list`、`project_read`、`project_write` 读写，不再使用固定 `cases/` 目录。代码修改、Git 查询和测试仍调用对应的矩阵能力。

| 文件 | 图名 | 作用 |
|------|------|------|
| `dev_requirements.json5` | `dev_requirements` | 读取 requirements 材料并写入 `requirements/requirements.md` |
| `dev_design.json5` | `dev_design` | 读取需求，写 `design/design.md` 与 `backlog/backlog.md` |
| `dev_implement.json5` | `dev_implement` | 读取设计和待办，修改仓库并写 `implementation/change-summary.md` |
| `dev_verify.json5` | `dev_verify` | 运行 `make test` 与 diff 查询，并把记录写入 `testing/test-report.md` |
| `dev_distill_incident.json5` | `dev_distill_incident` | 读取 `.neo/incidents/` 黑匣子快照，按五层根因定界并蒸馏回归用例草案至 `testing/incident-distill.json` |

默认客户仓库结构：

```text
projects/<project>/
  requirements/
  design/
  backlog/
  implementation/
  testing/
```

单项目仓库也可以使用 `project/`，其中已有目录名可以写成 `需求`、`需求池`、`设计`、`src`、`test` 等别名。只有多个项目时，DAG 不固定项目名；执行前设置 `NEO_PROJECT=<项目名>`，或在 `.neo/current_project` 写入项目名。能力实现与路径沙箱见 [`../../capabilities/project/README.md`](../../capabilities/project/README.md)。

本目录无子目录。
