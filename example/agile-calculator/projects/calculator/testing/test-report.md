# 测试

## make test

python3 -m unittest discover -s test -p 'test_*.py' -v
test_add_floats (test_calculator.ArithmeticTests) ... ok
test_add_integers (test_calculator.ArithmeticTests) ... ok
test_divide_floats (test_calculator.ArithmeticTests) ... ok
test_divide_returns_float (test_calculator.ArithmeticTests) ... ok
test_mixed_int_and_float (test_calculator.ArithmeticTests) ... ok
test_multiply_floats (test_calculator.ArithmeticTests) ... ok
test_multiply_integers (test_calculator.ArithmeticTests) ... ok
test_subtract_floats (test_calculator.ArithmeticTests) ... ok
test_subtract_integers (test_calculator.ArithmeticTests) ... ok
test_cli_adds_two_numbers (test_calculator.CliSubprocessTests) ... ok
test_cli_division_by_zero_exit_code (test_calculator.CliSubprocessTests) ... ok
test_divide_by_float_zero (test_calculator.DivisionByZeroTests) ... ok
test_divide_by_int_zero (test_calculator.DivisionByZeroTests) ... ok
test_divide_zero_by_zero (test_calculator.DivisionByZeroTests) ... ok
test_add (test_calculator.MainInProcessTests) ... ok
test_divide (test_calculator.MainInProcessTests) ... ok
test_error_division_by_zero (test_calculator.MainInProcessTests) ... ok
test_error_illegal_operator (test_calculator.MainInProcessTests) ... ok
test_error_non_numeric (test_calculator.MainInProcessTests) ... ok
test_error_wrong_argument_count_too_few (test_calculator.MainInProcessTests) ... ok
test_error_wrong_argument_count_too_many (test_calculator.MainInProcessTests) ... ok
test_float_operands (test_calculator.MainInProcessTests) ... ok
test_multiply (test_calculator.MainInProcessTests) ... ok
test_negative_operand (test_calculator.MainInProcessTests) ... ok
test_subtract (test_calculator.MainInProcessTests) ... ok

----------------------------------------------------------------------
Ran 25 tests in 0.028s

OK

exit_code=0


## Git 状态

## main
?? .neo/
?? projects/calculator/backlog/
?? projects/calculator/design/
?? projects/calculator/implementation/
?? projects/calculator/requirements/requirements.md
?? projects/calculator/testing/
?? src/
?? test/


## 变更统计


