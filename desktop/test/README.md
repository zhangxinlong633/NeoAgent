# desktop/test

本目录存放 Neo Desktop 后端的 Node.js 测试（`node:test`），不启动 Electron 窗口。测试使用临时工作区与假 `neo` 进程，不调用真实模型，不消耗模型额度。

| 文件 | 覆盖范围 |
|------|----------|
| `backend.test.js` | `backend.js`：会话 ID 校验、会话文件读取、`neo` 子进程执行与取消、模型错误格式化。 |
| `entities.test.js` | `entities.js`：Agent 实体、DAG run、节点事件、审批、暂停恢复与结果留痕。 |

运行方式：在仓库根目录执行 `make test-gui`（等价于 `npm --prefix desktop test`）。权威说明见 [`../README.md`](../README.md)。
