# Neo: portable C agent. HTTP via vendored BearHttpsClient (no libcurl).
# Build: make
# Run:   ./neo "your question"
#
# Layout: src/{cli,core,llm,capability,dag,memory,vendor}/
# Objects: build/ mirroring src/ (never write .o under src/)

CC      = cc
OBJDIR  = build
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
NEO_SHARE ?= $(PREFIX)/share/neo
INSTALL ?= install
INCLUDES = -Isrc/core -Isrc/llm -Isrc/capability -Isrc/dag -Isrc/memory -Isrc/vendor
CFLAGS  = -O2 -Wall -Wextra $(INCLUDES)
LDFLAGS = -lm -lz -lcurl
BENCH_PYTHON ?= $(shell command -v python3.14 2>/dev/null || command -v python3)
# τ²-bench 需在其自带 virtualenv 中运行（安装步骤见 tests/README.md）。
TAU2_PYTHON ?= $(HOME)/.cache/neo-benchmarks/tau2-bench/.venv/bin/python
SWE_PYTHON ?= $(HOME)/.cache/neo-benchmarks/swebench/.venv/bin/python

SRC = \
	src/cli/main.c \
	src/core/config.c \
	src/core/daemon.c \
	src/core/neo_http.c \
	src/core/neo_md_term.c \
	src/core/neo_session.c \
	src/core/neo_events.c \
	src/core/neo_telemetry.c \
	src/core/neo_bench.c \
	src/core/neo_govern.c \
	src/llm/llm.c \
	src/capability/agent_tools.c \
	src/capability/doc_read.c \
	src/capability/command_tools.c \
	src/capability/capability_matrix.c \
	src/capability/capability_dir.c \
	src/capability/mcp_stdio.c \
	src/capability/tool_guard.c \
	src/dag/dag.c \
	src/dag/dag_dir.c \
	src/dag/plan.c \
	src/memory/neo_embed.c \
	src/memory/neo_memory.c \
	src/vendor/yyjson.c \
	src/vendor/md4c.c

OBJ = $(patsubst src/%.c,$(OBJDIR)/%.o,$(SRC))

neo: $(OBJ)
	$(CC) -o $@ $(OBJ) $(LDFLAGS)

$(OBJDIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# 配置结构体一变，所有包含 config.h 的目标都要重编，避免字段错位段错误。
$(filter-out $(OBJDIR)/vendor/%,$(OBJ)): src/core/config.h

# 任何本地头文件改动都重编全部本地目标。
# 本项目头文件小、对象少，全量重编比维护逐文件依赖更可靠：
# 漏掉一次就会以「结构体字段错位」的形式表现为 401 / 段错误。
NEO_LOCAL_HDRS = $(wildcard src/core/*.h src/llm/*.h src/capability/*.h src/dag/*.h src/memory/*.h)
$(filter-out $(OBJDIR)/vendor/%,$(OBJ)): $(NEO_LOCAL_HDRS)

# Third-party amalgamations: silence noisy pedantic warnings.
$(OBJDIR)/vendor/yyjson.o: src/vendor/yyjson.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wno-unused-parameter -c -o $@ $<

$(OBJDIR)/vendor/BearHttpsClientOne.o: src/vendor/BearHttpsClientOne.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wno-unused-function -Wno-unused-parameter -Wno-unused-variable \
		-Wno-sign-compare -c -o $@ $<

$(OBJDIR)/vendor/md4c.o: src/vendor/md4c.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -c -o $@ $<

clean:
	rm -rf $(OBJDIR)
	rm -f neo \
		tests/test_parse_commands \
		tests/test_command_exec \
		tests/test_parse_dags \
		tests/test_dag_loop \
		tests/test_dag_template \
		tests/test_dag_runner \
		tests/test_dag_on_fail \
		tests/test_dag_govern \
		tests/test_plan_extract \
		tests/test_capability_matrix \
		tests/test_neo_events \
		tests/test_tool_guard \
		tests/test_neo_embed \
		tests/test_neo_memory \
		tests/test_neo_md_term \
		tests/test_neo_session \
		tests/test_config_roles \
		tests/test_multi_model \
		tests/test_telemetry_bench

# Shared flags for test binaries that compile vendor code from source.
TEST_CFLAGS = $(CFLAGS) -Wno-unused-function -Wno-unused-parameter -Wno-unused-variable -Wno-sign-compare
TEST_VENDOR = src/vendor/yyjson.c
TEST_HTTP = src/core/neo_http.c

TEST_PARSE_CMD = tests/test_parse_commands
$(TEST_PARSE_CMD): tests/test_parse_commands.c src/core/config.c src/capability/capability_dir.c \
		src/capability/command_tools.c src/dag/dag_dir.c src/core/config.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_parse_commands.c src/core/config.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/dag/dag_dir.c src/vendor/yyjson.c

TEST_CMD_EXEC = tests/test_command_exec
$(TEST_CMD_EXEC): tests/test_command_exec.c src/capability/command_tools.c src/core/config.c \
		src/capability/capability_dir.c src/dag/dag_dir.c \
		src/capability/command_tools.h src/core/config.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_command_exec.c src/capability/command_tools.c \
		src/core/config.c src/capability/capability_dir.c src/dag/dag_dir.c src/vendor/yyjson.c

TEST_PARSE_DAG = tests/test_parse_dags
$(TEST_PARSE_DAG): tests/test_parse_dags.c src/core/config.c src/capability/capability_dir.c \
		src/capability/command_tools.c src/dag/dag_dir.c src/core/config.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_parse_dags.c src/core/config.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/dag/dag_dir.c src/vendor/yyjson.c

TEST_DAG_SRCS = src/dag/dag.c src/dag/dag_dir.c src/capability/agent_tools.c \
	src/capability/doc_read.c \
	src/capability/command_tools.c src/core/config.c src/core/neo_events.c src/core/neo_telemetry.c src/core/neo_govern.c $(TEST_HTTP) src/llm/llm.c \
	src/capability/capability_matrix.c src/capability/capability_dir.c src/capability/mcp_stdio.c \
	src/capability/tool_guard.c \
	src/memory/neo_memory.c src/memory/neo_embed.c \
	$(TEST_VENDOR)

TEST_DAG_LOOP = tests/test_dag_loop
$(TEST_DAG_LOOP): tests/test_dag_loop.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_dag_loop.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_DAG_TMPL = tests/test_dag_template
$(TEST_DAG_TMPL): tests/test_dag_template.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_dag_template.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_DAG_DAG = tests/test_dag_runner
$(TEST_DAG_DAG): tests/test_dag_runner.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_dag_runner.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_DAG_ON_FAIL = tests/test_dag_on_fail
$(TEST_DAG_ON_FAIL): tests/test_dag_on_fail.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_dag_on_fail.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_DAG_GOVERN = tests/test_dag_govern
$(TEST_DAG_GOVERN): tests/test_dag_govern.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_dag_govern.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_PLAN = tests/test_plan_extract
$(TEST_PLAN): tests/test_plan_extract.c src/dag/plan.c $(TEST_DAG_SRCS)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_plan_extract.c src/dag/plan.c $(TEST_DAG_SRCS) $(LDFLAGS)

TEST_CAP_MATRIX = tests/test_capability_matrix
$(TEST_CAP_MATRIX): tests/test_capability_matrix.c src/capability/capability_matrix.c \
		src/capability/capability_dir.c src/dag/dag_dir.c src/capability/mcp_stdio.c \
		src/core/config.c src/core/neo_events.c $(TEST_HTTP) src/capability/agent_tools.c src/capability/doc_read.c src/capability/command_tools.c \
		src/capability/tool_guard.c src/llm/llm.c src/memory/neo_memory.c src/memory/neo_embed.c $(TEST_VENDOR)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_capability_matrix.c src/capability/capability_matrix.c \
		src/capability/capability_dir.c src/dag/dag_dir.c src/capability/mcp_stdio.c \
		src/core/config.c src/core/neo_events.c $(TEST_HTTP) src/capability/agent_tools.c src/capability/doc_read.c src/capability/command_tools.c \
		src/capability/tool_guard.c src/llm/llm.c src/memory/neo_memory.c src/memory/neo_embed.c $(TEST_VENDOR) $(LDFLAGS)

TEST_NEO_EVENTS = tests/test_neo_events
$(TEST_NEO_EVENTS): tests/test_neo_events.c src/core/neo_events.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_neo_events.c src/core/neo_events.c

TEST_TOOL_GUARD = tests/test_tool_guard
$(TEST_TOOL_GUARD): tests/test_tool_guard.c src/capability/tool_guard.c src/capability/tool_guard.h
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_tool_guard.c src/capability/tool_guard.c

TEST_NEO_EMBED = tests/test_neo_embed
$(TEST_NEO_EMBED): tests/test_neo_embed.c src/memory/neo_embed.c src/memory/neo_embed.h
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_neo_embed.c src/memory/neo_embed.c $(LDFLAGS)

TEST_NEO_MEMORY = tests/test_neo_memory
$(TEST_NEO_MEMORY): tests/test_neo_memory.c src/memory/neo_memory.c src/memory/neo_embed.c \
		src/core/config.c src/capability/capability_dir.c src/capability/command_tools.c \
		src/dag/dag_dir.c $(TEST_VENDOR)
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_neo_memory.c src/memory/neo_memory.c src/memory/neo_embed.c \
		src/core/config.c src/capability/capability_dir.c src/capability/command_tools.c \
		src/dag/dag_dir.c src/vendor/yyjson.c $(LDFLAGS)

TEST_NEO_MD = tests/test_neo_md_term
$(TEST_NEO_MD): tests/test_neo_md_term.c src/core/neo_md_term.c src/vendor/md4c.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_neo_md_term.c src/core/neo_md_term.c src/vendor/md4c.c

TEST_NEO_SESSION = tests/test_neo_session
$(TEST_NEO_SESSION): tests/test_neo_session.c src/core/neo_session.c src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_neo_session.c src/core/neo_session.c src/vendor/yyjson.c

TEST_CONFIG_ROLES = tests/test_config_roles
$(TEST_CONFIG_ROLES): tests/test_config_roles.c src/core/config.c src/capability/capability_dir.c \
		src/capability/command_tools.c src/dag/dag_dir.c src/core/config.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_config_roles.c src/core/config.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/dag/dag_dir.c src/vendor/yyjson.c

TEST_MULTI_MODEL = tests/test_multi_model
$(TEST_MULTI_MODEL): tests/test_multi_model.c src/core/config.c src/capability/capability_matrix.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/capability/mcp_stdio.c \
		src/dag/dag_dir.c src/core/config.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_multi_model.c src/core/config.c src/capability/capability_matrix.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/capability/mcp_stdio.c \
		src/dag/dag_dir.c src/vendor/yyjson.c

TEST_TELEMETRY_BENCH = tests/test_telemetry_bench
$(TEST_TELEMETRY_BENCH): tests/test_telemetry_bench.c src/core/neo_telemetry.c src/core/neo_events.c src/core/config.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/dag/dag_dir.c \
		src/core/config.h src/core/neo_telemetry.h src/vendor/yyjson.c
	$(CC) $(TEST_CFLAGS) -o $@ tests/test_telemetry_bench.c src/core/neo_telemetry.c src/core/neo_events.c src/core/config.c \
		src/capability/capability_dir.c src/capability/command_tools.c src/dag/dag_dir.c src/vendor/yyjson.c

test: $(TEST_PARSE_CMD) $(TEST_CMD_EXEC) $(TEST_PARSE_DAG) $(TEST_DAG_LOOP) $(TEST_DAG_TMPL) $(TEST_DAG_DAG) $(TEST_DAG_ON_FAIL) $(TEST_DAG_GOVERN) $(TEST_PLAN) $(TEST_CAP_MATRIX) $(TEST_NEO_EVENTS) $(TEST_TOOL_GUARD) $(TEST_NEO_EMBED) $(TEST_NEO_MEMORY) $(TEST_NEO_MD) $(TEST_NEO_SESSION) $(TEST_CONFIG_ROLES) $(TEST_MULTI_MODEL) $(TEST_TELEMETRY_BENCH) neo
	./$(TEST_PARSE_CMD)
	./$(TEST_CMD_EXEC)
	./$(TEST_PARSE_DAG)
	./$(TEST_DAG_LOOP)
	./$(TEST_DAG_TMPL)
	./$(TEST_DAG_DAG)
	./$(TEST_DAG_ON_FAIL)
	./$(TEST_DAG_GOVERN)
	./$(TEST_PLAN)
	./$(TEST_CAP_MATRIX)
	./$(TEST_NEO_EVENTS)
	./$(TEST_NEO_EMBED)
	./$(TEST_NEO_MEMORY)
	./$(TEST_NEO_MD)
	./$(TEST_NEO_SESSION)
	./$(TEST_CONFIG_ROLES)
	./$(TEST_MULTI_MODEL)
	./$(TEST_TELEMETRY_BENCH)
	./tests/cli_capability_matrix.sh
	./tests/test_shell_help.sh
	python3 tests/test_plan_repair.py
	python3 tests/test_project_store.py
	python3 tests/test_tool_hist_compact.py
	python3 tests/test_session_tool_digest.py
	python3 tests/test_dag_multi_model.py
	python3 tests/test_bench_and_failover.py
	python3 tests/test_govern_release.py

test-cli: neo
	./tests/cli_capability_matrix.sh

# 桌面端只通过本机 neo CLI 执行任务；首次运行会按锁文件安装 Electron。
gui: neo
	@test -x desktop/node_modules/.bin/electron || npm --prefix desktop install
	npm --prefix desktop start

test-gui:
	npm --prefix desktop test

# Live planning quality checks call the configured model but never execute a DAG.
test-plan-live: neo
	python3 tests/test_plan_live.py

test-bench-bfcl: neo
	$(BENCH_PYTHON) tests/test_bench_bfcl.py

test-bench-tau: neo
	$(TAU2_PYTHON) tests/test_bench_tau.py

test-bench-swe: neo
	$(SWE_PYTHON) tests/test_bench_swe.py

test-bench-swe-local: neo
	$(SWE_PYTHON) tests/test_bench_swe_local.py

test-bench-gaia: neo
	$(BENCH_PYTHON) tests/test_bench_gaia.py

test-prompts-unit:
	cd tests/prompts/runner && python3 test_score.py && python3 test_judge.py

test-prompts-dry:
	python3 tests/prompts/runner/run.py --corpus tests/prompts/corpus --dry-run

test-prompts: test-prompts-unit
	python3 tests/prompts/runner/run.py --corpus tests/prompts/corpus --limit 50 --out tests/prompts/reports

.PHONY: clean test test-cli test-gui test-plan-live test-bench-bfcl test-bench-tau test-bench-swe test-bench-swe-local test-bench-gaia gui test-prompts test-prompts-unit test-prompts-dry install uninstall

# 安装：二进制进 $(BINDIR)，资产进 $(NEO_SHARE)。
# 装好后 export NEO_HOME=$(NEO_SHARE) 即可在任意项目目录里跑：
# 相对资产路径（capabilities / dags / ./scripts/tools/...）先在运行目录找，
# 找不到就回退到 $NEO_HOME 下。沙箱 root 始终是「运行 neo 的目录」。
# 不写配置、不改仓库文件：配置仍由用户自己给（NEO_CONFIG 或当前目录）。
install: neo
	$(INSTALL) -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(NEO_SHARE)"
	$(INSTALL) -m 0755 neo "$(DESTDIR)$(BINDIR)/neo"
	rm -rf "$(DESTDIR)$(NEO_SHARE)/capabilities" "$(DESTDIR)$(NEO_SHARE)/dags" \
		"$(DESTDIR)$(NEO_SHARE)/scripts" "$(DESTDIR)$(NEO_SHARE)/rules"
	cp -R capabilities dags scripts rules "$(DESTDIR)$(NEO_SHARE)/"
	rm -rf "$(DESTDIR)$(NEO_SHARE)/capabilities/industry" \
		"$(DESTDIR)$(NEO_SHARE)/dags/industry"
	mkdir -p "$(DESTDIR)$(NEO_SHARE)/capabilities/proposed" \
		"$(DESTDIR)$(NEO_SHARE)/dags/proposed" \
		"$(DESTDIR)$(NEO_SHARE)/config"
	@# 配置：已有就保留（不冲掉 api_key）；否则由示例生成，并说明要填 api_key。
	@# 资产写成相对名即可 —— 当前目录找不到时会回退到 $NEO_HOME。
	@if [ -f "$(DESTDIR)$(NEO_SHARE)/config/config.json5" ]; then \
		echo "keep existing $(DESTDIR)$(NEO_SHARE)/config/config.json5"; \
	else \
		cp config/config.json5.example "$(DESTDIR)$(NEO_SHARE)/config/config.json5"; \
		echo "wrote $(DESTDIR)$(NEO_SHARE)/config/config.json5 — 记得填 model.base_url / name / api_key"; \
	fi
	@echo ""
	@echo "installed: $(DESTDIR)$(BINDIR)/neo"
	@echo "assets:    $(DESTDIR)$(NEO_SHARE)"
	@echo ""
	@echo "加进 shell 启动文件（如 ~/.zshrc）："
	@echo "  export NEO_HOME=$(NEO_SHARE)"
	@echo "然后在任意项目目录里直接 neo \"...\"；配置读 \$$NEO_HOME/config/config.json5。"
	@echo "若想用别处的配置：export NEO_CONFIG=/path/to/config.json5"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/neo"
	rm -rf "$(DESTDIR)$(NEO_SHARE)"
