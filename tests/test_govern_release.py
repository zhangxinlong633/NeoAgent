#!/usr/bin/env python3
"""
端到端验证 Phase 4 白盒治理与 Prometheus Telemetry 导出：
1) `neo telemetry --prom` 输出标准 Prometheus 指标文本；
2) `neo release --tag v1.0.0 -o FILE` 生成脱敏版本快照（绝不泄露 api_key）；
3) `neo verify-proposal` 拦截缺 when 元数据、裸 PATH 解释器、.. 越界及缺失 requires 的提案，放行合规提案；
4) `neo promote` 执行先验后升、写入 .neo/promotions.jsonl、默认防覆盖、--force 自动生成回滚备份；
5) DAG 节点失败时自动写入脱敏黑匣子事故快照（含 release_id、triage_dag、绝不含 api_key）；
6) 自带软模块 dags/dev/dev_distill_incident.json5 通过 verify-proposal 门禁。
"""

import glob
import http.server
import json
import os
import subprocess
import tempfile
import threading


def main():
    neo_bin = os.path.abspath("./neo")
    secret = "SUPER_SECRET_API_KEY_DO_NOT_LEAK"

    with tempfile.TemporaryDirectory() as td:
        tel_path = os.path.join(td, "telemetry.jsonl")
        inc_dir = os.path.join(td, "incidents")
        cfg_path = os.path.join(td, "cfg.json5")

        # 预置一条实时水位用于验证 --prom 与 release 聚合
        with open(tel_path, "w", encoding="utf-8") as f:
            f.write(
                json.dumps({
                    "v": 1,
                    "ts": 1999999999,
                    "model_alias": "worker",
                    "model_name": "qwen3:8b",
                    "driver": "scaffolded",
                    "score": 76.5,
                    "sub": {"schema": 82, "routing": 75, "state": 74, "recovery": 72},
                    "tier": 3,
                    "consistency": 0.9,
                    "avg_steps": 3.5,
                    "model_ms": 420,
                    "tool_ms": 15,
                    "samples": 7,
                    "source": "hybrid",
                })
                + "\n"
            )

        with open(cfg_path, "w", encoding="utf-8") as f:
            f.write(
                f"""{{
  default_model: "worker",
  telemetry: {{ enabled: true, path: "{tel_path}", ttl_sec: 360000000 }},
  models: {{
    worker: {{
      provider: "mock",
      base_url: "http://127.0.0.1:9/v1",
      name: "qwen3:8b",
      api_key: "{secret}",
      tier: 1,
      driver: {{ prompt_style: "scaffolded" }},
    }},
  }},
  capability_matrix: {{ enabled: true, root: ".", shell_enabled: false }},
  dags: [
    {{
      name: "blocked_for_incident",
      steps: [{{ id: "s1", type: "llm", tools: "off", min_tier: 4, prompt: "need L4" }}],
    }},
  ],
}}"""
            )

        # 1. Prometheus 指标导出
        p_prom = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "telemetry", "--prom"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_prom.returncode == 0, f"telemetry --prom failed: {p_prom.stderr}"
        assert "# TYPE neo_model_intelligence_score gauge" in p_prom.stdout
        assert 'neo_model_intelligence_score{alias="worker",model="qwen3:8b",driver="scaffolded"} 76.50' in p_prom.stdout
        assert 'neo_model_effective_tier{alias="worker",model="qwen3:8b"} 3' in p_prom.stdout

        # 1b. neo doctor 零 Token 全系统体检（临时目录 + 仓库根含出厂表）
        p_doc = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "doctor", "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_doc.returncode == 0, f"neo doctor failed: {p_doc.stdout} {p_doc.stderr}"
        doc_j = json.loads(p_doc.stdout)
        assert doc_j["healthy"] is True and doc_j["policy"]["shell_enabled"] is False
        assert len(doc_j["release_id"]) == 16

        p_doc_repo = subprocess.run(
            [neo_bin, "-c", "config/config.json5.example", "doctor", "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_doc_repo.returncode == 0
        assert json.loads(p_doc_repo.stdout)["baseline_reference_ok"] is True

        # 2. Release Manifest 生成与严格脱敏检查
        manifest_path = os.path.join(td, "release.manifest.json5")
        p_rel = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "release", "--tag", "v1.0.0", "-o", manifest_path],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_rel.returncode == 0, f"release failed: {p_rel.stderr}"
        raw_manifest = open(manifest_path, "r", encoding="utf-8").read()
        assert secret not in raw_manifest, "api_key leaked into release manifest!"
        rel = json.loads(raw_manifest)
        assert rel["tag"] == "v1.0.0" and len(rel["release_id"]) == 16
        assert rel["shell_enabled"] is False
        assert rel["models"][0]["effective_tier"] == 3

        # 3. 提案门禁验证（拒绝不合规提案 + 放行合规提案）
        bad_bare = os.path.join(td, "bad_bare.json5")
        with open(bad_bare, "w", encoding="utf-8") as f:
            f.write('{ name: "evil_sh", description: "run bare sh", when: "always", argv: ["bash", "-c", "id"] }\n')
        p_v1 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "verify-proposal", bad_bare, "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_v1.returncode != 0, "bare PATH shell should be rejected"
        ev1 = json.loads(p_v1.stdout)
        assert ev1["passed"] is False and any("bare PATH" in e for e in ev1["errors"]), ev1

        bad_meta = os.path.join(td, "bad_meta.json5")
        with open(bad_meta, "w", encoding="utf-8") as f:
            f.write('{ name: "no_when", description: "missing when", argv: ["./scripts/tools/echo.sh"] }\n')
        p_v2 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "verify-proposal", bad_meta, "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_v2.returncode != 0, "missing when metadata should be rejected"
        ev2 = json.loads(p_v2.stdout)
        assert ev2["passed"] is False and any("when" in e for e in ev2["errors"]), ev2

        bad_dag = os.path.join(td, "bad_dag.json5")
        with open(bad_dag, "w", encoding="utf-8") as f:
            f.write(
                '{ name: "bad_req_dag", description: "missing cap", when: "testing", requires: ["ghost_cap_xyz"], steps: [{ id: "a", type: "tool", tool: "read_file" }] }\n'
            )
        p_v3 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "verify-proposal", bad_dag, "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_v3.returncode != 0, "DAG missing required capability should be rejected"

        bad_dag_model = os.path.join(td, "bad_dag_model.json5")
        with open(bad_dag_model, "w", encoding="utf-8") as f:
            f.write(
                '{ name: "bad_m_dag", description: "unknown model", when: "testing", steps: [{ id: "a", type: "llm", model: "ghost_model", prompt: "hi" }] }\n'
            )
        p_v3b = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "verify-proposal", bad_dag_model, "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_v3b.returncode != 0, "DAG referencing unknown model alias should be rejected"

        good_cap = os.path.join(td, "good_cap.json5")
        with open(good_cap, "w", encoding="utf-8") as f:
            f.write(
                '{\n'
                '  name: "safe_echo",\n'
                '  description: "Echo sanitized payload via local script",\n'
                '  when: ["Need deterministic echo check"],\n'
                '  when_not: ["Never use for shell execution"],\n'
                '  argv: ["./scripts/tools/echo.sh"],\n'
                '}\n'
            )
        p_v4 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "verify-proposal", good_cap, "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_v4.returncode == 0, f"good proposal failed: {p_v4.stdout} {p_v4.stderr}"
        ev4 = json.loads(p_v4.stdout)
        assert ev4["passed"] is True and ev4["kind"] == "capability" and ev4["name"] == "safe_echo"

        # 4. 白盒晋升（首次成功、重复拒绝、--force 带回滚备份覆盖 + 审计轨迹）
        promo_dir = os.path.join(td, "promoted_caps")
        p_p1 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "promote", good_cap, "--target-dir", promo_dir, "--reason", "phase4 unit test"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_p1.returncode == 0, f"promote failed: {p_p1.stderr}"
        dest_file = os.path.join(promo_dir, "safe_echo.json5")
        assert os.path.isfile(dest_file)
        promo_log = os.path.join(td, ".neo", "promotions.jsonl")
        assert os.path.isfile(promo_log)
        last_line = json.loads(open(promo_log, "r", encoding="utf-8").read().strip().splitlines()[-1])
        assert last_line["name"] == "safe_echo" and last_line["reason"] == "phase4 unit test"

        p_p2 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "promote", good_cap, "--target-dir", promo_dir],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_p2.returncode != 0, "promote without --force should refuse overwrite"

        p_p3 = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "promote", good_cap, "--target-dir", promo_dir, "--force"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_p3.returncode == 0 and "neo rollback" in p_p3.stdout, f"force promote failed: {p_p3.stdout} {p_p3.stderr}"
        assert len(glob.glob(dest_file + ".bak.*")) == 1

        # 4b. 一键回滚 neo rollback：恢复备份并追加 rollback 审计记录
        p_rb = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "rollback", "--name", "safe_echo", "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_rb.returncode == 0, f"rollback failed: {p_rb.stderr}"
        rb = json.loads(p_rb.stdout)
        assert rb["ok"] is True and rb["mode"] == "restored_backup" and os.path.isfile(dest_file), rb
        last_promo = json.loads(open(promo_log, "r", encoding="utf-8").read().strip().splitlines()[-1])
        assert last_promo["action"] == "rollback" and last_promo["name"] == "safe_echo"

        # 5. DAG 失败自动落盘脱敏黑匣子事故快照
        env = os.environ.copy()
        env["NEO_INCIDENT_DIR"] = inc_dir
        p_inc = subprocess.run(
            [neo_bin, "-C", td, "-c", cfg_path, "dag", "run", "blocked_for_incident"],
            capture_output=True,
            text=True,
            env=env,
            timeout=10,
        )
        assert p_inc.returncode != 0
        inc_files = glob.glob(os.path.join(inc_dir, "inc-*.json5"))
        assert len(inc_files) == 1, f"expected 1 incident snapshot, got {inc_files} stderr={p_inc.stderr}"
        raw_inc = open(inc_files[0], "r", encoding="utf-8").read()
        assert secret not in raw_inc, "api_key leaked into incident snapshot!"
        inc = json.loads(raw_inc)
        assert inc["dag"] == "blocked_for_incident" and inc["step"] == "s1"
        assert inc["triage_dag"] == "dev_distill_incident" and len(inc["release_id"]) == 16

        # 6. 验证仓库自带的缺陷蒸馏 DAG 软模块本身合规（在完整能力配置下）
        p_self = subprocess.run(
            [neo_bin, "-c", "config/config.json5.example", "verify-proposal", "dags/dev/dev_distill_incident.json5", "-j"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert p_self.returncode == 0, f"dev_distill_incident failed gate: {p_self.stdout} {p_self.stderr}"
        ev_self = json.loads(p_self.stdout)
        assert ev_self["passed"] is True and ev_self["kind"] == "dag"

        # 7. Shadow Run 影子双跑对比：验证 parity_ok、candidate_better、candidate_regression 与落盘记录
        class ShadowHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                req = json.loads(self.rfile.read(length).decode("utf-8"))
                m = req.get("model", "")
                if m == "m-good-a" or m == "m-good-b":
                    content = '{"status":"ok","v":1}'
                elif m == "m-bad":
                    content = "not valid json"
                else:
                    content = '{"status":"ok","v":2}'
                body = json.dumps({
                    "id": "shadow-1",
                    "object": "chat.completion",
                    "choices": [{"index": 0, "message": {"role": "assistant", "content": content}, "finish_reason": "stop"}],
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ShadowHandler)
        sport = srv.server_address[1]
        st = threading.Thread(target=srv.serve_forever, daemon=True)
        st.start()
        try:
            sh_cfg = os.path.join(td, "shadow_cfg.json5")
            sh_tel = os.path.join(td, "shadow_tel.jsonl")
            with open(sh_cfg, "w", encoding="utf-8") as f:
                f.write(
                    f"""{{
  default_model: "m_a",
  telemetry: {{ enabled: true, path: "{sh_tel}" }},
  models: {{
    m_a: {{ base_url: "http://127.0.0.1:{sport}/v1", name: "m-good-a", tier: 3 }},
    m_b: {{ base_url: "http://127.0.0.1:{sport}/v1", name: "m-good-b", tier: 3 }},
    m_bad: {{ base_url: "http://127.0.0.1:{sport}/v1", name: "m-bad", tier: 1 }},
  }},
  capability_matrix: {{ enabled: false }},
  dags: [{{
    name: "shadow_dag",
    steps: [{{ id: "s1", type: "llm", tools: "off", model: "m_a", validate: {{ json: true }}, prompt: "emit json" }}],
  }}],
}}"""
                )

            # 7a. parity_ok（双模型产物完全一致）
            p_s1 = subprocess.run(
                [neo_bin, "-C", td, "-c", sh_cfg, "shadow", "shadow_dag", "--baseline", "m_a", "--candidate", "m_b", "-j"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p_s1.returncode == 0, f"shadow parity failed: {p_s1.stderr}"
            r1 = json.loads(p_s1.stdout)
            assert r1["verdict"] == "parity_ok" and r1["identical"] is True and r1["diff"]["first_diff_line"] == 0, r1

            # 7b. candidate_regression（candidate 校验失败 -> 非零退出码拦截上线）
            p_s2 = subprocess.run(
                [neo_bin, "-C", td, "-c", sh_cfg, "shadow", "shadow_dag", "--baseline", "m_a", "--candidate", "m_bad", "-j"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p_s2.returncode != 0, "candidate regression must return non-zero"
            r2 = json.loads(p_s2.stdout)
            assert r2["verdict"] == "candidate_regression" and r2["baseline"]["ok"] is True and r2["candidate"]["ok"] is False, r2

            # 7c. candidate_better（baseline 失败但 candidate 通过）+ 审计文件落盘
            p_s3 = subprocess.run(
                [neo_bin, "-C", td, "-c", sh_cfg, "shadow", "shadow_dag", "--baseline", "m_bad", "--candidate", "m_b", "-j"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            # 注：shadow_dag 显式写了 model:"m_a"，改用不绑定 model 的通用测试验证 candidate_better
            sh_cfg2 = os.path.join(td, "shadow_cfg2.json5")
            with open(sh_cfg2, "w", encoding="utf-8") as f:
                f.write(
                    f"""{{
  default_model: "m_bad",
  telemetry: {{ enabled: true, path: "{sh_tel}" }},
  models: {{
    m_b: {{ base_url: "http://127.0.0.1:{sport}/v1", name: "m-good-b", tier: 3 }},
    m_bad: {{ base_url: "http://127.0.0.1:{sport}/v1", name: "m-bad", tier: 1 }},
  }},
  capability_matrix: {{ enabled: false }},
  dags: [{{
    name: "shadow_dag_def",
    steps: [{{ id: "s1", type: "llm", tools: "off", validate: {{ json: true }}, prompt: "emit json" }}],
  }}],
}}"""
                )
            p_s3 = subprocess.run(
                [neo_bin, "-C", td, "-c", sh_cfg2, "shadow", "shadow_dag_def", "--baseline", "m_bad", "--candidate", "m_b", "-j"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert p_s3.returncode == 0, f"candidate_better failed: {p_s3.stderr}"
            r3 = json.loads(p_s3.stdout)
            assert r3["verdict"] == "candidate_better" and r3["candidate"]["ok"] is True, r3
            assert os.path.isfile(os.path.join(td, ".neo", "shadow_runs.jsonl"))
        finally:
            srv.shutdown()

        print("govern release, verify-proposal, promote, incident, shadow & prom ok")


if __name__ == "__main__":
    main()
