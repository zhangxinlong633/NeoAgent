#!/usr/bin/env python3
"""简单计算器：四个纯函数 + 命令行入口。

仅使用 Python 标准库。既可作为库导入：

    >>> import calculator
    >>> calculator.add(6, 3)
    9

也可作为命令行工具使用：

    $ python3 src/calculator.py 6 + 3
    9

退出码约定：
    0  正常输出结果
    1  除以零
    2  参数个数错误 / 非数字输入 / 非法运算符
"""

import sys

__all__ = ["add", "subtract", "multiply", "divide", "main"]


def add(a, b):
    """返回 a + b，遵循 Python 原生算术语义。"""
    return a + b


def subtract(a, b):
    """返回 a - b，遵循 Python 原生算术语义。"""
    return a - b


def multiply(a, b):
    """返回 a * b，遵循 Python 原生算术语义。"""
    return a * b


def divide(a, b):
    """返回 a / b（float）。

    除数为零（``0`` 或 ``0.0``）时抛出 ``ValueError("division by zero")``，
    不返回任何假结果。
    """
    if b == 0:
        raise ValueError("division by zero")
    return a / b


# 运算符 -> 运算函数 的分发表，供 CLI 使用。
_OPERATIONS = {
    "+": add,
    "-": subtract,
    "*": multiply,
    "/": divide,
}

USAGE = "usage: calculator.py <number> <operator> <number>"

EXIT_OK = 0
EXIT_DIVISION_BY_ZERO = 1
EXIT_USAGE_ERROR = 2


def _parse_number(text):
    """把命令行文本解析为 int 或 float。

    整数值归一为 ``int``，因此 ``"6"`` 与 ``"6.0"`` 都得到 ``6``，
    从而 ``6 + 3`` 输出 ``9`` 而不是 ``9.0``。
    无法解析时抛出 ``ValueError``。
    """
    value = float(text)
    if value.is_integer():
        return int(value)
    return value


def main(argv=None):
    """命令行入口，返回进程退出码。

    ``argv`` 为参数列表（不含程序名），默认取 ``sys.argv[1:]``。
    恰好需要 3 个位置参数：``<number> <operator> <number>``。
    结果只把数值本身打印到 stdout；错误信息写入 stderr。
    """
    if argv is None:
        argv = sys.argv[1:]
    argv = list(argv)

    if len(argv) != 3:
        print(
            "error: expected exactly 3 arguments, got %d" % len(argv),
            file=sys.stderr,
        )
        print(USAGE, file=sys.stderr)
        return EXIT_USAGE_ERROR

    left_text, operator, right_text = argv

    operation = _OPERATIONS.get(operator)
    if operation is None:
        print(
            "error: unsupported operator %r (expected one of + - * /)" % operator,
            file=sys.stderr,
        )
        return EXIT_USAGE_ERROR

    try:
        left = _parse_number(left_text)
        right = _parse_number(right_text)
    except ValueError:
        print(
            "error: invalid number in %r %r %r" % (left_text, operator, right_text),
            file=sys.stderr,
        )
        return EXIT_USAGE_ERROR

    try:
        result = operation(left, right)
    except ValueError as exc:  # divide() 的除零错误
        print("error: %s" % exc, file=sys.stderr)
        return EXIT_DIVISION_BY_ZERO

    print(result)
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
