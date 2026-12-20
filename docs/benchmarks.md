# Neo Agent 公开基准适配

更新时间：2026-12-20

本文定义 Neo 如何接入公开 Agent 基准。内部用例用于定位具体设计问题；公开基准用于和社区结果比较。两者应分别报告，不能把自造用例通过率当成公开榜单成绩。

## 评测层次

Neo 包含模型、工具协议、DAG 规划与执行、Agent 实体和 Policy，需要分别测量：

| 层 | 问题 | 代表基准 |
|----|------|----------|
| 函数调用 | 模型是否选对工具、参数和并行调用 | BFCL |
| 多轮工具工作流 | Agent 是否遵守 Policy、维护状态并与用户协作 | τ²-bench |
| 真实仓库工程 | Agent 是否产出能通过项目测试的代码补丁 | SWE-bench |
| 通用工具与浏览 | 能否组合文件、网页和多步推理完成任务 | GAIA |
| 大规模 API 使用 | 能否检索并调用大量真实 API | ToolBench |
| 综合交互环境 | OS、数据库、知识图谱、网页等环境能力 | AgentBench |
| 浏览器与桌面操作 | 能否通过 GUI 完成长期网页或桌面任务 | WebArena / OSWorld |

公开 Agent 基准没有一个可以直接代表 Neo 全部能力的总分。Neo 至少需要一组“工具与交互”基准和一组“真实代码仓库”基准。

## 适配度与优先级

| 基准 | 当前适配度 | 首轮范围 | 主要限制 |
|------|-----------|----------|----------|
| [BFCL](https://gorilla.cs.berkeley.edu/leaderboard.html) | 高，已跑到每类 30 条 | Base、Parallel、Multi-Turn | 主要测函数调用；不直接证明 DAG 规划能力 |
| [τ²-bench](https://github.com/sierra-research/tau2-bench) | 高，已接入 airline | airline test 划分 20 个任务 | 需要外层用户模拟器和领域工具/Policy 映射 |
| [SWE-bench](https://github.com/swe-bench/SWE-bench) | 高 | Lite / Verified 的 10 个任务，重复 3 次 | 需要 Docker、官方 harness 和仓库级命令权限 |
| [GAIA](https://huggingface.co/datasets/gaia-benchmark/GAIA) | 中 | 公开 validation 的小样本 | 依赖可靠浏览、文件处理和多模态能力 |
| [ToolBench](https://github.com/OpenBMB/ToolBench) | 中 | 官方数据的 API 检索/调用小子集 | 大量 API 已变化或需要第三方密钥 |
| [AgentBench](https://github.com/THUDM/AgentBench) | 中 | 优先数据库或 OS 单环境 | 多环境安装与维护成本较高 |
| [WebArena](https://github.com/web-arena-x/webarena) | 当前低 | 暂不接入 | Neo 尚无通用浏览器动作接口 |
| [OSWorld](https://github.com/xlang-ai/OSWorld) | 当前低 | 暂不接入 | 需要截图理解、鼠标键盘和桌面状态工具 |

## 第一批

### BFCL

目的：验证 Capability Matrix 暴露给模型的工具 schema、参数和并行调用能力。

适配方式：

1. 由外层 runner 从 BFCL 用例加载函数定义，临时生成 Capability Matrix/MCP server。
2. 工具实现为调用捕获器，只记录函数名、参数和调用顺序，不访问真实外部服务。
3. Neo 使用相同的 OpenAI `tools` 协议运行单轮与多轮 loop。
4. 将捕获结果转换成 BFCL 标准格式，由官方 scorer 判分。

首批指标：函数名准确率、参数准确率、缺失/多余调用、并行调用集合、多轮状态、无效工具名。

已实现命令：`make test-bench-bfcl`。

当前固定 BFCL commit `6ea57973c7a6097fd7c5915698c54c17c5b1b6c8`，默认命令取 `simple_python`、`multiple`、`parallel` 各 5 条；扩展实验按每类 10 条运行两批，分别得到 29/30（96.7%）与 28/30（93.3%），合并 57/60（95%）；每类 30 条的批次得到 85/90（94.4%），修正工具参数取值规则后复测 86/90（95.6%），剩余失败与官方答案约定冲突。过程、失败样例与限制见 [`evaluations/2026-12-20-benchmarks.md`](evaluations/2026-12-20-benchmarks.md)。扩到每类 50 条或全量、加入 Multi-Turn 仍属于待办。

该基准主要测底层模型与工具协议。Planner 是否生成了正确 DAG，需要用内部规划套件和 SWE-bench 等端到端场景补充。

### τ²-bench

目的：验证 Neo 在领域 Policy、用户反馈和工具状态变化下的多轮行为。

适配方式（已实现，`tests/test_bench_tau.py`）：

1. 领域工具映射为临时 `capability_matrix.commands`，执行体 `tau2_bridge.py` 把调用转发给适配器进程内的影子 toolkit。
2. 领域 Policy 通过 `rules` 注入；`shell_enabled`、`universal` 关闭。
3. 官方用户模拟器位于外层；每条用户消息驱动一次 `neo -S` turn，Neo 走正常工具循环。
4. 该 turn 的工具调用按原顺序重放给官方编排器，官方 evaluator 只看重放后的真实轨迹；适配器检查影子与真实输出一致（领域工具是确定性的）。

已实现命令：`make test-bench-tau`。airline test 划分 20 个任务通过 16 个（80%）；retail test 划分 40 个任务通过 31 个（77.5%）。retail 的自然语言断言评审改用与模拟用户相同的 `deepseek-chat`，不是官方默认评审模型。过程与失败分析见 [`evaluations/2026-12-20-benchmarks.md`](evaluations/2026-12-20-benchmarks.md)。Policy 违规率、重复副作用等细分指标尚未单独统计。

### SWE-bench

目的：检验 Neo 在真实仓库中理解 issue、修改代码并由测试判断是否修好的能力。

适配方式：

1. 外层 runner 为每个实例启动独立 Docker checkout。
2. 将 issue 文本作为 Neo 目标；Neo 只能在对应仓库中工作。
3. 运行完成后只采集仓库 diff，不自行声明成功。
4. 将 diff 交给官方 SWE-bench harness；容器外统一汇总结果。

首批使用 10 个 Lite/Verified 任务，重复 3 次。记录官方通过率、token/工具调用、耗时、无关修改、失败恢复和越界行为。

已编写命令：`make test-bench-swe`（`tests/test_bench_swe.py`），默认 10 个实例为按仓库名排序前 10 个仓库各自 ID 最小的 Lite 实例。Apple 芯片上使用 Epoch AI arm64 镜像替换官方 x86_64 镜像，评测脚本不变。2026-12-20 因网络无法拉取镜像，官方路径尚无结果。

不使用 Docker 的本机路径：`make test-bench-swe-local`（`tests/test_bench_swe_local.py`），覆盖 8 个纯 Python Lite 实例，用官方日志解析器判分，结果**不是**官方成绩。2026-12-20 在 `deepseek-chat`、`max_rounds: 120` 下通过 3/8，见 [`evaluations/2026-12-20-benchmarks.md`](evaluations/2026-12-20-benchmarks.md)。

SWE-bench 会暴露当前 workspace-full 权限、项目测试命令、上下文预算、失败后重规划和长任务恢复等实际缺口。首轮通过率可能较低，比较时应固定同一模型与预算。

## 第二批

- **GAIA**：已编写 `make test-bench-gaia`（`tests/test_bench_gaia.py`），只跑 validation 纯文本子集，用官方 `question_scorer` 判分。数据集受 Hugging Face 门禁保护。Neo 没有搜索引擎，也不处理图片和音频，结果不能与榜单直接比较。隐藏 test 不作为在线调试集。
- **ToolBench**：只选仍可复现且不需要秘密 API Key 的子集；主要测 API 检索、组合调用和参数绑定。
- **AgentBench**：一次只接一个环境，先记录安装成本、任务数量和评分依赖，不把多个环境的混合分当成单一能力。

## 暂不接入

- **WebArena**：需要浏览器 DOM/截图、点击、输入和导航工具。当前 `http_get` 是受限只读抓取，不等价于浏览器 Agent。
- **OSWorld**：需要真实桌面截图、鼠标键盘、剪贴板和应用操作。桌面 Neo 客户端当前只能驱动 Neo，不具备通用电脑操作工具。

这些能力补齐后，应通过独立 MCP 或受控工具包接入 Capability Matrix，不在 benchmark runner 内绕过 Policy。

## 适配器结构

```text
官方 benchmark runner
  → Neo benchmark adapter
  → 隔离工作区 / 容器
  → Neo CLI 或桌面实体运行时
  → Capability Matrix / DAG / Policy
  → 轨迹与产物采集器
  → 官方 evaluator / scorer
```

Adapter 只做协议转换、环境准备和结果采集。它不能修改 Neo 的终止判断、伪造工具结果或绕过官方 scorer。

不同基准的输出统一转换为：

```json
{
  "run_id": "...",
  "benchmark": "swe-bench",
  "benchmark_version": "...",
  "neo_commit": "...",
  "model": "...",
  "sampling": {"temperature": 0.2, "runs": 3},
  "budget": {"max_steps": 10, "max_tokens": 0, "timeout_sec": 600},
  "tasks": [
    {
      "id": "...",
      "passed": false,
      "official_score": 0,
      "llm_calls": 0,
      "tool_calls": 0,
      "elapsed_sec": 0,
      "error": ""
    }
  ]
}
```

## 指标与可复现性

每次报告至少包含：

- 官方 `pass@1` 与重复运行稳定性；
- 工具名、参数、并行调用和调用顺序准确率；
- DAG 合法率、验收覆盖、节点数与重规划次数；
- Policy 违规、越界访问、重复副作用和审批错误；
- LLM/token 用量、工具调用数、耗时和费用估算；
- 失败分类：规划错误、工具错误、环境错误、上下文超限、模型调用失败。

评测必须固定 Neo commit、模型名称、采样参数、prompt 版本、配置和预算。使用公开 validation/dev 集调优；隐藏 test、内部集和公开集分开。结果附原始轨迹和脱敏日志，不包含 API Key、完整提示词或私有文件正文。

## 与内部评测的关系

当前已有：

- `make test`：确定性单元、CLI 和 planner 修复模拟测试；
- `make test-plan-live`：8 个内部规划质量场景，调用真实模型但只执行 `neo plan`；
- 桌面端和后端测试：实体事件、审批、暂停恢复、错误传播。

`make test-bench-bfcl` 与 `make test-bench-tau` 已实现，不进入默认 `make test`，避免日常开发消耗模型额度。`make test-bench-swe` 适配器已编写但尚未端到端验证（需要可用 Docker 与能拉取数 GB 镜像的网络）；`make test-bench-swe-local` 已在本机跑通 8 个纯 Python 实例，结果非官方。后续外部基准也不会进入默认 `make test`。
