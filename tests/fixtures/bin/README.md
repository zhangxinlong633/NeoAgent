# tests/fixtures/bin/

测试专用小型可执行脚本（例如计数追加、参数回显、`flaky_count.sh` 首次失败再成功、`exit_7.sh` 固定非零退出），供夹具中的 `commands[].argv` 或 `run_command` 调用。

公开基准适配器也在此放置工具执行体：`bfcl_capture.py` 只记录 BFCL 调用参数；`tau2_bridge.py` 把调用转发给 τ²-bench 适配器进程内的影子环境（仅监听 `127.0.0.1`）；`swe_testbed.py` 把工作区改动同步进 SWE-bench 实例容器并在其中运行一条命令；`swe_local_run.py` 是不使用 Docker 的本机版本，在实例虚拟环境中从仓库根运行一条命令（无容器隔离，仅供 `tests/test_bench_swe_local.py` 使用）；`gaia_fetch.py` 抓取一个 https URL 并返回截断正文，仅供 `tests/test_bench_gaia.py` 使用。

不得当作生产工具分发。本目录无子目录。
