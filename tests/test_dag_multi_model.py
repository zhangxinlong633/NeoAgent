#!/usr/bin/env python3
"""
端到端验证 Neo 多模型池、Model Driver、min_tier 路由、validate 门禁与 escalate_to 升级。
使用本机随机端口 Mock OpenAI HTTP 服务，不访问外网、不消耗真实 API 额度。
"""

import http.server
import json
import os
import subprocess
import tempfile
import threading


class MockState:
    def __init__(self):
        self.calls = []


def make_handler(state: MockState):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length).decode("utf-8", errors="replace")
            req = json.loads(raw)
            model = req.get("model", "")
            msgs = req.get("messages", [])
            sys_txt = msgs[0]["content"] if msgs else ""
            user_txt = msgs[-1]["content"] if msgs else ""
            state.calls.append({"model": model, "sys": sys_txt, "user": user_txt})

            if model == "weak-model":
                # 弱模型始终吐坏 JSON，用于触发本地重试 + escalate_to 升级
                content = "sorry not json at all"
            elif model == "strong-model":
                # 强模型返回带围栏的合法 JSON，满足 validate.json + validate.contains
                content = '```json\n{"status": "ok", "by": "strong-model"}\n```'
            else:
                content = '{"status": "unknown"}'

            body = json.dumps({
                "id": "mock-1",
                "object": "chat.completion",
                "choices": [{"index": 0, "message": {"role": "assistant", "content": content}, "finish_reason": "stop"}],
            }).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    return Handler


def main():
    state = MockState()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), make_handler(state))
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        with tempfile.TemporaryDirectory() as td:
            cfg_path = os.path.join(td, "cfg.json5")
            tel_path = os.path.join(td, "telemetry.jsonl")
            cfg = f"""
{{
  default_model: "worker",
  telemetry: {{ enabled: true, path: "{tel_path}" }},
  models: {{
    worker: {{
      provider: "mock",
      base_url: "http://127.0.0.1:{port}/v1",
      name: "weak-model",
      api_key: "test",
      tier: 1,
      driver: {{ prompt_style: "scaffolded", edit_mode: "edit_file" }},
    }},
    planner: {{
      provider: "mock",
      base_url: "http://127.0.0.1:{port}/v1",
      name: "strong-model",
      api_key: "test",
      tier: 4,
      driver: {{ prompt_style: "concise", edit_mode: "patch" }},
    }},
  }},
  roles: {{
    checker: {{ model: "worker", prompt: "只输出 JSON 状态。" }},
  }},
  capability_matrix: {{ enabled: false }},
  dags: [
    {{
      name: "escalate_demo",
      description: "weak fails validation then escalates to strong",
      steps: [
        {{
          id: "s1",
          type: "llm",
          tools: "off",
          role: "checker",
          retry: {{ max: 1 }},
          escalate_to: "planner",
          validate: {{ json: true, contains: ["status", "ok"] }},
          prompt: "return status json",
        }},
      ],
    }},
    {{
      name: "tier_route_demo",
      description: "min_tier=4 routes directly from worker(L1) to planner(L4)",
      steps: [
        {{
          id: "s1",
          type: "llm",
          tools: "off",
          model: "worker",
          min_tier: 4,
          validate: {{ json: true }},
          prompt: "high tier task",
        }},
      ],
    }},
  ],
}}
"""
            with open(cfg_path, "w", encoding="utf-8") as f:
                f.write(cfg)

            # 场景 1：弱模型校验失败 -> 局部带反馈重试 1 次 -> 自动升级至 planner 成功
            p1 = subprocess.run(
                ["./neo", "-c", cfg_path, "dag", "run", "escalate_demo"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p1.returncode == 0, f"escalate_demo failed: rc={p1.returncode} err={p1.stderr}"
            assert "strong-model" in p1.stdout, f"unexpected stdout: {p1.stdout}"
            models_called = [c["model"] for c in state.calls]
            assert models_called == ["weak-model", "weak-model", "strong-model"], (
                f"expected 2 weak + 1 strong calls, got {models_called}"
            )
            assert "Model Driver (scaffolded)" in state.calls[0]["sys"], "missing scaffolded driver hint"
            assert "[Validation feedback]" in state.calls[1]["user"], "missing validation feedback on retry"
            assert "Model Driver (concise)" in state.calls[2]["sys"], "missing concise driver hint on planner"

            # 场景 2：min_tier=4 直接在池内跳过 worker(L1) 路由到 planner(L4)
            state.calls.clear()
            p2 = subprocess.run(
                ["./neo", "-c", cfg_path, "dag", "run", "tier_route_demo"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p2.returncode == 0, f"tier_route_demo failed: rc={p2.returncode} err={p2.stderr}"
            assert [c["model"] for c in state.calls] == ["strong-model"], (
                f"expected direct tier routing to strong-model, got {[c['model'] for c in state.calls]}"
            )

            # 场景 3：无达标模型时 min_tier 门控明确阻断
            cfg_block = os.path.join(td, "block.json5")
            with open(cfg_block, "w", encoding="utf-8") as f:
                f.write(
                    f"""{{
  default_model: "worker",
  models: {{
    worker: {{ base_url: "http://127.0.0.1:{port}/v1", name: "weak-model", tier: 1 }},
  }},
  capability_matrix: {{ enabled: false }},
  dags: [{{
    name: "blocked_dag",
    steps: [{{ id: "s1", type: "llm", tools: "off", min_tier: 3, prompt: "need L3" }}],
  }}],
}}"""
                )
            state.calls.clear()
            p3 = subprocess.run(
                ["./neo", "-c", cfg_block, "dag", "run", "blocked_dag"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p3.returncode != 0, "expected blocked_dag to fail when no tier>=3 model exists"
            assert "requires min_tier L3" in p3.stderr, f"missing tier block reason: {p3.stderr}"
            assert len(state.calls) == 0, "blocked step should not invoke LLM"

            print("dag multi-model routing & escalation ok")
    finally:
        srv.shutdown()


if __name__ == "__main__":
    main()
