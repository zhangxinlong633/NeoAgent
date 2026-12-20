#!/usr/bin/env python3
"""Planner repair integration test against a local OpenAI-compatible mock."""

import json
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"


def plan_payload(step_type="llm"):
    return {
        "plan": {
            "objective": "给出可验证的最小计划",
            "constraints": ["不修改文件"],
            "assumptions": [],
            "acceptance": ["输出一个有效 DAG"],
            "budget": {"max_steps": 2},
        },
        "dags": [{
            "name": "planned",
            "steps": [{
                "id": "work",
                "type": step_type,
                "prompt": "完成最小工作并输出结果",
                "tools": "off",
            }],
        }],
    }


VALID = plan_payload()
NO_CONTRACT = {"dags": VALID["dags"]}
BAD_MATERIALIZE = plan_payload()
BAD_MATERIALIZE["dags"][0]["requires"] = ["capability_that_does_not_exist"]


class MockState:
    replies = []
    requests = 0


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("content-length", "0"))
        self.rfile.read(length)
        index = MockState.requests
        MockState.requests += 1
        payload = MockState.replies[min(index, len(MockState.replies) - 1)]
        content = payload if isinstance(payload, str) else json.dumps(payload, ensure_ascii=False)
        body = json.dumps({
            "choices": [{"message": {"role": "assistant", "content": content}}],
        }, ensure_ascii=False).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


def run_case(server, config, replies):
    MockState.replies = replies
    MockState.requests = 0
    proc = subprocess.run(
        [str(NEO), "-c", str(config), "plan", "修复测试并给出可验证结果"],
        cwd=ROOT,
        text=True,
        capture_output=True,
        timeout=20,
    )
    if proc.returncode != 0:
        raise AssertionError(f"neo plan failed: {proc.stderr}\n{proc.stdout}")
    data = json.loads(proc.stdout)
    if not data.get("plan", {}).get("plan_id"):
        raise AssertionError(f"missing plan metadata: {proc.stdout}")
    if MockState.requests != 2:
        raise AssertionError(f"expected one repair request, got {MockState.requests}")


def main():
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix="neo-plan-repair-") as tmp:
            config = Path(tmp) / "config.json5"
            config.write_text(
                "{ model: { base_url: \"http://127.0.0.1:%d/v1\", name: \"mock\", "
                "api_key: \"x\", max_tokens: 256, temperature: 0.1 }, "
                "capability_matrix: { enabled: false }, plan: { target_steps: 4 } }\n"
                % server.server_port
            )
            run_case(server, config, [NO_CONTRACT, VALID])
            run_case(server, config, [BAD_MATERIALIZE, VALID])
    finally:
        server.shutdown()
        server.server_close()
    print("plan repair ok")


if __name__ == "__main__":
    main()
