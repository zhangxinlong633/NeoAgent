# capabilities/project/

本目录提供项目文本管理能力：列出项目、读取某类研发材料、写入某类研发材料。所有能力都通过 `scripts/tools/project_store.py` 访问当前客户仓库，不另建第二套工具协议。

默认结构为 `projects/<项目名>/requirements|design|backlog|implementation|testing`。脚本同时兼容单项目仓库的 `project/` 根目录，以及 `backlog ↔ 需求池`、`implementation ↔ src/源码`、`testing ↔ test/测试` 等常见目录别名。

权威说明见 [`../../docs/tool.md`](../../docs/tool.md)、[`../../docs/dag.md`](../../docs/dag.md) 与 [`../../dags/dev/README.md`](../../dags/dev/README.md)。
