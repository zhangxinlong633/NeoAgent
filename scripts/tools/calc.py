#!/usr/bin/env python3
"""calc：只计算四则运算和括号，不执行任意代码。"""

import ast
import json
import operator
import os
import sys

OPS = {
    ast.Add: operator.add,
    ast.Sub: operator.sub,
    ast.Mult: operator.mul,
    ast.Div: operator.truediv,
    ast.FloorDiv: operator.floordiv,
    ast.Mod: operator.mod,
    ast.Pow: operator.pow,
    ast.USub: operator.neg,
    ast.UAdd: operator.pos,
}


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def eval_node(node):
    if isinstance(node, ast.Expression):
        return eval_node(node.body)
    if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)):
        return node.value
    if isinstance(node, ast.UnaryOp) and type(node.op) in OPS:
        return OPS[type(node.op)](eval_node(node.operand))
    if isinstance(node, ast.BinOp) and type(node.op) in OPS:
        left = eval_node(node.left)
        right = eval_node(node.right)
        if isinstance(node.op, ast.Pow) and (abs(right) > 12 or abs(left) > 1_000_000):
            fail("exponent out of range")
        return OPS[type(node.op)](left, right)
    fail("only numbers and + - * / // % ** () are allowed")


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    expr = args.get("expression") if isinstance(args, dict) else None
    if not isinstance(expr, str) or not expr.strip():
        fail("missing expression")
    if len(expr) > 200:
        fail("expression too long")
    try:
        tree = ast.parse(expr, mode="eval")
        value = eval_node(tree)
    except ZeroDivisionError:
        fail("division by zero")
    except Exception:
        fail("invalid expression")
    print(value)


if __name__ == "__main__":
    main()
