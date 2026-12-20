# 设计

设计已写入 `projects/calculator/design/design.md`（未改动任何业务代码）。

## 设计要点摘要

**现状核对**：`src/`、`test/` 为空；`Makefile` 已有 `test` 目标 `python3 -m unittest discover -s test -p 'test_*.py' -v`，因此测试框架固定为标准库 `unittest`，测试文件须为 `test/test_*.py`，**Makefile 无需改动**。git 仅有一个未跟踪文件 `projects/calculator/requirements/requirements.md`。

**方案**：单文件 `src/calculator.py` 同时承担库与 CLI：
- 四个纯函数 `add/subtract/multiply/divide`，入参 `int|float`，返回遵循 Python 原生算术语义（int+int→int，`divide` 返回 float）。
- 除零判定用 `b == 0`（覆盖 `0` 与 `0.0`），抛 `ValueError("division by zero")`，不返回假结果。
- `_OPERATIONS` 分发表 + 可测试的 `main(argv=None) -> int`，`__main__` 里 `sys.exit(main())`。
- CLI 恰好 3 个位置参数；数字解析后整数值归一为 `int`，故 `6 + 3` 输出 `9` 而非 `9.0`；只打印数值本身，便于管道消费。
- 退出码约定：正常 0；除零 1；参数个数错/非数字/非法运算符 2（错误信息走 stderr）。

**拟新增文件**：`src/calculator.py`、`test/test_calculator.py`（4 组用例：四则运算含浮点、除零、进程内 CLI 覆盖四种运算符与四类错误、一条 `subprocess` 真实 CLI 示例）。不改 Makefile、不改需求文件。

**主要风险与对策**：`src/` 非包导致 `import calculator` 失败 → 测试内显式注入 `sys.path`；子进程用例依赖 cwd → 用 `__file__` 推导仓库根；浮点格式与验收示例不一致 → 整数归一 + `assertAlmostEqual`；需求 §7 待确认问题 → 给出可调整的默认决策，后续确认只需改 `main` 与断言，函数签名不受影响。

**测试办法**：`make test` 全绿；7 条手工冒烟命令（含 `1 / 0` 退出码 1、`6 % 3` 退出码 2）；`grep` 检查仅标准库导入；`python3 -c` 导入冒烟。
