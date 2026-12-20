#!/usr/bin/env python3
"""calculator 的单元测试（标准库 unittest）。

覆盖四组用例：
1. 四则运算（含浮点）；
2. 除以零抛出 ValueError；
3. 进程内调用 main([...])，覆盖四种运算符与四类错误及退出码；
4. 一条 subprocess 真实 CLI 示例。
"""

import contextlib
import io
import os
import subprocess
import sys
import unittest

# src/ 不是包，测试内显式注入 sys.path 才能 import calculator。
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIR = os.path.join(REPO_ROOT, "src")
if SRC_DIR not in sys.path:
    sys.path.insert(0, SRC_DIR)

import calculator  # noqa: E402  (必须在 sys.path 注入之后导入)


def run_main(argv):
    """进程内调用 calculator.main(argv)，返回 (退出码, stdout, stderr)。"""
    out = io.StringIO()
    err = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = calculator.main(argv)
    return code, out.getvalue(), err.getvalue()


class ArithmeticTests(unittest.TestCase):
    """① 四则运算（含浮点）。"""

    def test_add_integers(self):
        self.assertEqual(calculator.add(6, 3), 9)
        self.assertIsInstance(calculator.add(6, 3), int)

    def test_subtract_integers(self):
        self.assertEqual(calculator.subtract(6, 3), 3)

    def test_multiply_integers(self):
        self.assertEqual(calculator.multiply(6, 3), 18)

    def test_divide_returns_float(self):
        self.assertEqual(calculator.divide(6, 3), 2.0)
        self.assertIsInstance(calculator.divide(6, 3), float)

    def test_add_floats(self):
        self.assertAlmostEqual(calculator.add(0.1, 0.2), 0.3, places=9)

    def test_subtract_floats(self):
        self.assertAlmostEqual(calculator.subtract(1.5, 0.25), 1.25, places=9)

    def test_multiply_floats(self):
        self.assertAlmostEqual(calculator.multiply(2.5, 4.0), 10.0, places=9)

    def test_divide_floats(self):
        self.assertAlmostEqual(calculator.divide(1, 3), 0.3333333333333333, places=9)

    def test_mixed_int_and_float(self):
        self.assertAlmostEqual(calculator.add(1, 0.5), 1.5, places=9)
        self.assertAlmostEqual(calculator.divide(7, 2), 3.5, places=9)


class DivisionByZeroTests(unittest.TestCase):
    """② 除以零必须抛出 ValueError，不返回假结果。"""

    def test_divide_by_int_zero(self):
        with self.assertRaises(ValueError) as ctx:
            calculator.divide(1, 0)
        self.assertEqual(str(ctx.exception), "division by zero")

    def test_divide_by_float_zero(self):
        with self.assertRaises(ValueError) as ctx:
            calculator.divide(1, 0.0)
        self.assertEqual(str(ctx.exception), "division by zero")

    def test_divide_zero_by_zero(self):
        with self.assertRaises(ValueError):
            calculator.divide(0, 0)


class MainInProcessTests(unittest.TestCase):
    """③ 进程内调用 main([...])：四种运算符 + 四类错误。"""

    def test_add(self):
        code, out, err = run_main(["6", "+", "3"])
        self.assertEqual(code, 0)
        self.assertEqual(out, "9\n")  # 整数归一：不是 9.0
        self.assertEqual(err, "")

    def test_subtract(self):
        code, out, err = run_main(["6", "-", "3"])
        self.assertEqual(code, 0)
        self.assertEqual(out, "3\n")
        self.assertEqual(err, "")

    def test_multiply(self):
        code, out, err = run_main(["6", "*", "3"])
        self.assertEqual(code, 0)
        self.assertEqual(out, "18\n")
        self.assertEqual(err, "")

    def test_divide(self):
        code, out, err = run_main(["6", "/", "3"])
        self.assertEqual(code, 0)
        self.assertEqual(out, "2.0\n")
        self.assertEqual(err, "")

    def test_float_operands(self):
        code, out, err = run_main(["1.5", "+", "2.25"])
        self.assertEqual(code, 0)
        self.assertAlmostEqual(float(out.strip()), 3.75, places=9)
        self.assertEqual(err, "")

    def test_negative_operand(self):
        code, out, err = run_main(["-3", "+", "1"])
        self.assertEqual(code, 0)
        self.assertEqual(out, "-2\n")
        self.assertEqual(err, "")

    def test_error_wrong_argument_count_too_few(self):
        code, out, err = run_main(["6", "+"])
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("error:", err)

    def test_error_wrong_argument_count_too_many(self):
        code, out, err = run_main(["6", "+", "3", "4"])
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("error:", err)

    def test_error_non_numeric(self):
        code, out, err = run_main(["a", "+", "3"])
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("error:", err)

    def test_error_illegal_operator(self):
        code, out, err = run_main(["6", "%", "3"])
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("error:", err)

    def test_error_division_by_zero(self):
        code, out, err = run_main(["1", "/", "0"])
        self.assertEqual(code, 1)
        self.assertEqual(out, "")
        self.assertIn("division by zero", err)


class CliSubprocessTests(unittest.TestCase):
    """④ 一条 subprocess 真实 CLI 示例，cwd 由 __file__ 推导仓库根。"""

    def test_cli_adds_two_numbers(self):
        proc = subprocess.run(
            [sys.executable, os.path.join("src", "calculator.py"), "6", "+", "3"],
            cwd=REPO_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout.strip(), "9")
        self.assertEqual(proc.stderr, "")

    def test_cli_division_by_zero_exit_code(self):
        proc = subprocess.run(
            [sys.executable, os.path.join("src", "calculator.py"), "1", "/", "0"],
            cwd=REPO_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
        )
        self.assertEqual(proc.returncode, 1)
        self.assertEqual(proc.stdout, "")
        self.assertIn("division by zero", proc.stderr)


if __name__ == "__main__":
    unittest.main()
