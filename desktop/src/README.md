# desktop/src

本目录存放 Neo Desktop 的渲染进程界面。界面只通过 `preload.js` 暴露的固定 IPC 接口与 Electron 主进程通信，不直接访问 Node.js、文件系统或 API Key，也不实现模型调用、Capability Matrix、DAG 或 Policy。

| 文件 | 职责 |
|------|------|
| `index.html` | 窗口页面结构：会话 / Agent 实体侧栏、对话区、实时 DAG 画布与面板。 |
| `renderer.js` | 界面状态与交互：消息收发、`@` 文件引用、命令面板、实体事件渲染与审批操作。 |
| `styles.css` | 界面样式。 |

行为约定与快捷键见 [`../README.md`](../README.md)。
