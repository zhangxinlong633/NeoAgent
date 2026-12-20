#!/usr/bin/env python3
"""Tool-history compaction must never orphan tool results (local OpenAI-compatible mock).

The mock enforces the OpenAI rule that every role=tool message answers a tool_call id announced by an
earlier assistant message in the same request, and answers HTTP 400 otherwise (as DeepSeek does).
"""

import json
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
ROUNDS = 8
PARALLEL = 3


class MockState:
    requests = 0
    violations = []


def orphan_tool_ids(messages):
    announced = set()
    orphans = []
    for message in messages:
        if message.get("role") == "assistant":
            announced.update(call["id"] for call in message.get("tool_calls") or [])
        elif message.get("role") == "tool" and message.get("tool_call_id") not in announced:
            orphans.append(message.get("tool_call_id"))
    return orphans


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("content-length", "0"))
        request = json.loads(self.rfile.read(length))
        index = MockState.requests
        MockState.requests += 1
        orphans = orphan_tool_ids(request.get("messages", []))
        if orphans:
            MockState.violations.append((index, orphans))
            self.reply(400, {"error": {"message": "Messages with role 'tool' must be a response to a "
                                                  "preceding message with 'tool_calls'"}})
            return
        if index < ROUNDS:
            calls = [{
                "id": f"call_{index}_{i}",
                "type": "function",
                "function": {"name": "read_file", "arguments": json.dumps({"path": f"notes/{i}.txt"})},
            } for i in range(PARALLEL)]
            message = {"role": "assistant", "content": "", "tool_calls": calls}
        else:
            message = {"role": "assistant", "content": "done"}
        self.reply(200, {"choices": [{"message": message, "finish_reason": "stop"}]})

    def reply(self, status, payload):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


def main():
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix="neo-hist-compact-") as tmp:
            work = Path(tmp)
            (work / "notes").mkdir()
            for i in range(PARALLEL):
                (work / "notes" / f"{i}.txt").write_text(f"note {i}: " + "x" * 400 + "\n", encoding="utf-8")
            config = work / "config.json5"
            # context_chars 很小：几乎每轮都触发压缩，切点会落在并行 tool 结果之间。
            config.write_text(
                "{ model: { base_url: \"http://127.0.0.1:%d/v1\", name: \"mock\", api_key: \"x\", "
                "max_tokens: 256, temperature: 0 }, "
                "capability_matrix: { enabled: true, root: \".\", shell_enabled: false, universal: false, "
                "max_rounds: 20, context_chars: 3000 } }\n" % server.server_port,
                encoding="utf-8",
            )
            proc = subprocess.run([str(NEO), "-c", str(config), "-j", "--no-render", "read the notes"],
                                  cwd=work, text=True, capture_output=True, timeout=60)
            if MockState.violations:
                raise AssertionError(f"orphaned tool results sent: {MockState.violations}\n{proc.stderr[-2000:]}")
            if "tool history compacted" not in proc.stderr:
                raise AssertionError(f"compaction never triggered:\n{proc.stderr[-2000:]}")
            if proc.returncode != 0 or MockState.requests != ROUNDS + 1:
                raise AssertionError(f"rc={proc.returncode} requests={MockState.requests}\n{proc.stderr[-2000:]}")
    finally:
        server.shutdown()
        server.server_close()
    print("tool history compaction ok")


if __name__ == "__main__":
    main()
