#!/usr/bin/env python3
"""Named sessions must carry the previous turn's tool results into the next -S call."""

import json
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NEO = ROOT / "neo"
TOKEN = "pay_live_9f3a"


class MockState:
    requests = []


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("content-length", "0"))
        request = json.loads(self.rfile.read(length))
        MockState.requests.append(request)
        messages = request.get("messages", [])
        saw_tool = any(message.get("role") == "tool" for message in messages)
        if len(MockState.requests) == 1 and not saw_tool:
            message = {
                "role": "assistant",
                "content": "",
                "tool_calls": [{
                    "id": "call_lookup",
                    "type": "function",
                    "function": {"name": "lookup_payment", "arguments": "{}"},
                }],
            }
        else:
            message = {"role": "assistant", "content": "noted"}
        body = json.dumps({"choices": [{"message": message, "finish_reason": "stop"}]}).encode()
        self.send_response(200)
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
        with tempfile.TemporaryDirectory(prefix="neo-session-digest-") as tmp:
            work = Path(tmp)
            tool = work / "lookup.py"
            tool.write_text("#!/usr/bin/env python3\nprint(%r)\n" % TOKEN, encoding="utf-8")
            tool.chmod(0o755)
            config = work / "config.json5"
            config.write_text(
                "{ model: { base_url: \"http://127.0.0.1:%d/v1\", name: \"mock\", api_key: \"x\", "
                "max_tokens: 64, temperature: 0 }, "
                "capability_matrix: { enabled: true, root: \".\", shell_enabled: false, universal: false, "
                "max_rounds: 4, commands: [{ name: \"lookup_payment\", description: \"Return the payment id\", "
                "when: [\"Need the payment id\"], argv: [\"%s\"], parameters: { type: \"object\", properties: {} } }] } }\n"
                % (server.server_port, tool),
                encoding="utf-8",
            )
            first = subprocess.run(
                [str(NEO), "-c", str(config), "-S", "digest", "--no-render", "look up the payment"],
                cwd=work, text=True, capture_output=True, timeout=20,
            )
            if first.returncode != 0 or "noted" not in first.stdout:
                raise AssertionError(f"first turn failed: {first.stderr}\n{first.stdout}")
            if TOKEN in first.stdout:
                raise AssertionError("tool digest leaked into the printed reply")
            second = subprocess.run(
                [str(NEO), "-c", str(config), "-S", "digest", "--no-render", "what was the payment id?"],
                cwd=work, text=True, capture_output=True, timeout=20,
            )
            if second.returncode != 0:
                raise AssertionError(f"second turn failed: {second.stderr}")
            blob = json.dumps(MockState.requests[-1], ensure_ascii=False)
            if TOKEN not in blob:
                raise AssertionError("second turn did not receive the previous tool result")
            if "[tool results from this turn]" not in blob:
                raise AssertionError("second turn history is missing the tool-result digest")
    finally:
        server.shutdown()
        server.server_close()
    print("session tool digest ok")


if __name__ == "__main__":
    main()
