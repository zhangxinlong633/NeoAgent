# 待办

# 敏捷研发待办 — calculator

> 说明：以下为按依赖顺序排列的可执行任务清单，每项含编号、任务内容与完成条件（DoD）。设计细节见 `projects/calculator/design/design.md`，此处不复述设计正文。

---

## T1 — 建立 `src/calculator.py` 骨架与四个纯函数

**任务**
- 新建 `src/calculator.py`，仅导入标准库（`sys` 等）。
- 实现 `add(a, b)`、`subtract(a, b)`、`multiply(a, b)`、`divide(a, b)`，入参为 `int|float`，返回遵循 Python 原生算术语义。
- `divide` 在 `b == 0`（含 `0` 与 `0.0`）时抛出 `ValueError("division by zero")`，不返回任何假结果。

**完成条件**
- 文件存在，`python3 -c "import sys; sys.path.insert(0,'src'); import calculator"` 成功。
- 四个函数名与签名符合设计；`divide(1, 0)` 与 `divide(1, 0.0)` 均抛 `ValueError` 且消息为 `division by zero`。
- `grep -E "^(import|from)" src/calculator.py` 结果仅含标准库模块。

---

## T2 — 实现 CLI 分发与 `main(argv=None) -> int`

**任务**
- 在 `src/calculator.py` 内定义 `_OPERATIONS` 分发表（`+ - * /` → 对应函数）。
- 实现 `main(argv=None) -> int`：恰好 3 个位置参数；数字解析后整数值归一为 `int`；只向 stdout 打印数值本身。
- 退出码：正常 `0`；除零 `1`；参数个数错 / 非数字 / 非法运算符 `2`，错误信息写 stderr。
- 文件末尾加 `if __name__ == "__main__": sys.exit(main())`。

**完成条件**
- `python3 src/calculator.py 6 + 3` 输出 `9`（非 `9.0`），退出码 `0`。
- `python3 src/calculator.py 1 / 0` 退出码 `1`，stderr 有错误信息，stdout 无结果。
- `python3 src/calculator.py 6 % 3`、`python3 src/calculator.py 6 +`、`python3 src/calculator.py a + 3` 均退出码 `2`。
- 四种运算符 `+ - * /` 各执行一次均输出正确数值。

---

## T3 — 编写单元测试 `test/test_calculator.py`

**任务**
- 新建 `test/test_calculator.py`，使用标准库 `unittest`。
- 测试内显式注入 `sys.path` 以导入 `src/calculator.py`（`src/` 非包）。
- 覆盖四组用例：① 四则运算（含浮点，浮点断言用 `assertAlmostEqual`）；② 除零抛 `ValueError`；③ 进程内调用 `main([...])` 覆盖四种运算符与四类错误（参数个数、非数字、非法运算符、除零）及对应退出码；④ 一条 `subprocess` 真实 CLI 示例，cwd 由 `__file__` 推导仓库根。

**完成条件**
- 文件存在且命名为 `test/test_*.py` 模式。
- 四组用例全部存在且断言明确（含退出码与 stderr/stdout 校验）。
- 测试文件仅导入标准库与 `calculator`。

---

## T4 — 运行 `make test` 并修复至全绿

**任务**
- 在仓库根执行 `make test`（沿用现有 `python3 -m unittest discover -s test -p 'test_*.py' -v`，不改 Makefile）。
- 修复失败用例或实现缺陷，直至全部通过。

**完成条件**
- `make test` 退出码 `0`，输出中所有用例 `ok`，无 `FAIL`/`ERROR`。
- `Makefile` 未被修改（`git diff --stat` 不含 `Makefile`）。

---

## T5 — 冒烟验证与依赖/范围核查

**任务**
- 执行设计中的 7 条手工冒烟命令（含 `1 / 0` 退出码 `1`、`6 % 3` 退出码 `2`）。
- 用 `grep` 检查 `src/` 与 `test/` 仅标准库导入。
- 用 `python3 -c` 做导入冒烟。

**完成条件**
- 7 条冒烟命令输出与退出码均符合设计约定。
- 依赖检查无第三方库导入。
- 导入冒烟成功。

---

## T6 — 收尾：变更范围与需求文件核对

**任务**
- 核对 `git status`：仅新增 `src/calculator.py`、`test/test_calculator.py`，未改动 `Makefile` 与 `requirements/requirements.md`。
- 确认未实现范围外功能（幂、取模、括号解析、REPL、GUI 等）。

**完成条件**
- `git status` 显示变更文件与设计“拟新增文件”一致，无多余改动。
- 验收标准 1–7 逐条可对应到已完成的 T1–T5。

---

## 依赖关系

```
T1 → T2 → T3 → T4 → T5 → T6
```

- T2 依赖 T1（分发表调用四个函数）。
- T3 依赖 T1、T2（测试需导入函数与 `main`）。
- T4 依赖 T3；T5 依赖 T4；T6 依赖 T5。

## 风险提示（对应设计）

- **`src/` 非包**：T3 必须显式注入 `sys.path`，否则 `import calculator` 失败。
- **子进程 cwd**：T3 的 `subprocess` 用例须用 `__file__` 推导仓库根，避免依赖当前工作目录。
- **浮点格式**：T2 的整数归一与 T3 的 `assertAlmostEqual` 需配合，确保 `6 + 3` 输出 `9`。
- **需求 §7 待确认项**：当前采用设计默认决策；若后续确认变更，仅需调整 `main` 与 T3 断言，T1 函数签名不受影响。
