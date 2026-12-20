# 计算器需求入口

实现一个仅使用 Python 标准库的简单计算器。

- 提供 `add`、`subtract`、`multiply`、`divide` 四个函数。
- 除以零必须明确抛出 `ValueError`，不能返回假结果。
- 提供命令行入口：`python3 src/calculator.py 6 + 3`，支持加、减、乘、除并输出结果。
- 单元测试覆盖四则运算、除以零和一条 CLI 示例。
- 运行 `make test` 必须通过，不引入第三方依赖。
