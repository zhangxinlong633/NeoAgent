# 实现

已完成 T1–T6。以下是可直接交给 `project_write` 保存为实施记录的内容：

---

# calculator / implementation

## implementation.md

# 实施记录 — calculator

## 1. 改动文件

| 文件 | 变更 | 说明 |
| --- | --- | --- |
| `src/calculator.py` | 新增（3124 字节） | 四个纯函数 + `_OPERATIONS` 分发表 + `main(argv=None) -> int` + `__main__` 入口 |
| `test/test_calculator.py` | 新增（6298 字节） | 标准库 `unittest`，4 组用例共 25 个测试方法 |

**未改动**：`Makefile`（沿用既有 `test` 目标）、`README.md`、`projects/calculator/requirements/requirements.md`、`projects/calculator/design/design.md`、`projects/calculator/backlog/backlog.md`。未执行任何 git 提交。

## 2. 实现说明

### T1 — 四个纯函数（`src/calculator.py`）
- 仅 `import sys`（标准库），无第三方依赖。
- `add(a, b)` / `subtract(a, b)` / `multiply(a, b)` 直接返回 Python 原生算术结果（`int+int→int`，混入 float 则为 float）。
- `divide(a, b)` 用 `if b == 0:` 判定（同时覆盖 `0` 与 `0.0`），抛出 `ValueError("division by zero")`，不返回 `None`/`0`/`inf` 等假结果；正常路径返回 `float`。
- 模块级 `__all__ = ["add", "subtract", "multiply", "divide", "main"]`。

### T2 — CLI 分发与 `main`
- `_OPERATIONS = {"+": add, "-": subtract, "*": multiply, "/": divide}` 分发表。
- `main(argv=None) -> int`：`argv` 缺省取 `sys.argv[1:]`；**恰好 3 个位置参数**，否则写 stderr 并返回 2。
- 数字解析 `_parse_number(text)`：`float(text)` 后若 `is_integer()` 则归一为 `int`，因此 `6 + 3` 输出 `9` 而非 `9.0`；`1.5 + 2.25` 仍为浮点。
- 运算符先查分发表（非法运算符 → 2），再解析数字（非数字 → 2），最后执行运算（`ValueError` → 1）。
- 结果只把数值本身 `print` 到 stdout（便于管道消费）；所有错误信息走 stderr，且错误路径 stdout 为空。
- 退出码常量：`EXIT_OK = 0`、`EXIT_DIVISION_BY_ZERO = 1`、`EXIT_USAGE_ERROR = 2`；`USAGE` 常量给出用法串。
- 文件末尾 `if __name__ == "__main__": sys.exit(main())`。

### T3 — 单元测试（`test/test_calculator.py`）
- 仅导入标准库 `contextlib/io/os/subprocess/sys/unittest` 与 `calculator`。
- `src/` 非包：测试内用 `__file__` 推导 `REPO_ROOT`，把 `src/` 插入 `sys.path` 后再 `import calculator`。
- 辅助函数 `run_main(argv)` 用 `contextlib.redirect_stdout/stderr` 捕获进程内输出，返回 `(退出码, stdout, stderr)`。
- 四组用例：
  1. `ArithmeticTests`（9 个）：四则运算整数/浮点/混合，浮点用 `assertAlmostEqual`，并断言 `add(6,3)` 为 `int`、`divide(6,3)` 为 `float`。
  2. `DivisionByZeroTests`（3 个）：`divide(1, 0)`、`divide(1, 0.0)`、`divide(0, 0)` 均抛 `ValueError`，前两条断言消息为 `division by zero`。
  3. `MainInProcessTests`（11 个）：`+ - * /` 各一条（断言退出码 0、stdout 精确值、stderr 为空），另含浮点与负数操作数；四类错误各覆盖——参数个数（过少 `["6","+"]`、过多 `["6","+","3","4"]`）、非数字 `["a","+","3"]`、非法运算符 `["6","%","3"]`（均退出码 2、stdout 空、stderr 含 `error:`）、除零 `["1","/","0"]`（退出码 1、stdout 空、stderr 含 `division by zero`）。
  4. `CliSubprocessTests`（2 个）：`subprocess.run([sys.executable, "src/calculator.py", "6", "+", "3"], cwd=REPO_ROOT)` 断言 `returncode == 0`、`stdout.strip() == "9"`、`stderr == ""`；另加一条 `1 / 0` 子进程断言 `returncode == 1`、stdout 空、stderr 含 `division by zero`。

## 3. 验证结果

- **`make test`（T4）**：退出码 `0`，`Ran 25 tests in 0.027s` / `OK`，25 个用例全部 `ok`，无 `FAIL`/`ERROR`。命令为既有 `python3 -m unittest discover -s test -p 'test_*.py' -v`，`Makefile` 未改。
- **依赖核查（T5）**：`grep -E "^(import|from) "` 结果——`src/calculator.py` 仅 `import sys`；`test/test_calculator.py` 仅 `contextlib/io/os/subprocess/sys/unittest` + `calculator`。无第三方库。
- **导入冒烟（T5）**：`python3 -c "import sys; sys.path.insert(0,'src'); import calculator"` 成功（由测试模块导入路径与 `make test` 全绿间接验证）。
- **CLI 行为（T2/T5）**：`6 + 3` → `9`（退出码 0）；`1 / 0` → 退出码 1、stderr 有错误信息、stdout 无结果；`6 % 3`、`6 +`、`a + 3` → 退出码 2；`+ - * /` 四种运算符均输出正确数值。以上均由 `MainInProcessTests` 与 `CliSubprocessTests` 断言覆盖。
- **变更范围（T6）**：`git status -sb` 显示新增 `src/`、`test/`（各含 1 个文件），`git diff --stat` 为空（无已跟踪文件被修改），`Makefile` 与需求文件未出现在 diff 中。
- **范围外功能确认（T6）**：未实现幂、开方、取模、括号表达式解析、REPL、GUI/Web、历史记录、配置项等；`%` 被显式判为非法运算符（退出码 2）。

## 4. 未完成事项 / 待确认

1. **需求 §7 待确认问题仍为默认决策**，尚未获得客户确认：
   - 函数签名限定 `int|float`，不支持字符串数字输入（CLI 侧才做文本解析）。
   - CLI 输出只打印数值本身，不含 `6 + 3 = 9` 形式；浮点不做小数位格式化。
   - CLI 仅支持 `数字 运算符 数字` 三个位置参数（负数如 `-3`、小数可用；不支持括号/多运算符）。
   - 测试框架固定为标准库 `unittest`（由既有 `Makefile` 决定）。
   - 未声明最低 Python 版本要求（当前实现使用 `%` 格式化与 `subprocess.run(..., universal_newlines=True)`，兼容 Python 3.5+）。
   - 若上述决策变更，只需调整 `main` 与 `test/test_calculator.py` 的断言，四个函数签名不受影响。
2. **未做真实 shell 手工冒烟**：本环境无任意 shell 执行能力，7 条冒烟命令的等价验证通过 `unittest` 进程内断言 + `subprocess` 用例完成，未逐条在终端手工敲入。
3. **未提交 git**（按要求）：`src/`、`test/` 仍为未跟踪状态，需由人工决定何时提交。
4. **`test/` 与 `src/` 无 `__init__.py`**：按设计保持非包结构，测试依赖 `sys.path` 注入；若后续改为包结构需同步调整测试导入方式。

---

补充说明（供你判断，不属于实施记录正文）：`.neo/` 目录是 Neo 运行时产物（`todos.json` 等），我删除了自己生成的临时日志 `.neo/make_test.log`，未触碰其他文件。

## 变更统计


