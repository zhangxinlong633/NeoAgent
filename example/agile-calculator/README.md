# 敏捷项目计算器样例

本目录模拟一个客户仓库，用 `projects/calculator/` 管理一次完整研发过程。需求、设计、待办、实现说明和测试记录存放在五类项目材料目录；计算器源码和单元测试分别位于 `src/`、`test/`。

在 Neo 仓库根目录执行：

```bash
NEO_HOME="$PWD" ./neo -c "$PWD/config/config.json5" \
  -C example/agile-calculator dag run dev_requirements
```

之后依次运行 `dev_design`、`dev_implement`、`dev_verify`。单项目仓库省略 `project` 参数；多项目仓库可设置 `NEO_PROJECT=calculator`。

这组样例用于演示 `project_read` / `project_write` 与四张研发 DAG 的协作，不依赖第三方 Python 包。
