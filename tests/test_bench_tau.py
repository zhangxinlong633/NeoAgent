#!/usr/bin/env python3
"""τ²-bench adapter for Neo (airline / retail text domains).

Neo answers each simulated-user turn with its normal tool loop. Its tool calls run against a
shadow copy of the domain toolkit through a local bridge; the adapter then replays the same
calls, in order, to the official τ² orchestrator so the official evaluator scores the real
trajectory. Domain tools are deterministic, so the shadow and the real environment stay equal.

Must run with the τ²-bench virtualenv python (see tests/README.md).
"""

from __future__ import annotations

import argparse
import copy
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Optional

from pydantic import BaseModel, Field

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
BRIDGE_TOOL = ROOT / "tests" / "fixtures" / "bin" / "tau2_bridge.py"

from tau2.agent.base_agent import HalfDuplexAgent  # noqa: E402
from tau2.data_model.message import (  # noqa: E402
    AssistantMessage,
    MultiToolMessage,
    ToolCall,
    ToolMessage,
    UserMessage,
)
from tau2.environment.environment import Environment  # noqa: E402
from tau2.registry import registry  # noqa: E402

AGENT_INSTRUCTION = (
    "You are a customer service agent that helps the user according to the policy below. "
    "Use the domain tools to look up and change records. Follow the policy strictly.\n\n"
)


def config_field(text: str, key: str) -> str:
    match = re.search(r"\b" + re.escape(key) + r"\s*:\s*[\"']([^\"']*)[\"']", text)
    return match.group(1) if match else ""


def load_model_settings(config_path: Path):
    text = config_path.read_text(encoding="utf-8", errors="replace")
    base_url = config_field(text, "base_url")
    name = os.environ.get("NEO_MODEL") or config_field(text, "name")
    key = os.environ.get("NEO_API_KEY") or config_field(text, "api_key")
    if not base_url or not name or not key:
        raise RuntimeError("τ²-bench requires configured base_url, model name, and API key")
    return base_url, name, key


class Bridge:
    """本地桥：Neo 的命令工具把调用 POST 过来，在影子 toolkit 上执行并记录，供随后重放。"""

    def __init__(self, toolkit):
        self.toolkit = toolkit
        self.calls: list[dict] = []
        self.lock = threading.Lock()
        bridge = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):  # noqa: N802
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                content = bridge.call(body.get("name", ""), body.get("arguments") or {})
                data = json.dumps({"content": content}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *args):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}/call"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def call(self, name: str, arguments: dict) -> str:
        # 与 Environment.get_response 同一套异常与序列化规则，保证重放时内容一致。
        with self.lock:
            try:
                resp = self.toolkit.use_tool(tool_name=name, **arguments)
            except Exception as error:  # noqa: BLE001
                resp = f"Error: {error}"
            content = Environment.to_json_str(resp)
            self.calls.append({"name": name, "arguments": arguments, "content": content})
            return content

    def close(self):
        self.server.shutdown()
        self.server.server_close()


class NeoAgentState(BaseModel):
    pending: list[dict] = Field(default_factory=list)
    final_text: str = ""
    turns: int = 0
    last_expected: Optional[str] = None


class NeoAgent(HalfDuplexAgent[NeoAgentState]):
    """把 Neo CLI 包成 τ² half-duplex agent：一条用户消息 → 一次 Neo turn → 若干重放调用 + 一条回复。"""

    def __init__(self, tools, domain_policy: str, settings: dict):
        super().__init__(tools=tools, domain_policy=domain_policy)
        self.settings = settings
        real_toolkit = tools[0]._func.__self__
        self.bridge = Bridge(copy.deepcopy(real_toolkit))
        self.tmp = tempfile.TemporaryDirectory(prefix="neo-tau2-")
        workdir = Path(self.tmp.name)
        self.workspace = workdir / "workspace"
        self.workspace.mkdir()
        policy = workdir / "policy.md"
        policy.write_text(AGENT_INSTRUCTION + domain_policy, encoding="utf-8")
        self.config = workdir / "config.json5"
        self.config.write_text(
            json.dumps(self.make_config(tools, policy), ensure_ascii=False, indent=2), encoding="utf-8"
        )
        self.log: list[dict] = []
        self.divergences = 0

    def make_config(self, tools, policy: Path) -> dict:
        commands = []
        for tool in tools:
            function = tool.openai_schema["function"]
            description = function.get("description", "")
            commands.append({
                "name": function["name"],
                "description": description,
                "when": description.split("\n")[0][:200],
                "argv": [str(BRIDGE_TOOL), self.bridge.url],
                "timeout_sec": 60,
                "max_output_bytes": 65536,
                "pass_args": "env",
                "parameters": function.get("parameters", {"type": "object", "properties": {}}),
            })
        return {
            "model": {
                "base_url": self.settings["base_url"],
                "name": self.settings["model"],
                "max_tokens": 4096,
                "temperature": 0.0,
            },
            "rules": {"paths": [str(policy)], "max_chars_per_file": 60000},
            "capability_matrix": {
                "enabled": True,
                "root": ".",
                "shell_enabled": False,
                "universal": False,
                "max_rounds": self.settings["max_rounds"],
                "commands": commands,
            },
            "session": {"max_turns": 200},
        }

    def get_init_state(self, message_history=None) -> NeoAgentState:
        return NeoAgentState()

    def run_neo(self, text: str) -> str:
        env = dict(os.environ)
        env["NEO_API_KEY"] = self.settings["api_key"]
        self.bridge.calls = []
        started = time.monotonic()
        try:
            proc = subprocess.run(
                [str(NEO), "-c", str(self.config), "-j", "--no-render", "-S", "tau2", text],
                cwd=self.workspace, env=env, text=True, capture_output=True,
                timeout=self.settings["turn_timeout"],
            )
        except subprocess.TimeoutExpired:
            # 单轮超时记为该 turn 失败，避免整场仿真变成 infrastructure_error、丢掉已完成轨迹。
            self.log.append({
                "user": text, "reply": "", "calls": [c["name"] for c in self.bridge.calls],
                "returncode": None, "elapsed_sec": round(time.monotonic() - started, 2),
                "stderr": f"neo timed out after {self.settings['turn_timeout']}s",
            })
            return "Sorry, I could not finish that request in time. Could you repeat it?"
        reply = ""
        try:
            data = json.loads(proc.stdout)
            reply = data["choices"][0]["message"]["content"] if "choices" in data else ""
        except (json.JSONDecodeError, KeyError, IndexError):
            pass
        self.log.append({
            "user": text, "reply": reply, "calls": [c["name"] for c in self.bridge.calls],
            "returncode": proc.returncode, "elapsed_sec": round(time.monotonic() - started, 2),
            "stderr": proc.stderr[-1500:] if proc.returncode != 0 else "",
        })
        return reply or "Sorry, I could not process that request. Could you repeat it?"

    def generate_next_message(self, message, state: NeoAgentState):
        if isinstance(message, UserMessage):
            state.final_text = self.run_neo(message.content or "")
            state.pending = list(self.bridge.calls)
            state.turns += 1
        elif isinstance(message, (ToolMessage, MultiToolMessage)):
            replayed = message.tool_messages if isinstance(message, MultiToolMessage) else [message]
            for item in replayed:
                if state.last_expected is not None and item.content != state.last_expected:
                    self.divergences += 1
                    print(f"WARN shadow/real tool output diverged for {item.id}", file=sys.stderr)
        if state.pending:
            call = state.pending.pop(0)
            state.last_expected = call["content"]
            tool_call = ToolCall(
                id=f"neo_{state.turns}_{len(self.log)}_{len(state.pending)}",
                name=call["name"], arguments=call["arguments"],
            )
            return AssistantMessage(role="assistant", content=None, tool_calls=[tool_call]), state
        return AssistantMessage(role="assistant", content=state.final_text), state

    def stop(self, message=None, state=None):
        self.bridge.close()


AGENTS: list[NeoAgent] = []


def make_factory(settings: dict):
    def create_neo_agent(tools, domain_policy, **kwargs):
        agent = NeoAgent(tools=tools, domain_policy=domain_policy, settings=settings)
        AGENTS.append(agent)
        return agent

    return create_neo_agent


def main() -> int:
    parser = argparse.ArgumentParser(description="Run τ²-bench text domains through Neo")
    parser.add_argument("--config", default=str(ROOT / "config" / "config.json5"))
    parser.add_argument("--domain", default="airline", choices=["airline", "retail"])
    parser.add_argument("--split", default="test")
    parser.add_argument("--task-id", action="append", default=[])
    parser.add_argument("--num-tasks", type=int, default=0)
    parser.add_argument("--user-llm", default="", help="litellm model id for the user simulator")
    parser.add_argument("--concurrency", type=int, default=3)
    parser.add_argument("--max-rounds", type=int, default=20)
    parser.add_argument("--turn-timeout", type=int, default=300)
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    from tau2 import TextRunConfig
    from tau2.runner import run_domain

    base_url, model, api_key = load_model_settings(Path(args.config).resolve())
    settings = {
        "base_url": base_url, "model": model, "api_key": api_key,
        "max_rounds": args.max_rounds, "turn_timeout": args.turn_timeout,
    }
    # 模拟用户与 Neo 用同一服务商；密钥只进本进程环境，不写报告。
    if "deepseek" in base_url:
        os.environ.setdefault("DEEPSEEK_API_KEY", api_key)
        user_llm = args.user_llm or f"deepseek/{model}"
    else:
        os.environ.setdefault("OPENAI_API_KEY", api_key)
        os.environ.setdefault("OPENAI_API_BASE", base_url)
        user_llm = args.user_llm or f"openai/{model}"

    # retail 有自然语言断言，官方默认评审模型是 OpenAI 的 gpt-5.4-mini。
    # 本机没有 OpenAI key，评审改用与模拟用户相同的模型；模块在 import 时绑定了默认值，必须改 evaluator 上的名字。
    import tau2.evaluator.evaluator_nl_assertions as nl_eval
    nl_eval.DEFAULT_LLM_NL_ASSERTIONS = user_llm
    nl_eval.DEFAULT_LLM_NL_ASSERTIONS_ARGS = {"temperature": 0.0}

    registry.register_agent_factory(make_factory(settings), "neo_agent")
    save_dir = Path(tempfile.mkdtemp(prefix="neo-tau2-run-"))
    config = TextRunConfig(
        domain=args.domain,
        agent="neo_agent",
        llm_agent=f"neo/{model}",
        llm_args_agent={},
        user="user_simulator",
        llm_user=user_llm,
        llm_args_user={"temperature": 0.0},
        task_split_name=args.split,
        task_ids=args.task_id or None,
        num_tasks=args.num_tasks or None,
        max_concurrency=args.concurrency,
        communicate_scoring={"scorer": "substring"},
        save_to=str(save_dir / "results"),
        log_level="ERROR",
    )
    started = time.monotonic()
    results = run_domain(config)
    rows = []
    for sim in results.simulations:
        reward = sim.reward_info.reward if sim.reward_info else 0.0
        rows.append({
            "task_id": sim.task_id,
            "reward": reward,
            "termination": getattr(sim.termination_reason, "value", str(sim.termination_reason)),
            "messages": len(sim.messages or []),
            "db_match": getattr(getattr(sim.reward_info, "db_check", None), "db_match", None),
            "note": (sim.reward_info.info or {}).get("note") if sim.reward_info else None,
        })
    passed = sum(1 for row in rows if row["reward"] >= 1.0)
    report = {
        "benchmark": "tau2-bench",
        "domain": args.domain,
        "split": args.split,
        "agent_model": model,
        "user_model": user_llm,
        "nl_assertion_model": user_llm,
        "communicate_scorer": "substring",
        "passed": passed,
        "total": len(rows),
        "elapsed_sec": round(time.monotonic() - started, 1),
        "results": sorted(rows, key=lambda row: int(row["task_id"]) if str(row["task_id"]).isdigit() else 0),
        "shadow_divergences": sum(agent.divergences for agent in AGENTS),
        "neo_turns": [agent.log for agent in AGENTS],
        "tau2_results_dir": str(save_dir),
    }
    out = Path(args.out) if args.out else Path("/tmp") / f"neo-tau2-{args.domain}-{int(time.time())}.json"
    out.write_text(json.dumps(report, ensure_ascii=False, indent=2, default=str) + "\n", encoding="utf-8")
    print(json.dumps({"passed": passed, "total": len(rows), "report": str(out)}, ensure_ascii=False))
    return 0 if passed == len(rows) else 1


if __name__ == "__main__":
    raise SystemExit(main())
