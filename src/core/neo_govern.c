/*
 * 白盒治理与版本发布实现：Release Manifest、提案门禁（verify-proposal）、白盒晋升（promote）
 * 与脱敏黑匣子事故快照（incidents）。严守 AGENTS.md 安全边界：绝不落盘 api_key，绝不自动热加载。
 */
#include "neo_govern.h"
#include "capability_matrix.h"
#include "dag.h"
#include "neo_events.h"
#include "neo_telemetry.h"
#include "yyjson.h"
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t n) {
  const unsigned char *p = (const unsigned char *)data;
  size_t i;
  for (i = 0; i < n; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint64_t fnv1a_str(uint64_t h, const char *s) {
  if (!s) return fnv1a_update(h, "\0", 1);
  return fnv1a_update(h, s, strlen(s) + 1);
}

static int file_digest_hex(const char *path, char *out, size_t cap) {
  FILE *f;
  unsigned char buf[4096];
  size_t n;
  uint64_t h = 14695981039346656037ULL;
  if (!path || !out || cap < 17) return -1;
  f = fopen(path, "rb");
  if (!f) return -1;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) h = fnv1a_update(h, buf, n);
  fclose(f);
  snprintf(out, cap, "%016llx", (unsigned long long)h);
  return 0;
}

static void ensure_dir_recursive(const char *dir) {
  char buf[PATH_MAX];
  char *p;
  size_t n;
  if (!dir || !dir[0]) return;
  n = strlen(dir);
  if (n >= sizeof(buf)) return;
  memcpy(buf, dir, n + 1);
  for (p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(buf, 0755);
      *p = '/';
    }
  }
  (void)mkdir(buf, 0755);
}

static int valid_asset_name(const char *name) {
  size_t i, n;
  if (!name || !name[0]) return 0;
  n = strlen(name);
  if (n > 64) return 0;
  for (i = 0; i < n; i++) {
    char c = name[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '_' || c == '-')
      continue;
    return 0;
  }
  return 1;
}

static int is_reserved_builtin_name(const char *name) {
  if (!name) return 0;
  return strcmp(name, "read_file") == 0 || strcmp(name, "write_file") == 0 ||
         strcmp(name, "list_dir") == 0 || strcmp(name, "http_get") == 0 ||
         strcmp(name, "grep") == 0 || strcmp(name, "run_command") == 0 ||
         strcmp(name, "stat") == 0 || strcmp(name, "mkdir") == 0 ||
         strcmp(name, "append_file") == 0 || strcmp(name, "propose_capability") == 0 ||
         strcmp(name, "memory_add") == 0 || strcmp(name, "edit_file") == 0 ||
         strcmp(name, "apply_patch") == 0 || strcmp(name, "glob") == 0 ||
         strcmp(name, "delete_file") == 0 || strcmp(name, "copy_file") == 0 ||
         strcmp(name, "move_file") == 0;
}

void neo_govern_compute_release_id(const agent_config_t *conf, char *out, size_t cap) {
  uint64_t h = 14695981039346656037ULL;
  int i;
  if (!out || cap < 17) return;
  if (!conf) {
    snprintf(out, cap, "0000000000000000");
    return;
  }
  /* 仅纳入脱敏后的结构与契约字段，绝不纳入 api_key。 */
  h = fnv1a_str(h, conf->default_model);
  h = fnv1a_str(h, conf->model.name);
  h = fnv1a_str(h, conf->model.driver.prompt_style);
  for (i = 0; i < conf->model_count; i++) {
    h = fnv1a_str(h, conf->models[i].alias);
    h = fnv1a_str(h, conf->models[i].name);
    h = fnv1a_str(h, conf->models[i].driver.prompt_style);
    h = fnv1a_update(h, &conf->models[i].tier, sizeof(conf->models[i].tier));
  }
  for (i = 0; i < conf->tools.command_count; i++) {
    h = fnv1a_str(h, conf->tools.commands[i].name);
    h = fnv1a_str(h, conf->tools.commands[i].when);
  }
  for (i = 0; i < conf->dag_count; i++) {
    h = fnv1a_str(h, conf->dags[i].name);
    h = fnv1a_str(h, conf->dags[i].requires);
    h = fnv1a_update(h, &conf->dags[i].step_count, sizeof(conf->dags[i].step_count));
  }
  for (i = 0; i < conf->rules.path_count; i++) h = fnv1a_str(h, conf->rules.paths[i]);
  for (i = 0; i < conf->role_count; i++) {
    h = fnv1a_str(h, conf->roles[i].name);
    h = fnv1a_str(h, conf->roles[i].model);
  }
  snprintf(out, cap, "%016llx", (unsigned long long)h);
}

int neo_govern_emit_release_manifest(const agent_config_t *conf, const char *tag,
                                     const char *out_path, FILE *fp) {
  char rel_id[32];
  yyjson_mut_doc *doc;
  yyjson_mut_val *root, *models_arr, *caps_arr, *dags_arr, *roles_arr, *rules_arr;
  capability_matrix_t mx;
  char *json;
  int i;

  if (!conf) return -1;
  if (!fp) fp = stdout;
  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));

  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return -1;
  root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_int(doc, root, "schema_version", 1);
  yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
  yyjson_mut_obj_add_str(doc, root, "tag", (tag && tag[0]) ? tag : "dev");
  yyjson_mut_obj_add_int(doc, root, "created_at", (int64_t)time(NULL));
  yyjson_mut_obj_add_bool(doc, root, "shell_enabled", conf->tools.shell_enabled ? true : false);

  /* 脱敏模型池 + 实时 Telemetry 水位（严禁写入 api_key） */
  models_arr = yyjson_mut_arr(doc);
  if (conf->model_count > 0) {
    for (i = 0; i < conf->model_count; i++) {
      const model_config_t *m = &conf->models[i];
      double live_score = -1.0;
      int from_live = 0;
      int eff_tier = neo_telemetry_effective_tier(conf, m, &live_score, &from_live);
      yyjson_mut_val *mo = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, mo, "alias", m->alias ? m->alias : "default");
      yyjson_mut_obj_add_str(doc, mo, "provider", m->provider ? m->provider : "");
      yyjson_mut_obj_add_str(doc, mo, "name", m->name ? m->name : "");
      yyjson_mut_obj_add_int(doc, mo, "declared_tier", m->tier);
      yyjson_mut_obj_add_int(doc, mo, "effective_tier", eff_tier);
      if (from_live) yyjson_mut_obj_add_real(doc, mo, "live_score", live_score);
      yyjson_mut_obj_add_str(doc, mo, "driver_style",
                             m->driver.prompt_style ? m->driver.prompt_style : "default");
      yyjson_mut_arr_append(models_arr, mo);
    }
  } else {
    double live_score = -1.0;
    int from_live = 0;
    int eff_tier = neo_telemetry_effective_tier(conf, &conf->model, &live_score, &from_live);
    yyjson_mut_val *mo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, mo, "alias", "default");
    yyjson_mut_obj_add_str(doc, mo, "provider", conf->model.provider ? conf->model.provider : "");
    yyjson_mut_obj_add_str(doc, mo, "name", conf->model.name ? conf->model.name : "");
    yyjson_mut_obj_add_int(doc, mo, "declared_tier", conf->model.tier);
    yyjson_mut_obj_add_int(doc, mo, "effective_tier", eff_tier);
    if (from_live) yyjson_mut_obj_add_real(doc, mo, "live_score", live_score);
    yyjson_mut_arr_append(models_arr, mo);
  }
  yyjson_mut_obj_add_val(doc, root, "models", models_arr);

  /* 能力矩阵快照（仅已启用行） */
  caps_arr = yyjson_mut_arr(doc);
  capability_matrix_init(&mx);
  if (capability_matrix_build_from_config(&mx, conf) == 0) {
    for (i = 0; i < mx.count; i++) {
      if (!mx.rows[i].enabled || !mx.rows[i].name) continue;
      yyjson_mut_arr_add_strcpy(doc, caps_arr, mx.rows[i].name);
    }
  }
  capability_matrix_free(&mx);
  yyjson_mut_obj_add_val(doc, root, "capabilities", caps_arr);

  dags_arr = yyjson_mut_arr(doc);
  for (i = 0; i < conf->dag_count; i++) {
    yyjson_mut_val *do_ = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, do_, "name", conf->dags[i].name ? conf->dags[i].name : "");
    yyjson_mut_obj_add_int(doc, do_, "steps", conf->dags[i].step_count);
    if (conf->dags[i].requires && conf->dags[i].requires[0])
      yyjson_mut_obj_add_str(doc, do_, "requires", conf->dags[i].requires);
    yyjson_mut_arr_append(dags_arr, do_);
  }
  yyjson_mut_obj_add_val(doc, root, "dags", dags_arr);

  roles_arr = yyjson_mut_arr(doc);
  for (i = 0; i < conf->role_count; i++) {
    yyjson_mut_val *ro = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, ro, "name", conf->roles[i].name ? conf->roles[i].name : "");
    if (conf->roles[i].model && conf->roles[i].model[0])
      yyjson_mut_obj_add_str(doc, ro, "model", conf->roles[i].model);
    yyjson_mut_arr_append(roles_arr, ro);
  }
  yyjson_mut_obj_add_val(doc, root, "roles", roles_arr);

  rules_arr = yyjson_mut_arr(doc);
  for (i = 0; i < conf->rules.path_count; i++) {
    if (conf->rules.paths[i]) yyjson_mut_arr_add_str(doc, rules_arr, conf->rules.paths[i]);
  }
  yyjson_mut_obj_add_val(doc, root, "rules", rules_arr);

  json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
  yyjson_mut_doc_free(doc);
  if (!json) return -1;

  if (out_path && out_path[0]) {
    FILE *f;
    if (strstr(out_path, "..")) {
      fprintf(stderr, "neo release: output path must not contain ..\n");
      free(json);
      return -1;
    }
    f = fopen(out_path, "w");
    if (!f) {
      fprintf(stderr, "neo release: cannot write %s: %s\n", out_path, strerror(errno));
      free(json);
      return -1;
    }
    fputs(json, f);
    fputc('\n', f);
    fclose(f);
  } else {
    fputs(json, fp);
    fputc('\n', fp);
  }
  free(json);
  return 0;
}

typedef struct {
  int passed;
  char kind[24]; /* "capability" | "dag" */
  char name[80];
  char digest[32];
  char default_target[128];
  char errors[8][192];
  int error_count;
  char warnings[8][192];
  int warning_count;
} verify_report_t;

static void rep_err(verify_report_t *r, const char *msg) {
  r->passed = 0;
  if (r->error_count < 8) snprintf(r->errors[r->error_count++], 192, "%s", msg);
}

static void rep_warn(verify_report_t *r, const char *msg) {
  if (r->warning_count < 8) snprintf(r->warnings[r->warning_count++], 192, "%s", msg);
}

/*
 * 内部提案核查核心：
 * 1) JSON5 语法；2) 识别 capability vs dag；3) Policy 红线（禁止 .. 与裸 PATH 解释器）；
 * 4) AGENTS.md §4.1 选型元数据检查（when 必填）；5) DAG requires 预检矩阵。
 */
static int run_verify_core(const agent_config_t *conf, const char *proposal_path,
                           verify_report_t *rep) {
  yyjson_read_err err;
  yyjson_doc *doc;
  yyjson_val *root, *vname, *vdesc, *vwhen, *vwnot, *vout;
  const char *name;
  const char *desc;

  memset(rep, 0, sizeof(*rep));
  rep->passed = 1;
  if (!proposal_path || !proposal_path[0]) {
    rep_err(rep, "proposal path required");
    return -1;
  }
  if (file_digest_hex(proposal_path, rep->digest, sizeof(rep->digest)) != 0) {
    rep_err(rep, "cannot open proposal file");
    return -1;
  }

  memset(&err, 0, sizeof(err));
  doc = yyjson_read_file(proposal_path, YYJSON_READ_JSON5, NULL, &err);
  if (!doc) {
    char msg[192];
    snprintf(msg, sizeof(msg), "JSON5 parse error: %s (pos %zu)",
             err.msg ? err.msg : "invalid", (size_t)err.pos);
    rep_err(rep, msg);
    return -1;
  }
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    rep_err(rep, "proposal root must be a JSON5 object");
    yyjson_doc_free(doc);
    return -1;
  }

  /* 判定提案类型：含 steps 为 DAG，含 argv 或在 capabilities/ 下为能力提案。 */
  if (yyjson_obj_get(root, "steps")) {
    snprintf(rep->kind, sizeof(rep->kind), "dag");
    snprintf(rep->default_target, sizeof(rep->default_target), "dags/workspace");
  } else {
    snprintf(rep->kind, sizeof(rep->kind), "capability");
    snprintf(rep->default_target, sizeof(rep->default_target), "capabilities/extensions");
  }

  vname = yyjson_obj_get(root, "name");
  name = yyjson_is_str(vname) ? yyjson_get_str(vname) : NULL;
  if (!valid_asset_name(name)) {
    rep_err(rep, "name required and must match [A-Za-z0-9_-] (max 64)");
  } else {
    snprintf(rep->name, sizeof(rep->name), "%s", name);
  }

  vdesc = yyjson_obj_get(root, "description");
  desc = yyjson_is_str(vdesc) ? yyjson_get_str(vdesc) : NULL;
  if (!desc || strlen(desc) < 4) rep_err(rep, "description required (non-empty meaningful text)");

  /* 选型元数据硬门禁（AGENTS.md §4.1）：when 必填，避免模型无法选型。 */
  vwhen = yyjson_obj_get(root, "when");
  if (!vwhen || (!yyjson_is_str(vwhen) && !yyjson_is_arr(vwhen)) ||
      (yyjson_is_str(vwhen) && !yyjson_get_str(vwhen)[0]) ||
      (yyjson_is_arr(vwhen) && yyjson_arr_size(vwhen) == 0)) {
    rep_err(rep, "selection metadata 'when' required (string or non-empty string array)");
  }
  vwnot = yyjson_obj_get(root, "when_not");
  if (!vwnot) rep_warn(rep, "recommended metadata 'when_not' is missing");

  if (strcmp(rep->kind, "capability") == 0) {
    yyjson_val *argv = yyjson_obj_get(root, "argv");
    if (name && is_reserved_builtin_name(name))
      rep_err(rep, "capability name collides with reserved builtin");
    if (!yyjson_is_arr(argv) || yyjson_arr_size(argv) < 1) {
      rep_err(rep, "capability requires non-empty argv array");
    } else {
      yyjson_val *a0 = yyjson_arr_get(argv, 0);
      const char *exe = yyjson_is_str(a0) ? yyjson_get_str(a0) : NULL;
      if (!exe || !exe[0]) {
        rep_err(rep, "argv[0] must be non-empty string");
      } else {
        if (strstr(exe, "..")) rep_err(rep, "policy violation: argv[0] must not contain '..'");
        /* 按 AGENTS.md §3.6：禁止不查路径的裸名（如 sh / bash / rm / python）。 */
        if (!strchr(exe, '/')) {
          rep_err(rep,
                  "policy violation: argv[0] must be relative path (./...) or explicit absolute path, not bare PATH name");
        }
      }
    }
  } else {
    /* DAG 提案校验：检查 steps 结构，并在提供 conf 时预检 requires 能力矩阵。 */
    agent_config_t tmp;
    yyjson_val *steps = yyjson_obj_get(root, "steps");
    vout = yyjson_obj_get(root, "outcome");
    if (!vout) rep_warn(rep, "recommended DAG metadata 'outcome' is missing");
    if (!yyjson_is_arr(steps) || yyjson_arr_size(steps) < 1) {
      rep_err(rep, "DAG requires non-empty steps array");
    } else {
      config_init(&tmp);
      if (config_append_dag_val(&tmp, root, "proposal") != 0 || tmp.dag_count < 1) {
        rep_err(rep, "DAG structure validation failed");
      } else {
        if (conf && config_validate_one_dag(conf, &tmp.dags[0]) != 0)
          rep_err(rep, "DAG step topology/model/role validation failed");
        if (conf && tmp.dags[0].requires && tmp.dags[0].requires[0]) {
          if (dag_check_requires(conf, "verify-proposal", &tmp.dags[0]) != 0)
            rep_err(rep, "DAG requires missing or disabled capability in current Capability Matrix");
        }
      }
      config_free(&tmp);
    }
  }

  yyjson_doc_free(doc);
  return rep->passed ? 0 : -1;
}

int neo_govern_verify_proposal(const agent_config_t *conf, const char *proposal_path,
                               int as_json, FILE *out) {
  verify_report_t rep;
  int rc;
  int i;
  if (!out) out = stdout;
  rc = run_verify_core(conf, proposal_path, &rep);

  if (as_json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root, *errs, *warns;
    char *s;
    if (!doc) return -1;
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "passed", rep.passed ? true : false);
    yyjson_mut_obj_add_str(doc, root, "proposal", proposal_path ? proposal_path : "");
    yyjson_mut_obj_add_str(doc, root, "kind", rep.kind[0] ? rep.kind : "unknown");
    yyjson_mut_obj_add_str(doc, root, "name", rep.name);
    yyjson_mut_obj_add_str(doc, root, "digest", rep.digest);
    yyjson_mut_obj_add_str(doc, root, "default_target", rep.default_target);
    errs = yyjson_mut_arr(doc);
    for (i = 0; i < rep.error_count; i++) yyjson_mut_arr_add_str(doc, errs, rep.errors[i]);
    yyjson_mut_obj_add_val(doc, root, "errors", errs);
    warns = yyjson_mut_arr(doc);
    for (i = 0; i < rep.warning_count; i++) yyjson_mut_arr_add_str(doc, warns, rep.warnings[i]);
    yyjson_mut_obj_add_val(doc, root, "warnings", warns);
    s = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
    yyjson_mut_doc_free(doc);
    if (!s) return -1;
    fputs(s, out);
    fputc('\n', out);
    free(s);
    return rc;
  }

  fprintf(out, "=== Proposal Evidence Card ===\n");
  fprintf(out, "Status:   %s\n", rep.passed ? "PASS" : "FAIL");
  fprintf(out, "Proposal: %s\n", proposal_path ? proposal_path : "?");
  fprintf(out, "Kind:     %s   Name: %s   Digest: %s\n",
          rep.kind[0] ? rep.kind : "?", rep.name[0] ? rep.name : "?",
          rep.digest[0] ? rep.digest : "-");
  fprintf(out, "Target:   %s/%s.json5\n", rep.default_target,
          rep.name[0] ? rep.name : "<name>");
  for (i = 0; i < rep.error_count; i++) fprintf(out, "  [FAIL] %s\n", rep.errors[i]);
  for (i = 0; i < rep.warning_count; i++) fprintf(out, "  [WARN] %s\n", rep.warnings[i]);
  return rc;
}

static int copy_file_bytes(const char *src, const char *dst) {
  FILE *fi, *fo;
  unsigned char buf[4096];
  size_t n;
  fi = fopen(src, "rb");
  if (!fi) return -1;
  fo = fopen(dst, "wb");
  if (!fo) {
    fclose(fi);
    return -1;
  }
  while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) {
    if (fwrite(buf, 1, n, fo) != n) {
      fclose(fi);
      fclose(fo);
      return -1;
    }
  }
  fclose(fi);
  if (fclose(fo) != 0) return -1;
  return 0;
}

int neo_govern_promote_proposal(const agent_config_t *conf, const char *proposal_path,
                                const char *target_dir, const char *reason, int force, FILE *out) {
  verify_report_t rep;
  const char *dir;
  char dest[PATH_MAX];
  char backup[PATH_MAX];
  char rel_id[32];
  struct stat st;
  int had_prev = 0;

  if (!out) out = stdout;
  if (run_verify_core(conf, proposal_path, &rep) != 0) {
    (void)neo_govern_verify_proposal(conf, proposal_path, 0, stderr);
    fprintf(stderr, "neo promote: blocked by verification gate\n");
    return -1;
  }

  dir = (target_dir && target_dir[0]) ? target_dir : rep.default_target;
  if (strstr(dir, "..")) {
    fprintf(stderr, "neo promote: target_dir must not contain '..'\n");
    return -1;
  }
  ensure_dir_recursive(dir);
  if (snprintf(dest, sizeof(dest), "%s/%s.json5", dir, rep.name) >= (int)sizeof(dest)) return -1;

  if (stat(dest, &st) == 0) {
    if (!force) {
      fprintf(stderr, "neo promote: destination '%s' already exists (use --force to overwrite with backup)\n",
              dest);
      return -1;
    }
    if (snprintf(backup, sizeof(backup), "%s.bak.%ld", dest, (long)time(NULL)) >= (int)sizeof(backup))
      return -1;
    if (copy_file_bytes(dest, backup) != 0) {
      fprintf(stderr, "neo promote: failed to create rollback backup %s\n", backup);
      return -1;
    }
    had_prev = 1;
  } else {
    backup[0] = '\0';
  }

  if (copy_file_bytes(proposal_path, dest) != 0) {
    fprintf(stderr, "neo promote: copy '%s' -> '%s' failed\n", proposal_path, dest);
    return -1;
  }

  /* 落盘白盒晋升轨迹，供人类与异构 AI 审计及回滚。 */
  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));
  ensure_dir_recursive(".neo");
  {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root;
    char *line;
    FILE *pf;
    if (doc) {
      root = yyjson_mut_obj(doc);
      yyjson_mut_doc_set_root(doc, root);
      yyjson_mut_obj_add_int(doc, root, "v", 1);
      yyjson_mut_obj_add_int(doc, root, "ts", (int64_t)time(NULL));
      yyjson_mut_obj_add_str(doc, root, "action", "promote");
      yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
      yyjson_mut_obj_add_str(doc, root, "kind", rep.kind);
      yyjson_mut_obj_add_str(doc, root, "name", rep.name);
      yyjson_mut_obj_add_str(doc, root, "proposal", proposal_path);
      yyjson_mut_obj_add_str(doc, root, "dest", dest);
      yyjson_mut_obj_add_str(doc, root, "digest", rep.digest);
      yyjson_mut_obj_add_str(doc, root, "reason", (reason && reason[0]) ? reason : "verified promote");
      if (had_prev) yyjson_mut_obj_add_str(doc, root, "backup", backup);
      line = yyjson_mut_write(doc, 0, NULL);
      yyjson_mut_doc_free(doc);
      if (line) {
        pf = fopen(".neo/promotions.jsonl", "a");
        if (pf) {
          fputs(line, pf);
          fputc('\n', pf);
          fclose(pf);
        }
        free(line);
      }
    }
  }

  fprintf(out, "promoted: %s -> %s (digest=%s release=%s)\n", proposal_path, dest, rep.digest,
          rel_id);
  if (had_prev)
    fprintf(out, "rollback: neo rollback --name %s   (or: cp %s %s)\n", rep.name, backup, dest);
  else
    fprintf(out, "rollback: neo rollback --name %s   (or: rm %s)\n", rep.name, dest);
  return 0;
}

typedef struct {
  long ts;
  char action[24];
  char name[80];
  char dest[PATH_MAX];
  char backup[PATH_MAX];
} promo_entry_t;

int neo_govern_rollback_promotion(const agent_config_t *conf, const char *name_filter,
                                  int as_json, FILE *out) {
  FILE *f;
  char line[4096];
  promo_entry_t *entries = NULL;
  int n = 0, cap = 0;
  int target_idx = -1;
  int i;
  char rel_id[32];
  const char *mode_desc;

  if (!out) out = stdout;
  f = fopen(".neo/promotions.jsonl", "r");
  if (!f) {
    fprintf(stderr, "neo rollback: no .neo/promotions.jsonl found\n");
    return -1;
  }
  while (fgets(line, sizeof(line), f)) {
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    yyjson_val *root, *v;
    promo_entry_t e;
    if (!doc) continue;
    root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
      yyjson_doc_free(doc);
      continue;
    }
    memset(&e, 0, sizeof(e));
    v = yyjson_obj_get(root, "ts");
    if (yyjson_is_int(v) || yyjson_is_uint(v)) e.ts = (long)yyjson_get_sint(v);
    v = yyjson_obj_get(root, "action");
    snprintf(e.action, sizeof(e.action), "%s", yyjson_is_str(v) ? yyjson_get_str(v) : "promote");
    v = yyjson_obj_get(root, "name");
    if (yyjson_is_str(v)) snprintf(e.name, sizeof(e.name), "%s", yyjson_get_str(v));
    v = yyjson_obj_get(root, "dest");
    if (yyjson_is_str(v)) snprintf(e.dest, sizeof(e.dest), "%s", yyjson_get_str(v));
    v = yyjson_obj_get(root, "backup");
    if (yyjson_is_str(v)) snprintf(e.backup, sizeof(e.backup), "%s", yyjson_get_str(v));
    yyjson_doc_free(doc);
    if (!e.dest[0]) continue;
    if (n >= cap) {
      int ncap = cap ? cap * 2 : 16;
      promo_entry_t *ne = realloc(entries, (size_t)ncap * sizeof(promo_entry_t));
      if (!ne) {
        free(entries);
        fclose(f);
        return -1;
      }
      entries = ne;
      cap = ncap;
    }
    entries[n++] = e;
  }
  fclose(f);

  /* 从后往前找最新一条尚未被 rollback 抵消的 promote 记录。 */
  for (i = n - 1; i >= 0; i--) {
    int j, already_rb = 0;
    if (strcmp(entries[i].action, "promote") != 0) continue;
    if (name_filter && name_filter[0] && strcmp(entries[i].name, name_filter) != 0) continue;
    for (j = i + 1; j < n; j++) {
      if (strcmp(entries[j].action, "rollback") == 0 &&
          strcmp(entries[j].dest, entries[i].dest) == 0) {
        already_rb = 1;
        break;
      }
    }
    if (!already_rb) {
      target_idx = i;
      break;
    }
  }

  if (target_idx < 0) {
    fprintf(stderr, "neo rollback: no active promotion found%s%s\n",
            (name_filter && name_filter[0]) ? " for " : "",
            (name_filter && name_filter[0]) ? name_filter : "");
    free(entries);
    return -1;
  }

  if (strstr(entries[target_idx].dest, "..") ||
      (entries[target_idx].backup[0] && strstr(entries[target_idx].backup, ".."))) {
    fprintf(stderr, "neo rollback: rejected unsafe path containing ..\n");
    free(entries);
    return -1;
  }

  if (entries[target_idx].backup[0]) {
    if (copy_file_bytes(entries[target_idx].backup, entries[target_idx].dest) != 0) {
      fprintf(stderr, "neo rollback: failed restoring %s -> %s\n",
              entries[target_idx].backup, entries[target_idx].dest);
      free(entries);
      return -1;
    }
    mode_desc = "restored_backup";
  } else {
    if (remove(entries[target_idx].dest) != 0 && errno != ENOENT) {
      fprintf(stderr, "neo rollback: failed removing %s: %s\n",
              entries[target_idx].dest, strerror(errno));
      free(entries);
      return -1;
    }
    mode_desc = "removed_new";
  }

  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));
  {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
      yyjson_mut_val *root = yyjson_mut_obj(doc);
      char *jline;
      FILE *pf;
      yyjson_mut_doc_set_root(doc, root);
      yyjson_mut_obj_add_int(doc, root, "v", 1);
      yyjson_mut_obj_add_int(doc, root, "ts", (int64_t)time(NULL));
      yyjson_mut_obj_add_str(doc, root, "action", "rollback");
      yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
      yyjson_mut_obj_add_str(doc, root, "name", entries[target_idx].name);
      yyjson_mut_obj_add_str(doc, root, "dest", entries[target_idx].dest);
      yyjson_mut_obj_add_str(doc, root, "mode", mode_desc);
      if (entries[target_idx].backup[0])
        yyjson_mut_obj_add_str(doc, root, "restored_from", entries[target_idx].backup);
      jline = yyjson_mut_write(doc, 0, NULL);
      yyjson_mut_doc_free(doc);
      if (jline) {
        pf = fopen(".neo/promotions.jsonl", "a");
        if (pf) {
          fputs(jline, pf);
          fputc('\n', pf);
          fclose(pf);
        }
        free(jline);
      }
    }
  }

  if (as_json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
      yyjson_mut_val *root = yyjson_mut_obj(doc);
      char *s;
      yyjson_mut_doc_set_root(doc, root);
      yyjson_mut_obj_add_bool(doc, root, "ok", true);
      yyjson_mut_obj_add_str(doc, root, "name", entries[target_idx].name);
      yyjson_mut_obj_add_str(doc, root, "dest", entries[target_idx].dest);
      yyjson_mut_obj_add_str(doc, root, "mode", mode_desc);
      if (entries[target_idx].backup[0])
        yyjson_mut_obj_add_str(doc, root, "restored_from", entries[target_idx].backup);
      s = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
      yyjson_mut_doc_free(doc);
      if (s) {
        fputs(s, out);
        fputc('\n', out);
        free(s);
      }
    }
  } else {
    fprintf(out, "rolled back: %s (%s -> %s)\n", entries[target_idx].name, mode_desc,
            entries[target_idx].dest);
  }

  free(entries);
  return 0;
}

static void sanitize_id(const char *src, char *out, size_t cap) {
  size_t i = 0;
  if (!out || cap == 0) return;
  if (!src || !src[0]) {
    snprintf(out, cap, "unknown");
    return;
  }
  for (; *src && i + 1 < cap; src++) {
    char c = *src;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '_' || c == '-')
      out[i++] = c;
    else
      out[i++] = '_';
  }
  out[i] = '\0';
}

int neo_govern_record_incident(const agent_config_t *conf, const char *dag_name,
                               const char *step_id, const char *step_type,
                               const model_config_t *m, const char *reason,
                               char *out_path, size_t out_cap) {
  const char *env_dir = getenv("NEO_INCIDENT_DIR");
  const char *dir = (env_dir && env_dir[0]) ? env_dir : ".neo/incidents";
  char safe_dag[64], safe_step[64], rel_id[32], path[PATH_MAX];
  double live_score = -1.0;
  int from_live = 0;
  int eff_tier = -1;
  yyjson_mut_doc *doc;
  yyjson_mut_val *root;
  char *json;
  FILE *f;
  long now = (long)time(NULL);

  if (out_path && out_cap > 0) out_path[0] = '\0';
  if (strstr(dir, "..")) return -1;
  ensure_dir_recursive(dir);
  sanitize_id(dag_name, safe_dag, sizeof(safe_dag));
  sanitize_id(step_id, safe_step, sizeof(safe_step));
  if (snprintf(path, sizeof(path), "%s/inc-%ld-%s-%s.json5", dir, now, safe_dag, safe_step) >=
      (int)sizeof(path))
    return -1;

  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));
  if (m) eff_tier = neo_telemetry_effective_tier(conf, m, &live_score, &from_live);

  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return -1;
  root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_int(doc, root, "schema_version", 1);
  yyjson_mut_obj_add_int(doc, root, "ts", (int64_t)now);
  yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
  yyjson_mut_obj_add_str(doc, root, "dag", dag_name ? dag_name : "");
  yyjson_mut_obj_add_str(doc, root, "step", step_id ? step_id : "");
  yyjson_mut_obj_add_str(doc, root, "step_type", step_type ? step_type : "");
  if (m) {
    yyjson_mut_obj_add_str(doc, root, "model_alias",
                           (m->alias && m->alias[0]) ? m->alias : "default");
    yyjson_mut_obj_add_str(doc, root, "model_name", m->name ? m->name : "");
    yyjson_mut_obj_add_str(doc, root, "driver",
                           (m->driver.prompt_style && m->driver.prompt_style[0])
                               ? m->driver.prompt_style
                               : "default");
    yyjson_mut_obj_add_int(doc, root, "effective_tier", eff_tier);
    if (from_live) yyjson_mut_obj_add_real(doc, root, "live_score", live_score);
  }
  yyjson_mut_obj_add_str(doc, root, "reason", (reason && reason[0]) ? reason : "step failed");
  yyjson_mut_obj_add_str(doc, root, "triage_dag", "dev_distill_incident");

  json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
  yyjson_mut_doc_free(doc);
  if (!json) return -1;

  f = fopen(path, "w");
  if (!f) {
    free(json);
    return -1;
  }
  fputs(json, f);
  fputc('\n', f);
  fclose(f);
  free(json);

  if (out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", path);
  return 0;
}

static void mem_digest_hex(const char *s, char *out, size_t cap) {
  uint64_t h = 14695981039346656037ULL;
  if (!out || cap < 17) return;
  if (s && s[0]) h = fnv1a_update(h, s, strlen(s));
  snprintf(out, cap, "%016llx", (unsigned long long)h);
}

/* 逐行比较两份文本，统计总行数、匹配行数及首处差异行号（1-based；0 表示完全一致）。 */
static void compute_line_diff(const char *a, const char *b,
                              int *out_lines_a, int *out_lines_b,
                              int *out_same_lines, int *out_first_diff_line) {
  const char *pa = a ? a : "";
  const char *pb = b ? b : "";
  int la = 0, lb = 0, same = 0, first_diff = 0;
  int line_no = 0;

  while (*pa || *pb) {
    const char *na = *pa ? strchr(pa, '\n') : NULL;
    const char *nb = *pb ? strchr(pb, '\n') : NULL;
    size_t lena = *pa ? (na ? (size_t)(na - pa) : strlen(pa)) : 0;
    size_t lenb = *pb ? (nb ? (size_t)(nb - pb) : strlen(pb)) : 0;
    int has_a = (*pa != '\0');
    int has_b = (*pb != '\0');
    line_no++;
    if (has_a) la++;
    if (has_b) lb++;
    if (has_a && has_b && lena == lenb && (lena == 0 || memcmp(pa, pb, lena) == 0)) {
      same++;
    } else if (first_diff == 0) {
      first_diff = line_no;
    }
    if (has_a) pa = na ? (na + 1) : (pa + lena);
    if (has_b) pb = nb ? (nb + 1) : (pb + lenb);
  }
  if (out_lines_a) *out_lines_a = la;
  if (out_lines_b) *out_lines_b = lb;
  if (out_same_lines) *out_same_lines = same;
  if (out_first_diff_line) *out_first_diff_line = first_diff;
}

int neo_govern_shadow_run(const agent_config_t *conf, const char *dag_name,
                          const char *baseline_alias, const char *candidate_alias,
                          int verbose, int as_json, const char *out_path, FILE *fp) {
  const model_config_t *base_m;
  const model_config_t *cand_m;
  agent_config_t base_view, cand_view;
  model_config_t *cand_models = NULL;
  char *base_out = NULL;
  char *cand_out = NULL;
  long t0, base_ms, cand_ms;
  int base_rc, cand_rc, base_ok, cand_ok, identical;
  char base_dig[32], cand_dig[32], rel_id[32];
  int lines_a = 0, lines_b = 0, same_lines = 0, first_diff = 0;
  const char *verdict;
  int exit_rc;
  const char *base_label;
  const char *cand_label;
  double base_score = -1.0, cand_score = -1.0;
  int base_tier, cand_tier;

  if (!conf || !dag_name || !dag_name[0] || !candidate_alias || !candidate_alias[0]) {
    fprintf(stderr, "neo shadow: DAG name and --candidate MODEL_ALIAS required\n");
    return -1;
  }
  if (!fp) fp = stdout;
  if (!config_find_dag(conf, dag_name)) {
    fprintf(stderr, "neo shadow: unknown DAG '%s'\n", dag_name);
    return -1;
  }

  if (baseline_alias && baseline_alias[0]) {
    base_m = config_find_model(conf, baseline_alias);
    if (!base_m) {
      fprintf(stderr, "neo shadow: unknown --baseline model alias '%s'\n", baseline_alias);
      return -1;
    }
  } else {
    base_m = &conf->model;
  }
  cand_m = config_find_model(conf, candidate_alias);
  if (!cand_m) {
    fprintf(stderr, "neo shadow: unknown --candidate model alias '%s'\n", candidate_alias);
    return -1;
  }

  base_label = (base_m->alias && base_m->alias[0]) ? base_m->alias
               : (base_m->name ? base_m->name : "default");
  cand_label = (cand_m->alias && cand_m->alias[0]) ? cand_m->alias
               : (cand_m->name ? cand_m->name : candidate_alias);

  /* 构造 baseline 视图与 candidate 视图：
   * candidate 视图除替换 active model 外，若 DAG 某步显式引用了 baseline 别名，
   * 也通过临时浅拷贝 models 数组将其槽位透明重定向至 candidate（保留 alias 键），
   * 从而无需改写 DAG 文件即可完成真刀真枪的 A/B 影子双跑。 */
  config_view_with_model(&base_view, conf, base_m);
  config_view_with_model(&cand_view, conf, cand_m);
  if (conf->model_count > 0 && conf->models) {
    int i;
    cand_models = malloc((size_t)conf->model_count * sizeof(model_config_t));
    if (!cand_models) return -1;
    memcpy(cand_models, conf->models, (size_t)conf->model_count * sizeof(model_config_t));
    for (i = 0; i < conf->model_count; i++) {
      if (cand_models[i].alias && strcmp(cand_models[i].alias, base_label) == 0) {
        char *orig_alias = cand_models[i].alias;
        cand_models[i] = *cand_m;
        cand_models[i].alias = orig_alias;
      }
    }
    cand_view.models = cand_models;
  }

  t0 = neo_events_now_ms();
  base_rc = dag_run(&base_view, dag_name, &base_out, verbose);
  base_ms = neo_events_now_ms() - t0;

  t0 = neo_events_now_ms();
  cand_rc = dag_run(&cand_view, dag_name, &cand_out, verbose);
  cand_ms = neo_events_now_ms() - t0;

  free(cand_models);

  base_ok = (base_rc == 0) ? 1 : 0;
  cand_ok = (cand_rc == 0) ? 1 : 0;
  identical = (base_ok && cand_ok &&
               strcmp(base_out ? base_out : "", cand_out ? cand_out : "") == 0)
                  ? 1
                  : 0;
  mem_digest_hex(base_out, base_dig, sizeof(base_dig));
  mem_digest_hex(cand_out, cand_dig, sizeof(cand_dig));
  compute_line_diff(base_out, cand_out, &lines_a, &lines_b, &same_lines, &first_diff);
  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));
  base_tier = neo_telemetry_effective_tier(conf, base_m, &base_score, NULL);
  cand_tier = neo_telemetry_effective_tier(conf, cand_m, &cand_score, NULL);

  if (base_ok && cand_ok) {
    verdict = identical ? "parity_ok" : "diverged_review";
    exit_rc = 0;
  } else if (!base_ok && cand_ok) {
    verdict = "candidate_better";
    exit_rc = 0;
  } else if (base_ok && !cand_ok) {
    verdict = "candidate_regression";
    exit_rc = -1;
  } else {
    verdict = "both_failed";
    exit_rc = -1;
  }

  /* 落盘影子对比审计记录（不含 api_key 与长正文）。 */
  ensure_dir_recursive(".neo");
  {
    yyjson_mut_doc *ldoc = yyjson_mut_doc_new(NULL);
    if (ldoc) {
      yyjson_mut_val *r = yyjson_mut_obj(ldoc);
      char *line;
      FILE *lf;
      yyjson_mut_doc_set_root(ldoc, r);
      yyjson_mut_obj_add_int(ldoc, r, "v", 1);
      yyjson_mut_obj_add_int(ldoc, r, "ts", (int64_t)time(NULL));
      yyjson_mut_obj_add_str(ldoc, r, "release_id", rel_id);
      yyjson_mut_obj_add_str(ldoc, r, "dag", dag_name);
      yyjson_mut_obj_add_str(ldoc, r, "baseline", base_label);
      yyjson_mut_obj_add_str(ldoc, r, "candidate", cand_label);
      yyjson_mut_obj_add_bool(ldoc, r, "baseline_ok", base_ok ? true : false);
      yyjson_mut_obj_add_bool(ldoc, r, "candidate_ok", cand_ok ? true : false);
      yyjson_mut_obj_add_int(ldoc, r, "baseline_ms", (int64_t)base_ms);
      yyjson_mut_obj_add_int(ldoc, r, "candidate_ms", (int64_t)cand_ms);
      yyjson_mut_obj_add_bool(ldoc, r, "identical", identical ? true : false);
      yyjson_mut_obj_add_str(ldoc, r, "verdict", verdict);
      line = yyjson_mut_write(ldoc, 0, NULL);
      yyjson_mut_doc_free(ldoc);
      if (line) {
        lf = fopen(".neo/shadow_runs.jsonl", "a");
        if (lf) {
          fputs(line, lf);
          fputc('\n', lf);
          fclose(lf);
        }
        free(line);
      }
    }
  }

  if (as_json || (out_path && out_path[0])) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root, *bo, *co, *df;
    char *json;
    if (!doc) {
      free(base_out);
      free(cand_out);
      return -1;
    }
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
    yyjson_mut_obj_add_str(doc, root, "dag", dag_name);
    yyjson_mut_obj_add_str(doc, root, "verdict", verdict);
    yyjson_mut_obj_add_bool(doc, root, "identical", identical ? true : false);
    yyjson_mut_obj_add_int(doc, root, "delta_ms", (int64_t)(cand_ms - base_ms));

    bo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, bo, "alias", base_label);
    yyjson_mut_obj_add_str(doc, bo, "model", base_m->name ? base_m->name : "");
    yyjson_mut_obj_add_bool(doc, bo, "ok", base_ok ? true : false);
    yyjson_mut_obj_add_int(doc, bo, "elapsed_ms", (int64_t)base_ms);
    yyjson_mut_obj_add_int(doc, bo, "bytes", (int64_t)(base_out ? strlen(base_out) : 0));
    yyjson_mut_obj_add_str(doc, bo, "digest", base_dig);
    yyjson_mut_obj_add_int(doc, bo, "tier", base_tier);
    yyjson_mut_obj_add_val(doc, root, "baseline", bo);

    co = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, co, "alias", cand_label);
    yyjson_mut_obj_add_str(doc, co, "model", cand_m->name ? cand_m->name : "");
    yyjson_mut_obj_add_bool(doc, co, "ok", cand_ok ? true : false);
    yyjson_mut_obj_add_int(doc, co, "elapsed_ms", (int64_t)cand_ms);
    yyjson_mut_obj_add_int(doc, co, "bytes", (int64_t)(cand_out ? strlen(cand_out) : 0));
    yyjson_mut_obj_add_str(doc, co, "digest", cand_dig);
    yyjson_mut_obj_add_int(doc, co, "tier", cand_tier);
    yyjson_mut_obj_add_val(doc, root, "candidate", co);

    df = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, df, "baseline_lines", lines_a);
    yyjson_mut_obj_add_int(doc, df, "candidate_lines", lines_b);
    yyjson_mut_obj_add_int(doc, df, "matching_lines", same_lines);
    yyjson_mut_obj_add_int(doc, df, "first_diff_line", first_diff);
    yyjson_mut_obj_add_val(doc, root, "diff", df);

    json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
    yyjson_mut_doc_free(doc);
    if (json) {
      if (out_path && out_path[0]) {
        if (strstr(out_path, "..")) {
          fprintf(stderr, "neo shadow: output path must not contain ..\n");
          free(json);
          free(base_out);
          free(cand_out);
          return -1;
        }
        {
          FILE *of = fopen(out_path, "w");
          if (of) {
            fputs(json, of);
            fputc('\n', of);
            fclose(of);
          }
        }
      }
      if (as_json || !(out_path && out_path[0])) {
        fputs(json, fp);
        fputc('\n', fp);
      }
      free(json);
    }
  } else {
    fprintf(fp, "=== Neo Shadow Run Report (DAG=%s release=%s) ===\n", dag_name, rel_id);
    fprintf(fp, "Verdict:   %s (identical=%s, delta_ms=%+ld)\n",
            verdict, identical ? "yes" : "no", cand_ms - base_ms);
    fprintf(fp, "Baseline:  %-14s (%s)  ok=%d  ms=%ld  bytes=%zu  tier=L%d  digest=%s\n",
            base_label, base_m->name ? base_m->name : "", base_ok, base_ms,
            base_out ? strlen(base_out) : 0, base_tier, base_dig);
    fprintf(fp, "Candidate: %-14s (%s)  ok=%d  ms=%ld  bytes=%zu  tier=L%d  digest=%s\n",
            cand_label, cand_m->name ? cand_m->name : "", cand_ok, cand_ms,
            cand_out ? strlen(cand_out) : 0, cand_tier, cand_dig);
    fprintf(fp, "LineDiff:  baseline=%d  candidate=%d  matching=%d  first_diff_line=%d\n",
            lines_a, lines_b, same_lines, first_diff);
  }

  free(base_out);
  free(cand_out);
  return exit_rc;
}

static int count_json5_files(const char *dir) {
  DIR *d;
  struct dirent *ent;
  int n = 0;
  if (!dir || !dir[0]) return 0;
  d = opendir(dir);
  if (!d) return 0;
  while ((ent = readdir(d)) != NULL) {
    size_t l = strlen(ent->d_name);
    if (l > 6 && strcmp(ent->d_name + l - 6, ".json5") == 0) n++;
  }
  closedir(d);
  return n;
}

int neo_govern_doctor(const agent_config_t *conf, int as_json, FILE *out) {
  char rel_id[32];
  char ref_path[PATH_MAX];
  int ref_ok;
  int enabled_caps = 0;
  int dag_req_errors = 0;
  int degraded_models = 0;
  int prop_caps, prop_dags, incidents;
  const char *inc_env = getenv("NEO_INCIDENT_DIR");
  const char *inc_dir = (inc_env && inc_env[0]) ? inc_env : ".neo/incidents";
  capability_matrix_t mx;
  int i;

  if (!conf) return -1;
  if (!out) out = stdout;
  neo_govern_compute_release_id(conf, rel_id, sizeof(rel_id));
  ref_ok = (config_resolve_asset("config/baseline_reference.json5", ref_path, sizeof(ref_path)) == 0);

  capability_matrix_init(&mx);
  if (capability_matrix_build_from_config(&mx, conf) == 0) {
    for (i = 0; i < mx.count; i++)
      if (mx.rows[i].enabled) enabled_caps++;
  }
  capability_matrix_free(&mx);

  for (i = 0; i < conf->dag_count; i++) {
    if (conf->dags[i].requires && conf->dags[i].requires[0]) {
      if (dag_check_requires(conf, "doctor", &conf->dags[i]) != 0) dag_req_errors++;
    }
  }

  if (conf->model_count > 0) {
    for (i = 0; i < conf->model_count; i++) {
      int from_live = 0;
      int eff = neo_telemetry_effective_tier(conf, &conf->models[i], NULL, &from_live);
      if (from_live && conf->models[i].tier >= 0 && eff < conf->models[i].tier) degraded_models++;
    }
  } else {
    int from_live = 0;
    int eff = neo_telemetry_effective_tier(conf, &conf->model, NULL, &from_live);
    if (from_live && conf->model.tier >= 0 && eff < conf->model.tier) degraded_models++;
  }

  prop_caps = count_json5_files("capabilities/proposed");
  prop_dags = count_json5_files("dags/proposed");
  incidents = count_json5_files(inc_dir);

  if (as_json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root, *pol;
    char *s;
    if (!doc) return -1;
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "healthy", (dag_req_errors == 0) ? true : false);
    yyjson_mut_obj_add_str(doc, root, "release_id", rel_id);
    yyjson_mut_obj_add_int(doc, root, "models_in_pool", conf->model_count);
    yyjson_mut_obj_add_str(doc, root, "active_model", conf->model.name ? conf->model.name : "");
    yyjson_mut_obj_add_int(doc, root, "degraded_models", degraded_models);
    yyjson_mut_obj_add_int(doc, root, "enabled_capabilities", enabled_caps);
    yyjson_mut_obj_add_int(doc, root, "loaded_dags", conf->dag_count);
    yyjson_mut_obj_add_int(doc, root, "dag_requires_errors", dag_req_errors);
    yyjson_mut_obj_add_bool(doc, root, "baseline_reference_ok", ref_ok ? true : false);
    yyjson_mut_obj_add_int(doc, root, "pending_capability_proposals", prop_caps);
    yyjson_mut_obj_add_int(doc, root, "pending_dag_proposals", prop_dags);
    yyjson_mut_obj_add_int(doc, root, "incidents", incidents);
    pol = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, pol, "shell_enabled", conf->tools.shell_enabled ? true : false);
    yyjson_mut_obj_add_bool(doc, pol, "http_fetch_enabled",
                            conf->tools.http_fetch_enabled ? true : false);
    yyjson_mut_obj_add_bool(doc, pol, "dag_approve", conf->dag_runtime.approve ? true : false);
    yyjson_mut_obj_add_bool(doc, pol, "dag_resume", conf->dag_runtime.resume ? true : false);
    yyjson_mut_obj_add_val(doc, root, "policy", pol);
    s = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, NULL);
    yyjson_mut_doc_free(doc);
    if (!s) return -1;
    fputs(s, out);
    fputc('\n', out);
    free(s);
    return (dag_req_errors == 0) ? 0 : -1;
  }

  fprintf(out, "=== Neo System Doctor (release=%s) ===\n", rel_id);
  fprintf(out, "Status:       %s\n", (dag_req_errors == 0) ? "HEALTHY" : "ISSUES FOUND");
  fprintf(out, "Models:       active=%s  pool=%d  degraded=%d\n",
          conf->model.name ? conf->model.name : "?", conf->model_count, degraded_models);
  fprintf(out, "Capabilities: enabled=%d  shell=%s  http_fetch=%s\n",
          enabled_caps, conf->tools.shell_enabled ? "ON (caution)" : "off",
          conf->tools.http_fetch_enabled ? "on" : "off");
  fprintf(out, "DAGs:         loaded=%d  requires_errors=%d  approve=%s  resume=%s\n",
          conf->dag_count, dag_req_errors,
          conf->dag_runtime.approve ? "on" : "off",
          conf->dag_runtime.resume ? "on" : "off");
  fprintf(out, "Baseline Ref: %s\n", ref_ok ? ref_path : "not found (optional)");
  fprintf(out, "Governance:   proposed_caps=%d  proposed_dags=%d  incidents=%d\n",
          prop_caps, prop_dags, incidents);
  return (dag_req_errors == 0) ? 0 : -1;
}
