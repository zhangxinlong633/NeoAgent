# capabilities/extensions/

可选扩展能力包。定义已经备好，但**默认不装载**：`capabilities/manifest.json5` 的 `load` 不含本目录。需要时把 `"extensions"` 加进 `load`，然后重启 `neo`。

这些能力仍走 Capability Matrix，不另开一套工具名。路径参数必须相对 `capability_matrix.root`，禁止绝对路径和 `..`。

| 文件 | 能力名 | 说明 |
|------|--------|------|
| `csv_preview.json5` | `csv_preview` | 预览工作区内 CSV 的表头和前几行 |
| `text_diff.json5` | `text_diff` | 比较工作区内两个文本文件的差异 |

本目录无子目录。默认装载的常用能力见 [`../local/README.md`](../local/README.md) 与 [`../git/README.md`](../git/README.md)。
