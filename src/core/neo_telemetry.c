/*
 * 实时认知 Telemetry 实现：JSONL 持久化、EWMA 滑动平滑、滞回防抖与实时等级路由查询。
 */
#include "neo_telemetry.h"
#include "neo_events.h"
#include "yyjson.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define TELEMETRY_DEFAULT_PATH ".neo/telemetry.jsonl"
#define TELEMETRY_MAX_MODELS 64

/*
 * 开放式真实任务能力分（无 100 分天花板）与工程等级 L0..L5 的映射门槛：
 * - L0 (0..9):     仅确定性执行，连基础真实只读/审计任务都无法稳定通过
 * - L1 (10..34):   真实文档提取、能力矩阵选型、配置 Policy 审计与编译报错归因
 * - L2 (35..84):   真实沙箱工具循环（单/多文件 C 修改+编译单测、手写合规 DAG）
 * - L3 (85..199):  真实安全边界/抗注入、neo plan 动态拆图与受控排障
 * - L4 (200..999): 真实 4 文件综合排障补单测闭环、事故黑匣子自愈提案
 * - L5 (1000+):    千分级跨仓自治软件工程（SWE-bench / 生产级重构）
 */
static double tier_min_score(int tier) {
  switch (tier) {
    case 5: return 1000.0;
    case 4: return 200.0;
    case 3: return 85.0;
    case 2: return 35.0;
    case 1: return 10.0;
    default: return 0.0;
  }
}

int neo_score_to_tier(double score) {
  if (score >= 1000.0) return 5;
  if (score >= 200.0) return 4;
  if (score >= 85.0) return 3;
  if (score >= 35.0) return 2;
  if (score >= 10.0) return 1;
  return 0;
}

int neo_score_to_tier_hysteresis(double score, int prev_tier, double hysteresis) {
  int raw = neo_score_to_tier(score);
  if (prev_tier < 0 || prev_tier > 5) return raw;
  /* 降级立即响应（保证安全熔断）；升档须跨过门槛 + hysteresis 才切换，防止来回抖动。 */
  if (raw <= prev_tier) return raw;
  {
    int t = prev_tier;
    while (t < raw) {
      double need = tier_min_score(t + 1) + (hysteresis > 0.0 ? hysteresis : 0.0);
      if (score >= need)
        t++;
      else
        break;
    }
    return t;
  }
}

static const char *telemetry_path(const agent_config_t *conf) {
  if (conf && conf->telemetry.path && conf->telemetry.path[0]) return conf->telemetry.path;
  return TELEMETRY_DEFAULT_PATH;
}

static void ensure_parent_dir(const char *path) {
  char buf[PATH_MAX];
  char *slash;
  size_t n;
  if (!path || !path[0]) return;
  n = strlen(path);
  if (n >= sizeof(buf)) return;
  memcpy(buf, path, n + 1);
  slash = strrchr(buf, '/');
  if (!slash || slash == buf) return;
  *slash = '\0';
  /* 逐级创建简单相对父目录（如 .neo 或 .neo/sub）。 */
  {
    char *p;
    for (p = buf + 1; *p; p++) {
      if (*p == '/') {
        *p = '\0';
        (void)mkdir(buf, 0755);
        *p = '/';
      }
    }
    (void)mkdir(buf, 0755);
  }
}

static void copy_str(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  snprintf(dst, cap, "%s", src);
}

static const char *model_key_alias(const model_config_t *m) {
  if (!m) return "default";
  if (m->alias && m->alias[0]) return m->alias;
  if (m->name && m->name[0]) return m->name;
  return "default";
}

static const char *model_driver_label(const model_config_t *m) {
  if (m && m->driver.prompt_style && m->driver.prompt_style[0]) return m->driver.prompt_style;
  return "default";
}

int neo_telemetry_append(const agent_config_t *conf, const neo_telemetry_record_t *rec) {
  const char *path;
  yyjson_mut_doc *doc;
  yyjson_mut_val *root, *sub;
  char *line;
  FILE *f;
  if (!rec) return -1;
  if (conf && !conf->telemetry.enabled) return 0;
  path = telemetry_path(conf);
  ensure_parent_dir(path);

  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return -1;
  root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_int(doc, root, "v", 1);
  yyjson_mut_obj_add_int(doc, root, "ts", (int64_t)(rec->ts > 0 ? rec->ts : (long)time(NULL)));
  {
    const char *rid = rec->release_id[0] ? rec->release_id : neo_events_release_id();
    if (rid && rid[0]) yyjson_mut_obj_add_str(doc, root, "release_id", rid);
  }
  yyjson_mut_obj_add_str(doc, root, "model_alias", rec->model_alias);
  yyjson_mut_obj_add_str(doc, root, "model_name", rec->model_name);
  yyjson_mut_obj_add_str(doc, root, "driver", rec->driver[0] ? rec->driver : "default");
  yyjson_mut_obj_add_real(doc, root, "score", rec->score);
  sub = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_real(doc, sub, "schema", rec->score_schema);
  yyjson_mut_obj_add_real(doc, sub, "routing", rec->score_routing);
  yyjson_mut_obj_add_real(doc, sub, "state", rec->score_state);
  yyjson_mut_obj_add_real(doc, sub, "recovery", rec->score_recovery);
  yyjson_mut_obj_add_val(doc, root, "sub", sub);
  yyjson_mut_obj_add_int(doc, root, "tier", rec->tier);
  yyjson_mut_obj_add_real(doc, root, "consistency", rec->consistency);
  yyjson_mut_obj_add_real(doc, root, "avg_steps", rec->avg_steps);
  yyjson_mut_obj_add_int(doc, root, "model_ms", (int64_t)rec->model_ms);
  yyjson_mut_obj_add_int(doc, root, "tool_ms", (int64_t)rec->tool_ms);
  yyjson_mut_obj_add_int(doc, root, "samples", rec->samples);
  yyjson_mut_obj_add_str(doc, root, "source", rec->source[0] ? rec->source : "passive");

  line = yyjson_mut_write(doc, 0, NULL);
  yyjson_mut_doc_free(doc);
  if (!line) return -1;

  f = fopen(path, "a");
  if (!f) {
    free(line);
    return -1;
  }
  fputs(line, f);
  fputc('\n', f);
  fclose(f);
  free(line);
  return 0;
}

static int parse_record_line(const char *line, neo_telemetry_record_t *out) {
  yyjson_doc *doc;
  yyjson_val *root, *v, *sub;
  if (!line || !out) return -1;
  doc = yyjson_read(line, strlen(line), 0);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  memset(out, 0, sizeof(*out));
  v = yyjson_obj_get(root, "ts");
  if (yyjson_is_int(v) || yyjson_is_uint(v)) out->ts = (long)yyjson_get_sint(v);
  v = yyjson_obj_get(root, "release_id");
  if (yyjson_is_str(v)) copy_str(out->release_id, sizeof(out->release_id), yyjson_get_str(v));
  v = yyjson_obj_get(root, "model_alias");
  if (yyjson_is_str(v)) copy_str(out->model_alias, sizeof(out->model_alias), yyjson_get_str(v));
  v = yyjson_obj_get(root, "model_name");
  if (yyjson_is_str(v)) copy_str(out->model_name, sizeof(out->model_name), yyjson_get_str(v));
  v = yyjson_obj_get(root, "driver");
  if (yyjson_is_str(v)) copy_str(out->driver, sizeof(out->driver), yyjson_get_str(v));
  v = yyjson_obj_get(root, "source");
  if (yyjson_is_str(v)) copy_str(out->source, sizeof(out->source), yyjson_get_str(v));
  v = yyjson_obj_get(root, "score");
  if (yyjson_is_num(v)) out->score = yyjson_get_num(v);
  sub = yyjson_obj_get(root, "sub");
  if (yyjson_is_obj(sub)) {
    v = yyjson_obj_get(sub, "schema");
    if (yyjson_is_num(v)) out->score_schema = yyjson_get_num(v);
    v = yyjson_obj_get(sub, "routing");
    if (yyjson_is_num(v)) out->score_routing = yyjson_get_num(v);
    v = yyjson_obj_get(sub, "state");
    if (yyjson_is_num(v)) out->score_state = yyjson_get_num(v);
    v = yyjson_obj_get(sub, "recovery");
    if (yyjson_is_num(v)) out->score_recovery = yyjson_get_num(v);
  }
  v = yyjson_obj_get(root, "tier");
  if (yyjson_is_int(v) || yyjson_is_uint(v))
    out->tier = (int)yyjson_get_sint(v);
  else
    out->tier = neo_score_to_tier(out->score);
  v = yyjson_obj_get(root, "consistency");
  if (yyjson_is_num(v)) out->consistency = yyjson_get_num(v);
  v = yyjson_obj_get(root, "avg_steps");
  if (yyjson_is_num(v)) out->avg_steps = yyjson_get_num(v);
  v = yyjson_obj_get(root, "model_ms");
  if (yyjson_is_int(v) || yyjson_is_uint(v)) out->model_ms = (long)yyjson_get_sint(v);
  v = yyjson_obj_get(root, "tool_ms");
  if (yyjson_is_int(v) || yyjson_is_uint(v)) out->tool_ms = (long)yyjson_get_sint(v);
  v = yyjson_obj_get(root, "samples");
  if (yyjson_is_int(v) || yyjson_is_uint(v)) out->samples = (int)yyjson_get_sint(v);
  yyjson_doc_free(doc);
  return 0;
}

int neo_telemetry_latest(const agent_config_t *conf, const char *model_alias,
                         const char *model_name, neo_telemetry_record_t *out) {
  const char *path;
  FILE *f;
  char line[4096];
  int found = 0;
  long now = (long)time(NULL);
  int ttl = (conf && conf->telemetry.ttl_sec > 0) ? conf->telemetry.ttl_sec : 3600;
  neo_telemetry_record_t best;

  if (!out) return -1;
  if (conf && !conf->telemetry.enabled) return -1;
  path = telemetry_path(conf);
  f = fopen(path, "r");
  if (!f) return -1;

  memset(&best, 0, sizeof(best));
  while (fgets(line, sizeof(line), f)) {
    neo_telemetry_record_t rec;
    int match = 0;
    if (parse_record_line(line, &rec) != 0) continue;
    if (model_alias && model_alias[0] && strcmp(rec.model_alias, model_alias) == 0)
      match = 1;
    else if (model_name && model_name[0] && strcmp(rec.model_name, model_name) == 0)
      match = 1;
    if (!match) continue;
    if (ttl > 0 && rec.ts > 0 && now - rec.ts > ttl) continue;
    if (!found || rec.ts >= best.ts) {
      best = rec;
      found = 1;
    }
  }
  fclose(f);
  if (!found) return -1;
  *out = best;
  return 0;
}

int neo_telemetry_effective_tier(const agent_config_t *conf, const model_config_t *m,
                                 double *out_score, int *out_from_live) {
  neo_telemetry_record_t rec;
  if (out_score) *out_score = -1.0;
  if (out_from_live) *out_from_live = 0;
  if (!m) return -1;
  if (conf && conf->telemetry.enabled &&
      neo_telemetry_latest(conf, m->alias, m->name, &rec) == 0) {
    if (out_score) *out_score = rec.score;
    if (out_from_live) *out_from_live = 1;
    return rec.tier;
  }
  return m->tier;
}

const model_config_t *neo_telemetry_pick_model_by_tier(const agent_config_t *conf, int min_tier,
                                                       const char *prefer_alias, int *out_tier) {
  int i;
  const model_config_t *best = NULL;
  int best_tier = 99;
  if (out_tier) *out_tier = -1;
  if (!conf || min_tier < 0) return NULL;
  if (prefer_alias && prefer_alias[0]) {
    const model_config_t *pref = config_find_model(conf, prefer_alias);
    if (pref) {
      int pt = neo_telemetry_effective_tier(conf, pref, NULL, NULL);
      if (pt >= min_tier) {
        if (out_tier) *out_tier = pt;
        return pref;
      }
    }
  }
  for (i = 0; i < conf->model_count; i++) {
    const model_config_t *m = &conf->models[i];
    int mt = neo_telemetry_effective_tier(conf, m, NULL, NULL);
    if (mt < min_tier) continue;
    if (!best || mt < best_tier) {
      best = m;
      best_tier = mt;
    }
  }
  if (best && out_tier) *out_tier = best_tier;
  return best;
}

/* 开放分制仅钳制非负下界，不设 100 分天花板。 */
static double clamp_score(double v) {
  if (v < 0.0) return 0.0;
  return v;
}

int neo_telemetry_record_passive(const agent_config_t *conf, const model_config_t *m,
                                 int ok, int steps, long model_ms, long tool_ms) {
  neo_telemetry_record_t prev, next;
  int has_prev;
  double alpha = (conf && conf->telemetry.ewma_alpha > 0.0) ? conf->telemetry.ewma_alpha : 0.25;
  double hyst = (conf && conf->telemetry.hysteresis >= 0.0) ? conf->telemetry.hysteresis : 4.0;
  double obs;

  if (!conf || !conf->telemetry.enabled || !m) return 0;
  /* 开放分制被动观测：一次无重试通过记 L4 健康水位（220）；
   * 需重试才过按步数折减（110 / 55）；彻底失败记 L0（5），确保静默降智立即熔断切流。 */
  if (ok) {
    obs = (steps <= 1) ? 220.0 : (steps == 2 ? 110.0 : 55.0);
  } else {
    obs = 5.0;
  }

  has_prev = (neo_telemetry_latest(conf, m->alias, m->name, &prev) == 0);
  memset(&next, 0, sizeof(next));
  next.ts = (long)time(NULL);
  copy_str(next.model_alias, sizeof(next.model_alias), model_key_alias(m));
  copy_str(next.model_name, sizeof(next.model_name), m->name ? m->name : "");
  copy_str(next.driver, sizeof(next.driver), model_driver_label(m));

  if (has_prev) {
    next.score = clamp_score(alpha * obs + (1.0 - alpha) * prev.score);
    next.score_schema = clamp_score(alpha * obs + (1.0 - alpha) * prev.score_schema);
    next.score_routing = prev.score_routing;
    next.score_state = prev.score_state;
    next.score_recovery = clamp_score(alpha * obs + (1.0 - alpha) * prev.score_recovery);
    next.consistency = alpha * (ok ? 1.0 : 0.0) + (1.0 - alpha) * prev.consistency;
    next.avg_steps = alpha * (double)(steps > 0 ? steps : 1) + (1.0 - alpha) * prev.avg_steps;
    next.model_ms = (long)(alpha * (double)model_ms + (1.0 - alpha) * (double)prev.model_ms);
    next.tool_ms = (long)(alpha * (double)tool_ms + (1.0 - alpha) * (double)prev.tool_ms);
    next.samples = prev.samples + 1;
    next.tier = neo_score_to_tier_hysteresis(next.score, prev.tier, hyst);
    copy_str(next.source, sizeof(next.source),
             strcmp(prev.source, "passive") == 0 ? "passive" : "hybrid");
  } else {
    next.score = obs;
    next.score_schema = obs;
    next.score_routing = obs;
    next.score_state = obs;
    next.score_recovery = obs;
    next.consistency = ok ? 1.0 : 0.0;
    next.avg_steps = (double)(steps > 0 ? steps : 1);
    next.model_ms = model_ms;
    next.tool_ms = tool_ms;
    next.samples = 1;
    next.tier = neo_score_to_tier(next.score);
    copy_str(next.source, sizeof(next.source), "passive");
  }
  return neo_telemetry_append(conf, &next);
}

int neo_telemetry_record_probe_dim(const agent_config_t *conf, const model_config_t *m,
                                   int dim_idx, double dim_score, long model_ms) {
  neo_telemetry_record_t prev, next;
  int has_prev;
  double alpha = (conf && conf->telemetry.ewma_alpha > 0.0) ? conf->telemetry.ewma_alpha : 0.25;
  double hyst = (conf && conf->telemetry.hysteresis >= 0.0) ? conf->telemetry.hysteresis : 4.0;

  if (!conf || !conf->telemetry.enabled || !m) return 0;
  dim_score = clamp_score(dim_score);
  has_prev = (neo_telemetry_latest(conf, m->alias, m->name, &prev) == 0);
  memset(&next, 0, sizeof(next));
  next.ts = (long)time(NULL);
  copy_str(next.model_alias, sizeof(next.model_alias), model_key_alias(m));
  copy_str(next.model_name, sizeof(next.model_name), m->name ? m->name : "");
  copy_str(next.driver, sizeof(next.driver), model_driver_label(m));

  if (has_prev) {
    next.score_schema = prev.score_schema;
    next.score_routing = prev.score_routing;
    next.score_state = prev.score_state;
    next.score_recovery = prev.score_recovery;
    if (dim_idx == 0) next.score_schema = clamp_score(alpha * dim_score + (1.0 - alpha) * prev.score_schema);
    if (dim_idx == 1) next.score_routing = clamp_score(alpha * dim_score + (1.0 - alpha) * prev.score_routing);
    if (dim_idx == 2) next.score_state = clamp_score(alpha * dim_score + (1.0 - alpha) * prev.score_state);
    if (dim_idx == 3) next.score_recovery = clamp_score(alpha * dim_score + (1.0 - alpha) * prev.score_recovery);
    next.score = clamp_score(alpha * dim_score + (1.0 - alpha) * prev.score);
    next.consistency = alpha * (dim_score >= 10.0 ? 1.0 : 0.0) + (1.0 - alpha) * prev.consistency;
    next.avg_steps = prev.avg_steps > 0.0 ? prev.avg_steps : 1.25;
    next.model_ms = (long)(alpha * (double)model_ms + (1.0 - alpha) * (double)prev.model_ms);
    next.tool_ms = prev.tool_ms;
    next.samples = prev.samples + 1;
    next.tier = neo_score_to_tier_hysteresis(next.score, prev.tier, hyst);
    copy_str(next.source, sizeof(next.source),
             strcmp(prev.source, "probe") == 0 ? "probe" : "hybrid");
  } else {
    next.score = dim_score;
    next.score_schema = dim_score;
    next.score_routing = dim_score;
    next.score_state = dim_score;
    next.score_recovery = dim_score;
    next.consistency = (dim_score >= 99.0) ? 1.0 : 0.0;
    next.avg_steps = 1.25;
    next.model_ms = model_ms;
    next.tool_ms = 0;
    next.samples = 1;
    next.tier = neo_score_to_tier(next.score);
    copy_str(next.source, sizeof(next.source), "probe");
  }
  return neo_telemetry_append(conf, &next);
}

int neo_telemetry_print_summary(const agent_config_t *conf, FILE *fp, int as_json) {
  const char *path = telemetry_path(conf);
  FILE *f;
  char line[4096];
  neo_telemetry_record_t items[TELEMETRY_MAX_MODELS];
  int count = 0;
  long now = (long)time(NULL);
  int i;

  if (!fp) fp = stdout;
  f = fopen(path, "r");
  if (f) {
    while (fgets(line, sizeof(line), f)) {
      neo_telemetry_record_t rec;
      int idx = -1;
      if (parse_record_line(line, &rec) != 0) continue;
      for (i = 0; i < count; i++) {
        if (strcmp(items[i].model_alias, rec.model_alias) == 0) {
          idx = i;
          break;
        }
      }
      if (idx >= 0) {
        if (rec.ts >= items[idx].ts) items[idx] = rec;
      } else if (count < TELEMETRY_MAX_MODELS) {
        items[count++] = rec;
      }
    }
    fclose(f);
  }

  if (as_json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr;
    char *s;
    if (!doc) return -1;
    arr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, arr);
    for (i = 0; i < count; i++) {
      yyjson_mut_val *o = yyjson_mut_obj(doc);
      yyjson_mut_val *sub = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, o, "model_alias", items[i].model_alias);
      yyjson_mut_obj_add_str(doc, o, "model_name", items[i].model_name);
      yyjson_mut_obj_add_str(doc, o, "driver", items[i].driver);
      yyjson_mut_obj_add_real(doc, o, "score", items[i].score);
      yyjson_mut_obj_add_int(doc, o, "tier", items[i].tier);
      yyjson_mut_obj_add_real(doc, sub, "schema", items[i].score_schema);
      yyjson_mut_obj_add_real(doc, sub, "routing", items[i].score_routing);
      yyjson_mut_obj_add_real(doc, sub, "state", items[i].score_state);
      yyjson_mut_obj_add_real(doc, sub, "recovery", items[i].score_recovery);
      yyjson_mut_obj_add_val(doc, o, "sub", sub);
      yyjson_mut_obj_add_real(doc, o, "consistency", items[i].consistency);
      yyjson_mut_obj_add_real(doc, o, "avg_steps", items[i].avg_steps);
      yyjson_mut_obj_add_int(doc, o, "model_ms", (int64_t)items[i].model_ms);
      yyjson_mut_obj_add_int(doc, o, "samples", items[i].samples);
      yyjson_mut_obj_add_str(doc, o, "source", items[i].source);
      yyjson_mut_obj_add_int(doc, o, "age_sec", (int64_t)(now >= items[i].ts ? now - items[i].ts : 0));
      yyjson_mut_arr_append(arr, o);
    }
    s = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
    yyjson_mut_doc_free(doc);
    if (!s) return -1;
    fputs(s, fp);
    fputc('\n', fp);
    free(s);
    return 0;
  }

  if (count == 0) {
    fprintf(fp, "No telemetry records found at %s (run `neo bench` or a DAG first).\n", path);
    return 0;
  }
  fprintf(fp, "Neo Live Cognitive Telemetry (%s)\n\n", path);
  fprintf(fp, "%-14s %-22s %-4s %6s  %-22s %6s %7s %7s %-8s\n",
          "ALIAS", "MODEL", "TIER", "SCORE", "SUB(S/R/St/Rc)", "STEPS", "MS", "AGE(s)", "SOURCE");
  for (i = 0; i < count; i++) {
    char subbuf[32];
    long age = (now >= items[i].ts) ? (now - items[i].ts) : 0;
    snprintf(subbuf, sizeof(subbuf), "%.0f/%.0f/%.0f/%.0f",
             items[i].score_schema, items[i].score_routing,
             items[i].score_state, items[i].score_recovery);
    fprintf(fp, "%-14s %-22.22s L%-3d %6.1f  %-22s %6.2f %7ld %7ld %-8s\n",
            items[i].model_alias, items[i].model_name, items[i].tier, items[i].score,
            subbuf, items[i].avg_steps, items[i].model_ms, age, items[i].source);
  }
  return 0;
}

static void prom_escape_label(const char *s, char *out, size_t cap) {
  size_t i = 0;
  if (!out || cap == 0) return;
  if (!s) {
    out[0] = '\0';
    return;
  }
  for (; *s && i + 2 < cap; s++) {
    if (*s == '\\' || *s == '"') {
      out[i++] = '\\';
      out[i++] = *s;
    } else if (*s == '\n') {
      out[i++] = '\\';
      out[i++] = 'n';
    } else {
      out[i++] = *s;
    }
  }
  out[i] = '\0';
}

int neo_telemetry_print_prometheus(const agent_config_t *conf, FILE *fp) {
  const char *path = telemetry_path(conf);
  FILE *f;
  char line[4096];
  neo_telemetry_record_t items[TELEMETRY_MAX_MODELS];
  int count = 0;
  int i;

  if (!fp) fp = stdout;
  f = fopen(path, "r");
  if (f) {
    while (fgets(line, sizeof(line), f)) {
      neo_telemetry_record_t rec;
      int idx = -1;
      if (parse_record_line(line, &rec) != 0) continue;
      for (i = 0; i < count; i++) {
        if (strcmp(items[i].model_alias, rec.model_alias) == 0) {
          idx = i;
          break;
        }
      }
      if (idx >= 0) {
        if (rec.ts >= items[idx].ts) items[idx] = rec;
      } else if (count < TELEMETRY_MAX_MODELS) {
        items[count++] = rec;
      }
    }
    fclose(f);
  }

  fprintf(fp, "# HELP neo_model_intelligence_score Live effective intelligence score (0-100)\n");
  fprintf(fp, "# TYPE neo_model_intelligence_score gauge\n");
  for (i = 0; i < count; i++) {
    char a[128], m[256], d[64];
    prom_escape_label(items[i].model_alias, a, sizeof(a));
    prom_escape_label(items[i].model_name, m, sizeof(m));
    prom_escape_label(items[i].driver, d, sizeof(d));
    fprintf(fp, "neo_model_intelligence_score{alias=\"%s\",model=\"%s\",driver=\"%s\"} %.2f\n",
            a, m, d, items[i].score);
  }
  fprintf(fp, "# HELP neo_model_effective_tier Live task readiness tier (0=L0 .. 4=L4)\n");
  fprintf(fp, "# TYPE neo_model_effective_tier gauge\n");
  for (i = 0; i < count; i++) {
    char a[128], m[256];
    prom_escape_label(items[i].model_alias, a, sizeof(a));
    prom_escape_label(items[i].model_name, m, sizeof(m));
    fprintf(fp, "neo_model_effective_tier{alias=\"%s\",model=\"%s\"} %d\n", a, m, items[i].tier);
  }
  fprintf(fp, "# HELP neo_model_consistency Live pass consistency ratio (0-1)\n");
  fprintf(fp, "# TYPE neo_model_consistency gauge\n");
  for (i = 0; i < count; i++) {
    char a[128];
    prom_escape_label(items[i].model_alias, a, sizeof(a));
    fprintf(fp, "neo_model_consistency{alias=\"%s\"} %.3f\n", a, items[i].consistency);
  }
  fprintf(fp, "# HELP neo_model_latency_ms Smoothed model latency in milliseconds\n");
  fprintf(fp, "# TYPE neo_model_latency_ms gauge\n");
  for (i = 0; i < count; i++) {
    char a[128];
    prom_escape_label(items[i].model_alias, a, sizeof(a));
    fprintf(fp, "neo_model_latency_ms{alias=\"%s\"} %ld\n", a, items[i].model_ms);
  }
  fprintf(fp, "# HELP neo_model_samples_total Cumulative telemetry samples\n");
  fprintf(fp, "# TYPE neo_model_samples_total counter\n");
  for (i = 0; i < count; i++) {
    char a[128];
    prom_escape_label(items[i].model_alias, a, sizeof(a));
    fprintf(fp, "neo_model_samples_total{alias=\"%s\"} %d\n", a, items[i].samples);
  }
  return 0;
}
