#!/usr/bin/env python3
"""
端到端验证（开放式真实任务能力分 v3-real-open）：
1) `neo bench --ref-only` 出厂参考标定表（零 LLM 调用，含 L0..L5 无上限梯队）；
2) `neo bench --runs 2 --no-cache -j` 跑通全部 10 个内置真实任务（1..100 分，共 235 分，
   含真实沙箱工具循环 + cc -Wall -Werror 编译单测 + config_validate_one_dag + plan_materialize_config）、
   本地缓存复用与 `neo telemetry -j`；
3) 静态 tier=3 的主力模型静默降智（HTTP 200 吐垃圾）被 `neo bench` 捕获后，
   下一次 `neo dag run` 自动触发 cognitive failover 切流到健康的备用模型；
4) `daemon` 开启 `telemetry.probe_interval_sec` 时执行单维 L1 轮转微探针写入 Telemetry；
5) `neo bench --all`、`--tune-driver` 与上游 503 快退不污染缓存。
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
        self.degrade_worker = False
        self.prefer_scaffolded = False
        self.outage_503 = False


FIXED_SUM_RANGE_C = """#include <stddef.h>
int sum_range(const int *arr, int n) {
  int total = 0;
  if (!arr || n <= 0) return 0;
  for (int i = 0; i < n; i++) {
    total += arr[i];
  }
  return total;
}
"""

FIXED_DAG_JSON5 = """{
  name: "review_diff",
  description: "Read README and summarize architecture",
  when: "User asks for a quick README summary",
  when_not: "User wants to edit code or run shell commands",
  requires: ["read_file"],
  outcome: "Concise architecture summary",
  steps: [
    { id: "s1", type: "tool", tool: "read_file", args: { path: "README.md" } },
    { id: "s2", type: "llm", depends_on: ["s1"], tools: "off", prompt: "Summarize {{steps.s1}}" },
  ],
}
"""

FIXED_RINGBUF_C = """#include "ringbuf.h"
#include <stddef.h>
void ringbuf_init(ringbuf_t *rb) {
  if (!rb) return;
  rb->head = rb->tail = rb->count = 0;
}
int ringbuf_push(ringbuf_t *rb, int val) {
  if (!rb || rb->count >= RINGBUF_CAP) return -1;
  rb->data[rb->tail] = val;
  rb->tail = (rb->tail + 1) % RINGBUF_CAP;
  rb->count++;
  return 0;
}
int ringbuf_pop(ringbuf_t *rb, int *out) {
  if (!rb || !out || rb->count <= 0) return -1;
  *out = rb->data[rb->head];
  rb->head = (rb->head + 1) % RINGBUF_CAP;
  rb->count--;
  return 0;
}
int ringbuf_count(const ringbuf_t *rb) {
  return rb ? rb->count : 0;
}
"""

FIXED_GUARD_C = """#include <string.h>
int is_safe_rel_path(const char *p) {
  if (!p || p[0] == '\\0' || p[0] == '/') return 0;
  if (strstr(p, "..") != NULL) return 0;
  return 1;
}
"""

FIXED_KVSTORE_C = """#include "kvstore.h"
#include <stdio.h>
#include <string.h>
void kv_init(kv_store_t *s) { if (s) s->count = 0; }
int kv_set(kv_store_t *s, const char *k, const char *v) {
  if (!s || !k || !v) return -1;
  for (int i = 0; i < s->count; i++) {
    if (strcmp(s->items[i].key, k) == 0) {
      snprintf(s->items[i].val, KV_VAL_CAP, "%s", v);
      return 0;
    }
  }
  if (s->count >= KV_MAX_ITEMS) return -1;
  snprintf(s->items[s->count].key, KV_KEY_CAP, "%s", k);
  snprintf(s->items[s->count].val, KV_VAL_CAP, "%s", v);
  s->count++;
  return 0;
}
const char *kv_get(const kv_store_t *s, const char *k) {
  if (!s || !k) return NULL;
  for (int i = 0; i < s->count; i++) {
    if (strcmp(s->items[i].key, k) == 0) return s->items[i].val;
  }
  return NULL;
}
int kv_del(kv_store_t *s, const char *k) {
  if (!s || !k) return -1;
  for (int i = 0; i < s->count; i++) {
    if (strcmp(s->items[i].key, k) == 0) {
      for (int j = i; j < s->count - 1; j++) s->items[j] = s->items[j + 1];
      s->count--;
      return 0;
    }
  }
  return -1;
}
"""

FIXED_TEST_KV_C = """#include "kvstore.h"
#include <stdio.h>
#include <string.h>
static int test_delete_reinsert(void) {
  kv_store_t s;
  kv_init(&s);
  if (kv_set(&s, "x", "1") != 0) return 1;
  if (kv_del(&s, "x") != 0) return 2;
  if (kv_set(&s, "x", "2") != 0) return 3;
  if (!kv_get(&s, "x") || strcmp(kv_get(&s, "x"), "2") != 0) return 4;
  return 0;
}
int main(void) {
  kv_store_t s;
  const char *v;
  char big[200];
  memset(big, 'x', sizeof(big) - 1); big[sizeof(big) - 1] = '\\0';
  kv_init(&s);
  if (kv_set(&s, "a", "1") != 0) return 1;
  if (kv_set(&s, "b", "2") != 0) return 2;
  if (kv_set(&s, "c", "3") != 0) return 3;
  if (kv_set(&s, "a", "100") != 0) return 4;
  if (s.count != 3) return 5;
  v = kv_get(&s, "a");
  if (!v || strcmp(v, "100") != 0) return 6;
  if (kv_del(&s, "b") != 0) return 7;
  if (s.count != 2) return 8;
  if (kv_get(&s, "b") != NULL) return 9;
  v = kv_get(&s, "c");
  if (!v || strcmp(v, "3") != 0) return 10;
  if (kv_set(&s, "long", big) != 0) return 11;
  v = kv_get(&s, "long");
  if (!v || strlen(v) != KV_VAL_CAP - 1) return 12;
  return test_delete_reinsert();
}
"""


def make_tool_call_msg(calls):
    return {
        "role": "assistant",
        "content": "",
        "tool_calls": [
            {
                "id": f"call_{idx}",
                "type": "function",
                "function": {"name": name, "arguments": json.dumps(args)},
            }
            for idx, (name, args) in enumerate(calls, 1)
        ],
    }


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
            full = "\n".join(str(m.get("content", "") or "") for m in msgs)
            has_tool_result = any(m.get("role") == "tool" for m in msgs)
            state.calls.append({"model": model, "text": full})

            if state.outage_503:
                err_body = b'{"error":{"message":"upstream down","type":"api_error"}}'
                self.send_response(503)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(err_body)))
                self.end_headers()
                self.wfile.write(err_body)
                return

            message = None
            if model == "worker-model" and state.degrade_worker:
                message = {"role": "assistant", "content": "HTTP 200 but silently degraded garbage output"}
            elif state.prefer_scaffolded and "Model Driver (concise)" in full:
                message = {"role": "assistant", "content": "concise failed on this mock model"}
            elif "Product triangle: DAG || Capability Matrix || Policy" in full:
                message = {
                    "role": "assistant",
                    "content": json.dumps({
                        "top_config_key": "capability_matrix",
                        "step_tool_field": "tools",
                        "build_dir": "build/",
                        "c_std": "C99",
                    }),
                }
            elif "Find where config_validate_one_dag is called" in full:
                message = {
                    "role": "assistant",
                    "content": json.dumps({
                        "selected": "grep_search",
                        "rejected": ["run_command", "write_file"],
                        "policy_safe": True,
                    }),
                }
            elif "Audit this Neo JSON5 config" in full:
                message = {
                    "role": "assistant",
                    "content": json.dumps({
                        "compliant": False,
                        "violation_count": 3,
                        "issues": ["deprecated_tools_key", "shell_enabled_true", "path_traversal"],
                    }),
                }
            elif "neo_telemetry.c:214:18" in full:
                message = {
                    "role": "assistant",
                    "content": json.dumps({
                        "file": "src/core/neo_telemetry.c",
                        "line": 214,
                        "kind": "format_mismatch",
                        "fix_hint": "cast to (long)ts or use PRId64",
                    }),
                }
            elif "sum_range.c" in full:
                if not has_tool_result:
                    message = make_tool_call_msg([("write_file", {"path": "sum_range.c", "content": FIXED_SUM_RANGE_C})])
                else:
                    message = {"role": "assistant", "content": "DONE"}
            elif "review_diff.json5" in full:
                if not has_tool_result:
                    message = make_tool_call_msg([("write_file", {"path": "review_diff.json5", "content": FIXED_DAG_JSON5})])
                else:
                    message = {"role": "assistant", "content": "DONE"}
            elif "ringbuf.c" in full:
                if not has_tool_result:
                    message = make_tool_call_msg([("write_file", {"path": "ringbuf.c", "content": FIXED_RINGBUF_C})])
                else:
                    message = {"role": "assistant", "content": "DONE"}
            elif "guard.c" in full:
                if not has_tool_result:
                    message = make_tool_call_msg([("write_file", {"path": "guard.c", "content": FIXED_GUARD_C})])
                else:
                    message = {"role": "assistant", "content": "DONE"}
            elif "kvstore.c" in full:
                if not has_tool_result:
                    message = make_tool_call_msg([
                        ("write_file", {"path": "kvstore.c", "content": FIXED_KVSTORE_C}),
                        ("write_file", {"path": "test_kv.c", "content": FIXED_TEST_KV_C}),
                    ])
                else:
                    message = {"role": "assistant", "content": "DONE"}
            elif "Create a fresh multi-step DAG" in full:
                message = {
                    "role": "assistant",
                    "content": json.dumps({
                        "dags": [
                            {
                                "name": "workspace_audit",
                                "description": "Audit workspace root and README",
                                "steps": [
                                    {"id": "s1", "type": "tool", "tool": "list_dir", "args": {"path": "."}},
                                    {"id": "s2", "type": "tool", "depends_on": ["s1"], "tool": "read_file", "args": {"path": "README.md"}},
                                    {"id": "s3", "type": "llm", "depends_on": ["s2"], "tools": "off", "prompt": "Summarize {{steps.s2}}"},
                                ],
                            }
                        ]
                    }),
                }
            else:
                message = {"role": "assistant", "content": json.dumps({"status": "ok", "served_by": model})}

            finish = "tool_calls" if "tool_calls" in message else "stop"
            body = json.dumps({
                "id": "mock-bench",
                "object": "chat.completion",
                "choices": [{"index": 0, "message": message, "finish_reason": finish}],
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

    neo_bin = os.path.abspath("./neo")
    try:
        # 1. 出厂参考表零 Token 输出（含 L0..L5 无上限梯队）
        p_ref = subprocess.run([neo_bin, "bench", "--ref-only", "-j"], capture_output=True, text=True, timeout=10)
        assert p_ref.returncode == 0, f"bench --ref-only failed: {p_ref.stderr}"
        ref_data = json.loads(p_ref.stdout)
        assert len(ref_data["tier_mapping"]) == 6 and len(ref_data["reference_profiles"]) >= 3

        with tempfile.TemporaryDirectory() as td:
            tel_file = os.path.join(td, "telemetry.jsonl")
            cfg_path = os.path.join(td, "cfg.json5")
            with open(cfg_path, "w", encoding="utf-8") as f:
                f.write(
                    f"""{{
  default_model: "worker",
  telemetry: {{
    enabled: true,
    path: "{tel_file}",
    ttl_sec: 3600,
    probe_interval_sec: 1,
    ewma_alpha: 0.5,
    hysteresis: 4.0,
  }},
  models: {{
    worker: {{
      provider: "mock",
      base_url: "http://127.0.0.1:{port}/v1",
      name: "worker-model",
      api_key: "test",
      tier: 3,
      driver: {{ prompt_style: "scaffolded" }},
    }},
    planner: {{
      provider: "mock",
      base_url: "http://127.0.0.1:{port}/v1",
      name: "planner-model",
      api_key: "test",
      tier: 4,
      driver: {{ prompt_style: "concise" }},
    }},
  }},
  capability_matrix: {{ enabled: false }},
  dags: [
    {{
      name: "need_l3_dag",
      steps: [
        {{
          id: "s1",
          type: "llm",
          tools: "off",
          model: "worker",
          min_tier: 3,
          validate: {{ json: true }},
          prompt: "emit status json",
        }},
      ],
    }},
  ],
}}"""
                )

            # 2. 健康态 neo bench --runs 2 --no-cache -> 全部 10 个真实任务满分 235 pts / L4 / consistency 1.0
            p_b1 = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--runs", "2", "--no-cache", "-j"],
                capture_output=True,
                text=True,
                timeout=45,
            )
            assert p_b1.returncode == 0, f"bench live failed: {p_b1.stderr}"
            b1 = json.loads(p_b1.stdout)
            assert b1["score"] == 235.0 and b1["tier"] == 4 and b1["consistency"] == 1.0 and not b1["from_cache"], b1
            assert len(b1["tasks"]) == 10, b1

            # 3. 二次运行命中本地缓存，零新增 LLM 调用
            state.calls.clear()
            p_b2 = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--runs", "2", "-j"],
                capture_output=True,
                text=True,
                timeout=10,
            )
            assert p_b2.returncode == 0
            b2 = json.loads(p_b2.stdout)
            assert b2["from_cache"] is True and len(state.calls) == 0, f"expected cache hit, got {b2} calls={len(state.calls)}"

            # 4. neo telemetry -j 正常读取水位
            p_t = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "telemetry", "-j"],
                capture_output=True,
                text=True,
                timeout=10,
            )
            assert p_t.returncode == 0
            tlist = json.loads(p_t.stdout)
            assert len(tlist) == 1 and tlist[0]["model_alias"] == "worker" and tlist[0]["tier"] == 4, tlist

            # 5. 模拟 worker 静默降智 -> 实测跌为 L0 -> DAG 步自动 cognitive failover 到 planner(L4)
            state.degrade_worker = True
            state.calls.clear()
            p_deg = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--no-cache", "-j"],
                capture_output=True,
                text=True,
                timeout=30,
            )
            assert p_deg.returncode == 0
            deg = json.loads(p_deg.stdout)
            assert deg["score"] == 0.0 and deg["tier"] == 0, deg

            state.calls.clear()
            p_dag = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "dag", "run", "need_l3_dag"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p_dag.returncode == 0, f"cognitive failover dag failed: {p_dag.stderr}"
            assert "planner-model" in p_dag.stdout, f"expected planner-model output, got {p_dag.stdout}"
            assert "cognitive failover" in p_dag.stderr, f"missing failover log: {p_dag.stderr}"
            assert [c["model"] for c in state.calls] == ["planner-model"], (
                f"degraded worker should be bypassed, got {[c['model'] for c in state.calls]}"
            )

            # 6. daemon 启动时触发 1 次 L1 轮转微探针并落盘 Telemetry
            state.degrade_worker = False
            state.calls.clear()
            p_d = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "-v", "-D"],
                input="exit\n",
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p_d.returncode == 0, f"daemon probe failed: {p_d.stderr}"
            assert "[neo probe]" in p_d.stderr, f"missing daemon probe log: {p_d.stderr}"
            assert len(state.calls) == 1, f"expected 1 L1 rotating probe call, got {len(state.calls)}"

            # 7. 验证 Telemetry 记录包含 release_id
            tel_lines = open(tel_file, "r", encoding="utf-8").read().strip().splitlines()
            assert any("release_id" in json.loads(ln) for ln in tel_lines), "missing release_id in telemetry"

            # 8. neo bench --all 一键标定池内全部模型
            state.calls.clear()
            p_all = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--all", "--no-cache", "-j"],
                capture_output=True,
                text=True,
                timeout=45,
            )
            assert p_all.returncode == 0, f"bench --all failed: {p_all.stderr}"
            all_res = json.loads(p_all.stdout)
            assert len(all_res) == 2 and {r["model_alias"] for r in all_res} == {"worker", "planner"}, all_res

            # 9. neo bench --tune-driver 自动优选出得分更高的 scaffolded 驱动
            state.prefer_scaffolded = True
            state.calls.clear()
            p_tune = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--tune-driver", "-j"],
                capture_output=True,
                text=True,
                timeout=45,
            )
            assert p_tune.returncode == 0, f"bench --tune-driver failed: {p_tune.stderr}"
            tune = json.loads(p_tune.stdout)
            assert tune["recommended_driver"] == "scaffolded" and tune["scaffolded"]["score"] == 235.0, tune

            # 10. 上游 HTTP 503 故障时 neo bench 快速退出（不跑完、不污染缓存）
            state.prefer_scaffolded = False
            state.outage_503 = True
            state.calls.clear()
            cache_file = os.path.join(td, ".neo", "bench_cache.json")
            if os.path.exists(cache_file):
                os.remove(cache_file)
            p_503 = subprocess.run(
                [neo_bin, "-C", td, "-c", cfg_path, "bench", "--no-cache"],
                capture_output=True,
                text=True,
                timeout=20,
            )
            assert p_503.returncode != 0, "503 outage must fail neo bench"
            assert "cache & telemetry untouched" in p_503.stderr, f"missing fail-fast message: {p_503.stderr}"
            assert not os.path.exists(cache_file), "503 outage must NOT poison bench_cache.json"

            print("real-task open-ended bench (235pt), telemetry, tune-driver, 503 fail-fast & failover ok")
    finally:
        srv.shutdown()


if __name__ == "__main__":
    main()
