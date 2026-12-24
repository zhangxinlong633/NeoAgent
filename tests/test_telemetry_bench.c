/*
 * 实时认知 Telemetry 单测：等级映射、升档滞回防抖、EWMA 被动/轮转融合与实时切流选型。
 */
#include "config.h"
#include "neo_telemetry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int write_cfg(const char *path, const char *s) {
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  fputs(s, f);
  fclose(f);
  return 0;
}

int main(void) {
  const char *tpath = "tests/fixtures/_telemetry_unit.jsonl";
  const char *cpath = "tests/fixtures/_telemetry_unit.json5";
  agent_config_t c;
  neo_telemetry_record_t rec;
  const model_config_t *picked;
  int eff_tier, from_live, picked_tier;
  double live_score;

  remove(tpath);

  /* 1. 开放式真实任务能力分 -> L0..L5 边界映射（无 100 分天花板） */
  if (neo_score_to_tier(0.0) != 0 || neo_score_to_tier(9.9) != 0 ||
      neo_score_to_tier(10.0) != 1 || neo_score_to_tier(34.9) != 1 ||
      neo_score_to_tier(35.0) != 2 || neo_score_to_tier(84.9) != 2 ||
      neo_score_to_tier(85.0) != 3 || neo_score_to_tier(199.9) != 3 ||
      neo_score_to_tier(200.0) != 4 || neo_score_to_tier(999.9) != 4 ||
      neo_score_to_tier(1000.0) != 5 || neo_score_to_tier(2500.0) != 5) {
    fprintf(stderr, "neo_score_to_tier boundary failed\n");
    return 1;
  }

  /* 2. 升档滞回防抖：从 L3 降到 L2 立刻生效；从 L2 升回 L3 须 >= 85 + 4 = 89 */
  if (neo_score_to_tier_hysteresis(72.0, 3, 4.0) != 2) {
    fprintf(stderr, "hysteresis downgrade failed\n");
    return 1;
  }
  if (neo_score_to_tier_hysteresis(87.5, 2, 4.0) != 2) {
    fprintf(stderr, "hysteresis should hold L2 at 87.5\n");
    return 1;
  }
  if (neo_score_to_tier_hysteresis(89.2, 2, 4.0) != 3) {
    fprintf(stderr, "hysteresis should upgrade to L3 at 89.2\n");
    return 1;
  }

  /* 3. 配置解析 + 实时水位覆盖静态 tier 驱动切流 */
  if (write_cfg(cpath,
                "{\n"
                "  default_model: \"worker\",\n"
                "  telemetry: {\n"
                "    enabled: true,\n"
                "    path: \"tests/fixtures/_telemetry_unit.jsonl\",\n"
                "    ttl_sec: 3600,\n"
                "    probe_interval_sec: 60,\n"
                "    ewma_alpha: 0.5,\n"
                "    hysteresis: 4.0,\n"
                "  },\n"
                "  models: {\n"
                "    worker: { name: \"w-model\", tier: 3 },\n"
                "    backup: { name: \"b-model\", tier: 4 },\n"
                "  },\n"
                "}\n") != 0) {
    fprintf(stderr, "write cfg failed\n");
    return 1;
  }

  config_init(&c);
  if (config_load_file(&c, cpath) != 0) {
    fprintf(stderr, "load telemetry cfg failed\n");
    return 1;
  }
  if (c.telemetry.probe_interval_sec != 60 || c.telemetry.ewma_alpha < 0.49 ||
      c.telemetry.ewma_alpha > 0.51) {
    fprintf(stderr, "telemetry config fields mismatch\n");
    config_free(&c);
    return 1;
  }

  /* 无实时数据时应回退静态 tier=3 */
  eff_tier = neo_telemetry_effective_tier(&c, config_find_model(&c, "worker"), &live_score, &from_live);
  if (eff_tier != 3 || from_live != 0) {
    fprintf(stderr, "static tier fallback failed: tier=%d live=%d\n", eff_tier, from_live);
    config_free(&c);
    return 1;
  }

  /* 模拟 worker 静默降智：被动失败压低实时分至 L0 (<10) */
  if (neo_telemetry_record_passive(&c, config_find_model(&c, "worker"), 0, 2, 500, 0) != 0) {
    fprintf(stderr, "record passive fail\n");
    config_free(&c);
    return 1;
  }
  eff_tier = neo_telemetry_effective_tier(&c, config_find_model(&c, "worker"), &live_score, &from_live);
  if (eff_tier != 0 || from_live != 1 || live_score >= 10.0) {
    fprintf(stderr, "live degraded tier failed: tier=%d live=%d score=%.1f\n", eff_tier, from_live,
            live_score);
    config_free(&c);
    return 1;
  }

  /* 此时要求 min_tier=3：应跳过实时 L0 的 worker，自动切流到 backup(L4) */
  picked = neo_telemetry_pick_model_by_tier(&c, 3, NULL, &picked_tier);
  if (!picked || strcmp(picked->alias, "backup") != 0 || picked_tier != 4) {
    fprintf(stderr, "live failover pick failed\n");
    config_free(&c);
    return 1;
  }

  /* 轮转单维探针融合后 source 应变为 hybrid 且样本数递增 */
  if (neo_telemetry_record_probe_dim(&c, config_find_model(&c, "worker"), 0, 100.0, 120) != 0 ||
      neo_telemetry_latest(&c, "worker", "w-model", &rec) != 0 ||
      rec.samples != 2 || strcmp(rec.source, "hybrid") != 0) {
    fprintf(stderr, "probe dim fusion failed: samples=%d source=%s\n", rec.samples, rec.source);
    config_free(&c);
    return 1;
  }

  config_free(&c);
  remove(tpath);
  remove(cpath);
  printf("ok\n");
  return 0;
}
