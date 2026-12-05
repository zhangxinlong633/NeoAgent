# capabilities/proposed/

存放由内建能力 `propose_capability` 和 `universal_consult` 写出的**能力草稿**。`argv[0]` 已是 `scripts/tools/` 下的脚本时，当前进程会立刻装上；否则只落盘，下次启动前移入已加载目录。

## 行为约定

- 启动扫描**不会**将本目录文件并入 Capability Matrix。
- 人工审核后，应将文件移至已列入 `manifest.load` 的场景子目录（例如 `../local/` 或 `../git/`），并重启 `neo` 后生效。
- 若文件已存在同名草稿，`propose_capability` 将拒绝覆盖。

本目录无子目录。详见 [`docs/tool.md`](../../docs/tool.md)。
