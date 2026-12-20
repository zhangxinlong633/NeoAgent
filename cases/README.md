# cases/

本目录用文本管理当前仓库的研发过程。每个阶段读写固定文件，后一阶段只依据已经落盘的文本继续，不依赖聊天记忆。

| 文件 | 谁写 | 内容 |
|------|------|------|
| `intake.md` | 人 | 要做的事、约束、验收口径 |
| `requirements.md` | `dev_requirements` | 整理后的需求、不做的事、待确认问题 |
| `design.md` | `dev_design` | 方案、拟改文件、测试办法 |
| `tasks.md` | `dev_design` | 可执行任务清单 |
| `implement.md` | `dev_implement` | 实际改动摘要 |
| `test-report.md` | `dev_verify` | 测试命令、结果和未通过项 |

推荐顺序：

```bash
./neo dag run dev_requirements
./neo dag run dev_design
./neo dag run dev_implement
./neo dag run dev_verify
```

四个阶段依次是需求、设计、实现、验证。每个阶段结束后，先阅读该阶段落盘的文本：需求阶段看 `requirements.md`，设计阶段看 `design.md` 和 `tasks.md`，实现阶段看 `implement.md`，验证阶段看 `test-report.md`。确认无误后再进入下一阶段。确认不通过时，回到上一阶段修订文本，不直接往下走。

这些图在 `dags/dev/`。代码改动仍发生在当前 Git 工作区；阶段结论以本目录文本为准。客户沟通和自动上线不在本目录范围内。

本目录无子目录。
