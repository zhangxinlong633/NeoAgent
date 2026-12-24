/*
 * neo plan / run：LLM 一次性规划；执行期不重规划。
 * 先尝试 {"use":[...]} 选型目录 DAG，失败再抽完整 dags JSON。
 */
#include "plan.h"
#include "capability_matrix.h"
#include "llm.h"
#include "dag.h"
#include "dag_dir.h"
#include "neo_events.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdbool.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>
#include <time.h>

#define PLAN_SNAPSHOT_MAX_ENTRIES 1200
#define PLAN_SNAPSHOT_MAX_DEPTH 3

typedef struct {
  char *path;
  int score;
} plan_snapshot_entry_t;

typedef struct {
  plan_snapshot_entry_t *items;
  int count;
  int cap;
  int discovered;
  char words[8][32];
  int word_count;
  unsigned concepts;
} plan_snapshot_t;

#define PLAN_CONCEPT_ENTITY  (1u << 0)
#define PLAN_CONCEPT_PLANNER (1u << 1)
#define PLAN_CONCEPT_DAG     (1u << 2)
#define PLAN_CONCEPT_EVENTS  (1u << 3)
#define PLAN_CONCEPT_TESTS   (1u << 4)
#define PLAN_CONCEPT_RUNTIME (1u << 5)

static yyjson_mut_val *mut_str(yyjson_mut_doc *doc, const char *s) {
  return yyjson_mut_str(doc, s ? s : "");
}

static int plan_snapshot_ignore(const char *name) {
  static const char *ignored[] = {
      ".git", ".neo", ".worktrees", ".superpowers", ".DS_Store", "node_modules",
      "build", "dist", "coverage", "target", ".next", ".cache", "__pycache__", NULL};
  int i;
  for (i = 0; ignored[i]; i++) if (strcmp(name, ignored[i]) == 0) return 1;
  return 0;
}

static int plan_snapshot_scandir_filter(const struct dirent *entry) {
  if (!entry || !entry->d_name[0]) return 0;
  if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) return 0;
  return !plan_snapshot_ignore(entry->d_name);
}

static int plan_word_char(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static char *plan_lower_dup(const char *s);

static void plan_snapshot_extract_words(plan_snapshot_t *snapshot, const char *task) {
  const char *p = task ? task : "";
  while (*p && snapshot->word_count < 8) {
    const char *start;
    size_t n;
    while (*p && !plan_word_char((unsigned char)*p)) p++;
    if (!*p) break;
    start = p;
    while (*p && plan_word_char((unsigned char)*p)) p++;
    n = (size_t)(p - start);
    if (n < 3) continue;
    if (n >= sizeof(snapshot->words[0])) n = sizeof(snapshot->words[0]) - 1;
    {
      size_t i;
      for (i = 0; i < n; i++)
        snapshot->words[snapshot->word_count][i] = (char)tolower((unsigned char)start[i]);
      snapshot->words[snapshot->word_count][n] = '\0';
      snapshot->word_count++;
    }
  }
  {
    char *lower = plan_lower_dup(task ? task : "");
    if (lower) {
      if (strstr(lower, "桌面") || strstr(lower, "实体") || strstr(lower, "desktop") ||
          strstr(lower, "entity") || strstr(lower, "entities")) snapshot->concepts |= PLAN_CONCEPT_ENTITY;
      if (strstr(lower, "计划") || strstr(lower, "planner") || strstr(lower, "plan contract"))
        snapshot->concepts |= PLAN_CONCEPT_PLANNER;
      if (strstr(lower, "dag") || strstr(lower, "编排") || strstr(lower, "子图") ||
          strstr(lower, "执行器") || strstr(lower, "节点") || strstr(lower, "node"))
        snapshot->concepts |= PLAN_CONCEPT_DAG;
      if (strstr(lower, "事件") || strstr(lower, "event") || strstr(lower, "预算") || strstr(lower, "budget"))
        snapshot->concepts |= PLAN_CONCEPT_EVENTS;
      if (strstr(lower, "测试") || strstr(lower, "test") || strstr(lower, "回归") || strstr(lower, "verify"))
        snapshot->concepts |= PLAN_CONCEPT_TESTS;
      if (strstr(lower, "调度") || strstr(lower, "scheduler") || strstr(lower, "daemon") ||
          strstr(lower, "恢复") || strstr(lower, "resume") || strstr(lower, "触发") || strstr(lower, "trigger") ||
          strstr(lower, "监听") || strstr(lower, "watch")) snapshot->concepts |= PLAN_CONCEPT_RUNTIME;
      free(lower);
    }
  }
}

static int plan_snapshot_marker(const char *path) {
  static const char *markers[] = {
      "Makefile", "CMakeLists.txt", "package.json", "Cargo.toml", "go.mod",
      "pyproject.toml", "requirements.txt", "README.md", "AGENTS.md", ".gitignore", NULL};
  const char *base = strrchr(path, '/');
  int i;
  base = base ? base + 1 : path;
  for (i = 0; markers[i]; i++) if (strcmp(base, markers[i]) == 0) return 1;
  return 0;
}

static char *plan_lower_dup(const char *s) {
  char *out;
  size_t n, i;
  if (!s) return NULL;
  n = strlen(s);
  out = malloc(n + 1);
  if (!out) return NULL;
  for (i = 0; i < n; i++) out[i] = (char)tolower((unsigned char)s[i]);
  out[n] = '\0';
  return out;
}

static int plan_snapshot_score(plan_snapshot_t *snapshot, const char *path, int depth) {
  char *lower = plan_lower_dup(path);
  int score = 50 - depth * 8;
  int i;
  if (!lower) return 0;
  if (plan_snapshot_marker(path)) score += 90;
  if (strstr(lower, "test") || strstr(lower, "spec")) score += 45;
  if (strncmp(lower, "src/", 4) == 0 || strstr(lower, "/src/")) score += 35;
  if (strstr(lower, "config") || strstr(lower, "schema")) score += 18;
  if (strstr(lower, ".md") || strstr(lower, ".c") || strstr(lower, ".h") ||
      strstr(lower, ".js") || strstr(lower, ".ts") || strstr(lower, ".py") ||
      strstr(lower, ".go") || strstr(lower, ".rs") || strstr(lower, ".json5")) score += 12;
  for (i = 0; i < snapshot->word_count; i++)
    if (strstr(lower, snapshot->words[i])) score += 55;
  if ((snapshot->concepts & PLAN_CONCEPT_ENTITY) &&
      (strstr(lower, "desktop/") || strstr(lower, "entities."))) score += 260;
  if ((snapshot->concepts & PLAN_CONCEPT_PLANNER) && strstr(lower, "src/dag/plan.c")) score += 320;
  if ((snapshot->concepts & PLAN_CONCEPT_DAG) && strstr(lower, "src/dag/dag.c")) score += 280;
  if ((snapshot->concepts & PLAN_CONCEPT_EVENTS) && strstr(lower, "neo_events.c")) score += 250;
  if ((snapshot->concepts & PLAN_CONCEPT_TESTS) && strncmp(lower, "tests/", 6) == 0) score += 90;
  if ((snapshot->concepts & PLAN_CONCEPT_RUNTIME) &&
      (strstr(lower, "daemon.c") || strstr(lower, "desktop/entities.js"))) score += 220;
  free(lower);
  return score;
}

static int plan_snapshot_task_match(plan_snapshot_t *snapshot, const char *path) {
  char *lower = plan_lower_dup(path);
  int i, matched = 0;
  if (!lower) return 0;
  for (i = 0; i < snapshot->word_count; i++) {
    if (strstr(lower, snapshot->words[i])) { matched = 1; break; }
  }
  if ((snapshot->concepts & PLAN_CONCEPT_ENTITY) &&
      (strstr(lower, "desktop/") || strstr(lower, "entities."))) matched = 1;
  if ((snapshot->concepts & PLAN_CONCEPT_PLANNER) && strstr(lower, "src/dag/plan.c")) matched = 1;
  if ((snapshot->concepts & PLAN_CONCEPT_DAG) && strstr(lower, "src/dag/dag.c")) matched = 1;
  if ((snapshot->concepts & PLAN_CONCEPT_EVENTS) && strstr(lower, "neo_events.c")) matched = 1;
  if ((snapshot->concepts & PLAN_CONCEPT_TESTS) && strncmp(lower, "tests/", 6) == 0) matched = 1;
  if ((snapshot->concepts & PLAN_CONCEPT_RUNTIME) &&
      (strstr(lower, "daemon.c") || strstr(lower, "desktop/entities.js"))) matched = 1;
  free(lower);
  return matched;
}

static void plan_snapshot_add(plan_snapshot_t *snapshot, const char *path, int depth) {
  char *copy;
  if (snapshot->count >= PLAN_SNAPSHOT_MAX_ENTRIES) return;
  if (snapshot->count == snapshot->cap) {
    int next = snapshot->cap ? snapshot->cap * 2 : 128;
    plan_snapshot_entry_t *items = realloc(snapshot->items, (size_t)next * sizeof(*items));
    if (!items) return;
    snapshot->items = items;
    snapshot->cap = next;
  }
  copy = strdup(path);
  if (!copy) return;
  snapshot->items[snapshot->count].path = copy;
  snapshot->items[snapshot->count].score = plan_snapshot_score(snapshot, path, depth);
  snapshot->count++;
}

static void plan_snapshot_walk(plan_snapshot_t *snapshot, const char *dir,
                               const char *relative, int depth) {
  struct dirent **entries = NULL;
  int n, i;
  if (depth > PLAN_SNAPSHOT_MAX_DEPTH || snapshot->discovered >= PLAN_SNAPSHOT_MAX_ENTRIES) return;
  n = scandir(dir, &entries, plan_snapshot_scandir_filter, alphasort);
  if (n < 0) return;
  for (i = 0; i < n && snapshot->discovered < PLAN_SNAPSHOT_MAX_ENTRIES; i++) {
    char full[4096], rel[2048];
    struct stat st;
    int ok = 1;
    const char *name = entries[i]->d_name;
    const unsigned char *p;
    for (p = (const unsigned char *)name; *p; p++) if (*p < 0x20) ok = 0;
    if (!ok) { free(entries[i]); continue; }
    if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full) ||
        snprintf(rel, sizeof(rel), "%s%s%s", relative && relative[0] ? relative : "",
                 relative && relative[0] ? "/" : "", name) >= (int)sizeof(rel)) {
      free(entries[i]);
      continue;
    }
    if (lstat(full, &st) == 0) {
      if (S_ISLNK(st.st_mode)) {
        /* 快照不跟随符号链接，避免把仓库外目录纳入规划上下文。 */
      } else if (S_ISDIR(st.st_mode)) {
        plan_snapshot_walk(snapshot, full, rel, depth + 1);
      } else if (S_ISREG(st.st_mode)) {
        snapshot->discovered++;
        plan_snapshot_add(snapshot, rel, depth);
      }
    }
    free(entries[i]);
  }
  free(entries);
}

static int plan_snapshot_compare(const void *a, const void *b) {
  const plan_snapshot_entry_t *ea = a, *eb = b;
  if (ea->score != eb->score) return eb->score - ea->score;
  return strcmp(ea->path, eb->path);
}

static void plan_snapshot_free(plan_snapshot_t *snapshot) {
  int i;
  for (i = 0; i < snapshot->count; i++) free(snapshot->items[i].path);
  free(snapshot->items);
  memset(snapshot, 0, sizeof(*snapshot));
}

static int plan_append(char *buf, size_t cap, size_t *used, const char *text) {
  size_t n;
  if (!buf || !used || !text || *used >= cap) return 0;
  n = strlen(text);
  if (*used + n >= cap) n = cap - *used - 1;
  memcpy(buf + *used, text, n);
  *used += n;
  buf[*used] = '\0';
  return n > 0;
}

char *plan_build_workspace_snapshot(const agent_config_t *conf, const char *task, size_t max_chars) {
  plan_snapshot_t snapshot;
  char root[2048] = ".";
  char cwd[2048] = "";
  char branch[256] = "";
  char *out;
  size_t used = 0;
  int i, shown = 0;
  if (max_chars < 512) max_chars = 512;
  if (max_chars > 24000) max_chars = 24000;
  memset(&snapshot, 0, sizeof(snapshot));
  plan_snapshot_extract_words(&snapshot, task);
  if (conf && conf->tools.root && conf->tools.root[0]) snprintf(root, sizeof(root), "%s", conf->tools.root);
  if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
  {
    char head[4096], line[512];
    FILE *f;
    snprintf(head, sizeof(head), "%s/.git/HEAD", cwd);
    f = fopen(head, "r");
    if (f) {
      if (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (strncmp(line, "ref: refs/heads/", 16) == 0) snprintf(branch, sizeof(branch), "%s", line + 16);
        else if (line[0]) snprintf(branch, sizeof(branch), "%s", line);
      }
      fclose(f);
    }
  }
  plan_snapshot_walk(&snapshot, root, "", 0);
  qsort(snapshot.items, (size_t)snapshot.count, sizeof(snapshot.items[0]), plan_snapshot_compare);
  out = malloc(max_chars + 1);
  if (!out) {
    plan_snapshot_free(&snapshot);
    return NULL;
  }
  out[0] = '\0';
  {
    char line[2048];
    snprintf(line, sizeof(line), "workspace_root: %s\ncwd: %s\ngit_branch: %s\nobserved_files: %d\n",
             root, cwd, branch[0] ? branch : "(not git or unknown)", snapshot.count);
    plan_append(out, max_chars, &used, line);
  }
  {
    int focused = 0;
    plan_append(out, max_chars, &used,
                "focus_paths (task-matched observed files to inspect or explicitly rule out):\n");
    for (i = 0; i < snapshot.count && focused < 8 && used + 96 < max_chars; i++) {
      char line[2048];
      if (snapshot.items[i].score < 125 || !plan_snapshot_task_match(&snapshot, snapshot.items[i].path)) continue;
      snprintf(line, sizeof(line), "- %s\n", snapshot.items[i].path);
      if (used + strlen(line) >= max_chars) break;
      plan_append(out, max_chars, &used, line);
      focused++;
    }
    if (!focused) plan_append(out, max_chars, &used, "- (none matched strongly; inspect candidate paths)\n");
  }
  plan_append(out, max_chars, &used, "candidate_paths (ranked read-only facts; files are not loaded):\n");
  for (i = 0; i < snapshot.count && used + 96 < max_chars; i++) {
    char line[2048];
    snprintf(line, sizeof(line), "- %s\n", snapshot.items[i].path);
    if (used + strlen(line) >= max_chars) break;
    plan_append(out, max_chars, &used, line);
    shown++;
  }
  if (shown < snapshot.count) {
    char more[128];
    snprintf(more, sizeof(more), "… %d more paths omitted\n", snapshot.count - shown);
    plan_append(out, max_chars, &used, more);
  }
  plan_snapshot_free(&snapshot);
  return out;
}

/* 名称是否在能力矩阵中（builtin / command / MCP），用于纠正模型把 tool 名写进 use 的情况。 */
static int plan_name_is_capability(const agent_config_t *conf, const char *name) {
  capability_matrix_t mx;
  const cap_row_t *row;
  int ok = 0;
  if (!conf || !name || !name[0] || !conf->tools.enabled) return 0;
  capability_matrix_init(&mx);
  if (capability_matrix_build_from_config(&mx, conf) != 0) {
    capability_matrix_free(&mx);
    return 0;
  }
  row = capability_matrix_find(&mx, name);
  ok = row != NULL;
  capability_matrix_free(&mx);
  return ok;
}

/* 把误放入 use 的能力名降级成单图多 tool 步，供 materialize / 执行。调用方 free。 */
char *plan_dags_json_for_tools(char **names, int n) {
  yyjson_mut_doc *doc;
  yyjson_mut_val *root, *wfs, *wf, *steps, *st, *deps;
  char *out;
  int i;
  char idbuf[32];
  if (!names || n < 1) return NULL;
  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  wfs = yyjson_mut_arr(doc);
  yyjson_mut_obj_add_val(doc, root, "dags", wfs);
  wf = yyjson_mut_obj(doc);
  yyjson_mut_arr_add_val(wfs, wf);
  yyjson_mut_obj_add_strcpy(doc, wf, "name", "adhoc_tools");
  yyjson_mut_obj_add_strcpy(doc, wf, "description", "Ad-hoc tool steps synthesized from capability names");
  steps = yyjson_mut_arr(doc);
  yyjson_mut_obj_add_val(doc, wf, "steps", steps);
  for (i = 0; i < n; i++) {
    st = yyjson_mut_obj(doc);
    yyjson_mut_arr_add_val(steps, st);
    snprintf(idbuf, sizeof(idbuf), "t%d", i);
    yyjson_mut_obj_add_strcpy(doc, st, "id", idbuf);
    yyjson_mut_obj_add_strcpy(doc, st, "type", "tool");
    yyjson_mut_obj_add_strcpy(doc, st, "tool", names[i] ? names[i] : "");
    yyjson_mut_obj_add_val(doc, st, "args", yyjson_mut_obj(doc));
    if (i > 0) {
      char prev[32];
      snprintf(prev, sizeof(prev), "t%d", i - 1);
      deps = yyjson_mut_arr(doc);
      yyjson_mut_arr_add_strcpy(doc, deps, prev);
      yyjson_mut_obj_add_val(doc, st, "depends_on", deps);
    }
  }
  out = yyjson_mut_write(doc, 0, NULL);
  yyjson_mut_doc_free(doc);
  return out;
}

/* 未知 use 提示用的 catalog 短名单；控制长度避免刷屏。 */
char *plan_format_catalog_hint(const agent_config_t *conf, int max_names, size_t max_chars) {
  char *buf;
  size_t used = 0;
  int i, n_listed = 0;
  int truncated = 0;
  if (max_names < 1) max_names = 1;
  if (max_chars < 8) max_chars = 8;
  buf = malloc(max_chars + 1);
  if (!buf) return NULL;
  buf[0] = '\0';
  if (!conf || conf->dag_count < 1) {
    snprintf(buf, max_chars + 1, "(none)");
    return buf;
  }
  for (i = 0; i < conf->dag_count; i++) {
    const char *nm = conf->dags[i].name;
    size_t nlen;
    if (!nm || !nm[0]) continue;
    if (n_listed >= max_names) {
      truncated = 1;
      break;
    }
    nlen = strlen(nm);
    /* ", " + name + 可能的 "..." */
    if (used > 0 && used + 2 + nlen + 4 > max_chars) {
      truncated = 1;
      break;
    }
    if (used == 0 && nlen + 4 > max_chars) {
      truncated = 1;
      break;
    }
    if (used > 0) {
      buf[used++] = ',';
      buf[used++] = ' ';
      buf[used] = '\0';
    }
    if (used + nlen > max_chars) {
      truncated = 1;
      break;
    }
    memcpy(buf + used, nm, nlen);
    used += nlen;
    buf[used] = '\0';
    n_listed++;
  }
  if (n_listed == 0) {
    snprintf(buf, max_chars + 1, "(none)");
    return buf;
  }
  if (truncated && used + 3 <= max_chars) {
    memcpy(buf + used, "...", 3);
    used += 3;
    buf[used] = '\0';
  }
  return buf;
}

int plan_report_unknown_use_names(const agent_config_t *conf, const char *cmd,
                                  char *const *use_names, int use_n) {
  int i, n_bad = 0;
  char *hint;
  const char *c = (cmd && cmd[0]) ? cmd : "plan";
  if (!use_names || use_n < 1) return 0;
  for (i = 0; i < use_n; i++) {
    const char *nm = use_names[i];
    if (!nm || !nm[0]) continue;
    if (config_find_dag(conf, nm)) continue;
    if (plan_name_is_capability(conf, nm)) continue;
    fprintf(stderr,
            "neo %s: unknown use '%s' (not a catalog DAG or Capability Matrix name; "
            "use a catalog name in \"use\", or invent type:tool steps)\n",
            c, nm);
    n_bad++;
  }
  if (n_bad < 1) return 0;
  hint = plan_format_catalog_hint(conf, 16, 240);
  if (hint) {
    fprintf(stderr, "neo %s: available catalog DAGs: %s\n", c, hint);
    free(hint);
  }
  return n_bad;
}

static int plan_validate_catalog_inputs(const agent_config_t *conf, char *const *names, int n,
                                        const char *task, char *reason, size_t reason_sz) {
  static const char *input_keys[] = {"path", "query", NULL};
  int i, j, key;
  if (!conf || !names || !task) return 0;
  for (i = 0; i < n; i++) {
    const dag_t *dag = config_find_dag(conf, names[i]);
    if (!dag) continue;
    for (j = 0; j < dag->step_count; j++) {
      const dag_step_t *step = &dag->steps[j];
      yyjson_doc *doc;
      yyjson_val *args;
      if (!step->args_json || !step->args_json[0]) continue;
      doc = yyjson_read(step->args_json, strlen(step->args_json), YYJSON_READ_JSON5);
      if (!doc) continue;
      args = yyjson_doc_get_root(doc);
      for (key = 0; input_keys[key]; key++) {
        yyjson_val *v = yyjson_is_obj(args) ? yyjson_obj_get(args, input_keys[key]) : NULL;
        const char *value = yyjson_is_str(v) ? yyjson_get_str(v) : "";
        if (!value || !value[0] || strcmp(value, ".") == 0 || strstr(value, "{{")) continue;
        if (!strstr(task, value)) {
          snprintf(reason, reason_sz,
                   "catalog DAG '%s' step '%s' hard-codes %s '%s', which is not the requested input; choose an exact DAG or invent a plan",
                   names[i], step->id ? step->id : "?", input_keys[key], value);
          yyjson_doc_free(doc);
          return -1;
        }
      }
      yyjson_doc_free(doc);
    }
  }
  return 0;
}

int plan_extract_dags_json(const char *llm_text, char **out_json) {
  const char *p, *start = NULL, *end = NULL;
  char *slice = NULL;
  size_t len;
  yyjson_doc *doc = NULL;
  yyjson_val *root, *wfs;
  char *written = NULL;
  size_t wlen = 0;

  if (out_json) *out_json = NULL;
  if (!llm_text || !out_json) return -1;

  p = strstr(llm_text, "```json5");
  if (!p) p = strstr(llm_text, "```json");
  if (!p) p = strstr(llm_text, "```JSON");
  if (!p) p = strstr(llm_text, "```");
  if (p) {
    p = strchr(p + 3, '\n');
    if (p) {
      start = p + 1;
      end = strstr(start, "```");
    }
  }
  if (start && end && end > start) {
    len = (size_t)(end - start);
    slice = malloc(len + 1);
    if (!slice) return -1;
    memcpy(slice, start, len);
    slice[len] = '\0';
  } else {
    start = strchr(llm_text, '{');
    if (!start) return -1;
    slice = strdup(start);
    if (!slice) return -1;
  }

  doc = yyjson_read(slice, strlen(slice), YYJSON_READ_JSON5);
  free(slice);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  wfs = yyjson_obj_get(root, "dags");
  if (!yyjson_is_arr(wfs)) {
    yyjson_doc_free(doc);
    return -1;
  }

  {
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *mroot, *mwfs, *mplan = NULL;
    yyjson_val *plan = yyjson_obj_get(root, "plan");
    if (!mdoc) {
      yyjson_doc_free(doc);
      return -1;
    }
    mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);
    mwfs = yyjson_val_mut_copy(mdoc, wfs);
    if (!mwfs || !yyjson_mut_obj_add_val(mdoc, mroot, "dags", mwfs)) {
      yyjson_mut_doc_free(mdoc);
      yyjson_doc_free(doc);
      return -1;
    }
    if (yyjson_is_obj(plan)) {
      mplan = yyjson_val_mut_copy(mdoc, plan);
      if (!mplan) {
        yyjson_mut_doc_free(mdoc);
        yyjson_doc_free(doc);
        return -1;
      }
      if (!yyjson_mut_obj_get(mplan, "schema_version"))
        yyjson_mut_obj_add_int(mdoc, mplan, "schema_version", 1);
      if (!yyjson_mut_obj_get(mplan, "prompt_version"))
        yyjson_mut_obj_add_strcpy(mdoc, mplan, "prompt_version", "goal-driven-v1");
      if (!yyjson_mut_obj_get(mplan, "plan_id")) {
        char id[96];
        snprintf(id, sizeof(id), "plan-%ld-%ld", (long)time(NULL), (long)getpid());
        yyjson_mut_obj_add_strcpy(mdoc, mplan, "plan_id", id);
      }
      if (!yyjson_mut_obj_get(mplan, "parent_plan_id"))
        yyjson_mut_obj_add_null(mdoc, mplan, "parent_plan_id");
      if (!yyjson_mut_obj_add_val(mdoc, mroot, "plan", mplan)) {
        yyjson_mut_doc_free(mdoc);
        yyjson_doc_free(doc);
        return -1;
      }
    }
    written = yyjson_mut_write(mdoc, YYJSON_WRITE_PRETTY, &wlen);
    yyjson_mut_doc_free(mdoc);
  }
  yyjson_doc_free(doc);
  if (!written) return -1;
  *out_json = written;
  return 0;
}

static void plan_contract_error(char **out_error, const char *message) {
  if (out_error) *out_error = strdup(message ? message : "invalid plan contract");
}

static int plan_deps_contains(yyjson_val *deps, const char *id, size_t id_len) {
  size_t i, max;
  yyjson_val *dep;
  if (!yyjson_is_arr(deps)) return 0;
  yyjson_arr_foreach(deps, i, max, dep) {
    if (yyjson_is_str(dep) && yyjson_get_len(dep) == id_len &&
        strncmp(yyjson_get_str(dep), id, id_len) == 0) return 1;
  }
  return 0;
}

/* 防止合法 JSON 产生断开的语义图：模板明确引用某节点时，depends_on 必须声明该节点。 */
static int plan_validate_step_references(yyjson_val *steps, char *error, size_t error_sz) {
  size_t index, count;
  yyjson_val *step;
  int has_explicit_topology = 0;
  if (yyjson_arr_size(steps) > 1) {
    yyjson_arr_foreach(steps, index, count, step) {
      yyjson_val *deps = yyjson_is_obj(step) ? yyjson_obj_get(step, "depends_on") : NULL;
      yyjson_val *type = yyjson_is_obj(step) ? yyjson_obj_get(step, "type") : NULL;
      if ((yyjson_is_arr(deps) && yyjson_arr_size(deps) > 0) ||
          (yyjson_is_str(type) && strcmp(yyjson_get_str(type), "route") == 0)) {
        has_explicit_topology = 1;
        break;
      }
    }
    if (!has_explicit_topology) {
      snprintf(error, error_sz,
               "multi-step plan must declare at least one explicit depends_on or route; implicit config order is not a DAG topology");
      return -1;
    }
  }
  yyjson_arr_foreach(steps, index, count, step) {
    char *raw;
    size_t raw_len = 0;
    const char *p;
    const char *step_id;
    yyjson_val *deps;
    if (!yyjson_is_obj(step)) continue;
    step_id = yyjson_get_str(yyjson_obj_get(step, "id"));
    deps = yyjson_obj_get(step, "depends_on");
    raw = yyjson_val_write(step, YYJSON_WRITE_NOFLAG, &raw_len);
    if (!raw) continue;
    p = raw;
    while ((p = strstr(p, "{{")) != NULL) {
      const char *ref;
      size_t n = 0;
      p += 2;
      while (*p == ' ' || *p == '\t') p++;
      if (strncmp(p, "steps.", 6) == 0) {
        ref = p + 6;
        while (isalnum((unsigned char)ref[n]) || ref[n] == '_' || ref[n] == '-') n++;
        if (n > 0 && (!step_id || strlen(step_id) != n || strncmp(step_id, ref, n) != 0) &&
            !plan_deps_contains(deps, ref, n)) {
          snprintf(error, error_sz,
                   "step '%s' references {{steps.%.*s}} but does not list it in depends_on",
                   step_id ? step_id : "?", (int)n, ref);
          free(raw);
          return -1;
        }
      } else if (strncmp(p, "prev", 4) == 0) {
        int has_dep = yyjson_is_arr(deps) && yyjson_arr_size(deps) > 0;
        if (!has_dep) {
          snprintf(error, error_sz,
                   "step '%s' references {{prev}} but has no depends_on", step_id ? step_id : "?");
          free(raw);
          return -1;
        }
      }
    }
    free(raw);
  }
  return 0;
}

int plan_validate_contract(const char *dags_json, int step_limit, char **out_error) {
  yyjson_doc *doc;
  yyjson_val *root, *plan, *v, *steps, *budget;
  size_t idx, max;
  yyjson_val *item;
  long max_steps = 0;
  if (out_error) *out_error = NULL;
  if (!dags_json) {
    plan_contract_error(out_error, "plan JSON is empty");
    return -1;
  }
  if (step_limit < 1) step_limit = PLAN_DEFAULT_TARGET_STEPS;
  if (step_limit > PLAN_MAX_TARGET_STEPS) step_limit = PLAN_MAX_TARGET_STEPS;
  doc = yyjson_read(dags_json, strlen(dags_json), YYJSON_READ_JSON5);
  if (!doc) {
    plan_contract_error(out_error, "plan is not valid JSON5");
    return -1;
  }
  root = yyjson_doc_get_root(doc);
  plan = yyjson_is_obj(root) ? yyjson_obj_get(root, "plan") : NULL;
  if (!yyjson_is_obj(plan)) {
    plan_contract_error(out_error, "invented plan must contain a plan contract with objective, acceptance, and budget");
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(plan, "objective");
  if (!yyjson_is_str(v) || !yyjson_get_str(v) || !yyjson_get_str(v)[0]) {
    plan_contract_error(out_error, "plan.objective must be a non-empty string");
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(plan, "acceptance");
  if (!yyjson_is_arr(v) || yyjson_arr_size(v) < 1) {
    plan_contract_error(out_error, "plan.acceptance must contain at least one observable check");
    yyjson_doc_free(doc);
    return -1;
  }
  yyjson_arr_foreach(v, idx, max, item) {
    if (!yyjson_is_str(item) || !yyjson_get_str(item)[0]) {
      plan_contract_error(out_error, "plan.acceptance entries must be non-empty strings");
      yyjson_doc_free(doc);
      return -1;
    }
  }
  budget = yyjson_obj_get(plan, "budget");
  v = yyjson_is_obj(budget) ? yyjson_obj_get(budget, "max_steps") : NULL;
  if (yyjson_is_int(v) || yyjson_is_uint(v)) max_steps = (long)yyjson_get_sint(v);
  if (max_steps < 1 || max_steps > step_limit) {
    char message[160];
    snprintf(message, sizeof(message), "plan.budget.max_steps must be within 1..%d", step_limit);
    plan_contract_error(out_error, message);
    yyjson_doc_free(doc);
    return -1;
  }
  steps = yyjson_obj_get(root, "dags");
  if (!yyjson_is_arr(steps) || yyjson_arr_size(steps) < 1) {
    plan_contract_error(out_error, "plan.dags must contain at least one DAG");
    yyjson_doc_free(doc);
    return -1;
  }
  {
    yyjson_val *dag;
    size_t dag_idx, dag_max, total_steps = 0;
    yyjson_arr_foreach(steps, dag_idx, dag_max, dag) {
      yyjson_val *arr = yyjson_is_obj(dag) ? yyjson_obj_get(dag, "steps") : NULL;
      if (!yyjson_is_arr(arr) || yyjson_arr_size(arr) < 1) {
        plan_contract_error(out_error, "every planned DAG must contain at least one step");
        yyjson_doc_free(doc);
        return -1;
      }
      {
        char reference_error[320];
        reference_error[0] = '\0';
        if (plan_validate_step_references(arr, reference_error, sizeof(reference_error)) != 0) {
          plan_contract_error(out_error, reference_error);
          yyjson_doc_free(doc);
          return -1;
        }
      }
      total_steps += yyjson_arr_size(arr);
    }
    if ((long)total_steps > max_steps) {
      char message[192];
      snprintf(message, sizeof(message), "planned DAGs total %zu steps but budget.max_steps is %ld",
               total_steps, max_steps);
      plan_contract_error(out_error, message);
      yyjson_doc_free(doc);
      return -1;
    }
  }
  yyjson_doc_free(doc);
  return 0;
}

static int slice_json_object(const char *llm_text, char **out_slice) {
  const char *p, *start = NULL, *end = NULL;
  char *slice = NULL;
  size_t len;
  if (out_slice) *out_slice = NULL;
  if (!llm_text || !out_slice) return -1;
  p = strstr(llm_text, "```json5");
  if (!p) p = strstr(llm_text, "```json");
  if (!p) p = strstr(llm_text, "```JSON");
  if (!p) p = strstr(llm_text, "```");
  if (p) {
    p = strchr(p + 3, '\n');
    if (p) {
      start = p + 1;
      end = strstr(start, "```");
    }
  }
  if (start && end && end > start) {
    len = (size_t)(end - start);
    slice = malloc(len + 1);
    if (!slice) return -1;
    memcpy(slice, start, len);
    slice[len] = '\0';
  } else {
    start = strchr(llm_text, '{');
    if (!start) return -1;
    slice = strdup(start);
    if (!slice) return -1;
  }
  *out_slice = slice;
  return 0;
}

static int plan_validate_selection_contract(const char *llm_text, const agent_config_t *conf,
                                            char *const *names, int n, int step_limit,
                                            char **out_error) {
  char *slice = NULL;
  yyjson_doc *doc;
  yyjson_val *root, *plan, *v, *budget;
  long max_steps = 0, selected_steps = 0;
  int i;
  if (out_error) *out_error = NULL;
  if (slice_json_object(llm_text, &slice) != 0)
    return -1;
  doc = yyjson_read(slice, strlen(slice), YYJSON_READ_JSON5);
  free(slice);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  plan = yyjson_is_obj(root) ? yyjson_obj_get(root, "plan") : NULL;
  if (!yyjson_is_obj(plan)) {
    plan_contract_error(out_error, "catalog selection must include a plan contract with objective, acceptance, and budget");
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(plan, "objective");
  if (!yyjson_is_str(v) || !yyjson_get_str(v)[0]) {
    plan_contract_error(out_error, "plan.objective must be a non-empty string");
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(plan, "acceptance");
  if (!yyjson_is_arr(v) || yyjson_arr_size(v) < 1) {
    plan_contract_error(out_error, "plan.acceptance must contain at least one observable check");
    yyjson_doc_free(doc);
    return -1;
  }
  budget = yyjson_obj_get(plan, "budget");
  v = yyjson_is_obj(budget) ? yyjson_obj_get(budget, "max_steps") : NULL;
  if (yyjson_is_int(v) || yyjson_is_uint(v)) max_steps = (long)yyjson_get_sint(v);
  for (i = 0; i < n; i++) {
    const dag_t *dag = config_find_dag(conf, names[i]);
    if (dag) selected_steps += dag->step_count;
  }
  if (max_steps < 1 || max_steps > step_limit || selected_steps > max_steps) {
    char message[224];
    snprintf(message, sizeof(message),
             "catalog plan budget.max_steps must be within %ld..%d for selected DAGs",
             selected_steps > 0 ? selected_steps : 1, step_limit);
    plan_contract_error(out_error, message);
    yyjson_doc_free(doc);
    return -1;
  }
  yyjson_doc_free(doc);
  return 0;
}

static char *plan_selection_json_with_contract(const char *llm_text, char *const *names, int n) {
  char *slice = NULL, *written = NULL;
  yyjson_doc *doc = NULL;
  yyjson_mut_doc *mdoc = NULL;
  yyjson_val *root, *plan;
  yyjson_mut_val *mroot, *mplan, *muse;
  int i;
  if (slice_json_object(llm_text, &slice) != 0) return NULL;
  doc = yyjson_read(slice, strlen(slice), YYJSON_READ_JSON5);
  free(slice);
  if (!doc) return NULL;
  root = yyjson_doc_get_root(doc);
  plan = yyjson_is_obj(root) ? yyjson_obj_get(root, "plan") : NULL;
  if (!yyjson_is_obj(plan)) {
    yyjson_doc_free(doc);
    return NULL;
  }
  mdoc = yyjson_mut_doc_new(NULL);
  if (!mdoc) {
    yyjson_doc_free(doc);
    return NULL;
  }
  mroot = yyjson_mut_obj(mdoc);
  yyjson_mut_doc_set_root(mdoc, mroot);
  mplan = yyjson_val_mut_copy(mdoc, plan);
  muse = yyjson_mut_arr(mdoc);
  if (!mplan || !muse) goto done;
  if (!yyjson_mut_obj_get(mplan, "schema_version"))
    yyjson_mut_obj_add_int(mdoc, mplan, "schema_version", 1);
  if (!yyjson_mut_obj_get(mplan, "prompt_version"))
    yyjson_mut_obj_add_strcpy(mdoc, mplan, "prompt_version", "goal-driven-v1");
  if (!yyjson_mut_obj_get(mplan, "plan_id")) {
    char id[96];
    snprintf(id, sizeof(id), "plan-%ld-%ld", (long)time(NULL), (long)getpid());
    yyjson_mut_obj_add_strcpy(mdoc, mplan, "plan_id", id);
  }
  if (!yyjson_mut_obj_get(mplan, "parent_plan_id"))
    yyjson_mut_obj_add_null(mdoc, mplan, "parent_plan_id");
  for (i = 0; i < n; i++) yyjson_mut_arr_add_strcpy(mdoc, muse, names[i]);
  yyjson_mut_obj_add_val(mdoc, mroot, "plan", mplan);
  yyjson_mut_obj_add_val(mdoc, mroot, "use", muse);
  written = yyjson_mut_write(mdoc, YYJSON_WRITE_PRETTY, NULL);
done:
  yyjson_mut_doc_free(mdoc);
  yyjson_doc_free(doc);
  return written;
}

static int plan_validate_focus_coverage(const char *dags_json, const char *user_context,
                                        char **out_error) {
  const char *start, *end, *p;
  char missing[512] = {0};
  int missing_n = 0;
  yyjson_doc *doc;
  yyjson_val *root, *dags, *dag;
  size_t di, dmax, total_steps = 0;
  if (out_error) *out_error = NULL;
  if (!dags_json || !user_context) return 0;
  doc = yyjson_read(dags_json, strlen(dags_json), YYJSON_READ_JSON5);
  root = doc ? yyjson_doc_get_root(doc) : NULL;
  dags = yyjson_is_obj(root) ? yyjson_obj_get(root, "dags") : NULL;
  if (yyjson_is_arr(dags)) {
    yyjson_arr_foreach(dags, di, dmax, dag) {
      yyjson_val *steps = yyjson_is_obj(dag) ? yyjson_obj_get(dag, "steps") : NULL;
      if (yyjson_is_arr(steps)) total_steps += yyjson_arr_size(steps);
    }
  }
  if (doc) yyjson_doc_free(doc);
  /* One-shot knowledge plans do not need repository path grounding. */
  if (total_steps <= 1) return 0;
  start = strstr(user_context, "focus_paths (");
  end = start ? strstr(start, "candidate_paths (") : NULL;
  if (!start || !end) return 0;
  p = strchr(start, '\n');
  while (p && p < end) {
    const char *line = p + 1;
    const char *nl = strchr(line, '\n');
    char path[512];
    size_t n;
    if (!nl || nl > end) break;
    if (nl - line < 3 || line[0] != '-' || line[1] != ' ') { p = nl; continue; }
    n = (size_t)(nl - line - 2);
    if (n > 0 && n < sizeof(path)) {
      memcpy(path, line + 2, n);
      path[n] = '\0';
      if (path[0] != '(' && !strstr(dags_json, path)) {
        size_t used = strlen(missing);
        if (used + n + 3 < sizeof(missing)) {
          if (used) missing[used++] = ',';
          missing[used++] = ' ';
          memcpy(missing + used, path, n);
          missing[used + n] = '\0';
        }
        missing_n++;
      }
    }
    p = nl;
  }
  if (missing_n > 0) {
    if (out_error) {
      char message[768];
      snprintf(message, sizeof(message),
               "plan omits %d task-matched workspace path(s): %s; add concrete inspect steps or explicitly rule them out",
               missing_n, missing);
      *out_error = strdup(message);
    }
    return -1;
  }
  return 0;
}

void plan_free_use(char **names, int n) {
  int i;
  if (!names) return;
  for (i = 0; i < n; i++) free(names[i]);
  free(names);
}

int plan_extract_use(const char *llm_text, char ***out_names, int *out_n) {
  /* 解析选型短格式；与完整 dags 数组互斥优先（由 plan_run 先调本函数）。 */
  char *slice = NULL;
  yyjson_doc *doc = NULL;
  yyjson_val *root, *use;
  char **names = NULL;
  int n = 0;

  if (out_names) *out_names = NULL;
  if (out_n) *out_n = 0;
  if (!llm_text || !out_names || !out_n) return -1;
  if (slice_json_object(llm_text, &slice) != 0) return -1;
  doc = yyjson_read(slice, strlen(slice), YYJSON_READ_JSON5);
  free(slice);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  use = yyjson_obj_get(root, "use");
  if (yyjson_is_str(use) && yyjson_get_str(use) && yyjson_get_str(use)[0]) {
    names = calloc(1, sizeof(char *));
    if (!names) {
      yyjson_doc_free(doc);
      return -1;
    }
    names[0] = strdup(yyjson_get_str(use));
    if (!names[0]) {
      free(names);
      yyjson_doc_free(doc);
      return -1;
    }
    n = 1;
  } else if (yyjson_is_arr(use) && yyjson_arr_size(use) > 0) {
    size_t i, sz = yyjson_arr_size(use);
    names = calloc(sz, sizeof(char *));
    if (!names) {
      yyjson_doc_free(doc);
      return -1;
    }
    for (i = 0; i < sz; i++) {
      yyjson_val *el = yyjson_arr_get(use, i);
      if (!yyjson_is_str(el) || !yyjson_get_str(el)[0]) {
        plan_free_use(names, (int)i);
        yyjson_doc_free(doc);
        return -1;
      }
      names[i] = strdup(yyjson_get_str(el));
      if (!names[i]) {
        plan_free_use(names, (int)i);
        yyjson_doc_free(doc);
        return -1;
      }
    }
    n = (int)sz;
  } else {
    yyjson_doc_free(doc);
    return -1;
  }
  yyjson_doc_free(doc);
  *out_names = names;
  *out_n = n;
  return 0;
}

int plan_resolve_target_steps(const agent_config_t *conf, int cli_steps) {
  int n = cli_steps;
  if (n <= 0 && conf && conf->plan.target_steps > 0)
    n = conf->plan.target_steps;
  if (n <= 0) n = PLAN_DEFAULT_TARGET_STEPS;
  if (n < 1) n = 1;
  if (n > PLAN_MAX_TARGET_STEPS) n = PLAN_MAX_TARGET_STEPS;
  return n;
}

/* 环境变量优先：显式 0/1 覆盖配置；未设则读 plan.catalog_only（默认关，可现编）。 */
int plan_catalog_only_enabled(const agent_config_t *conf) {
  const char *e = getenv("NEO_PLAN_CATALOG_ONLY");
  if (e && e[0]) {
    if (e[0] == '0' || strcasecmp(e, "false") == 0 || strcasecmp(e, "no") == 0 ||
        strcasecmp(e, "off") == 0)
      return 0;
    if (e[0] == '1' || strcasecmp(e, "true") == 0 || strcasecmp(e, "yes") == 0 ||
        strcasecmp(e, "on") == 0)
      return 1;
  }
  return (conf && conf->plan.catalog_only) ? 1 : 0;
}

int plan_ensure_invent_allowed(const agent_config_t *conf, const char *cmd) {
  const char *c = (cmd && cmd[0]) ? cmd : "plan";
  if (!plan_catalog_only_enabled(conf)) return 0;
  fprintf(stderr,
          "neo %s: catalog-only mode — inventing dags JSON is disabled "
          "(set plan.catalog_only:false or unset NEO_PLAN_CATALOG_ONLY; "
          "emit {\"use\":[\"catalog_DAG_name\"]} only)\n",
          c);
  return -1;
}

char *plan_build_system_prompt(const agent_config_t *conf, int target_steps) {
  /* 拼 planner 提示：先 DAG catalog（鼓励 use），再知识/工程现编规则，再能力矩阵名单。 */
  size_t cap = 12288;
  char *s = malloc(cap);
  size_t n = 0;
  int i, j;
  if (!s) return NULL;
  if (target_steps < 1) target_steps = PLAN_DEFAULT_TARGET_STEPS;
  if (target_steps > PLAN_MAX_TARGET_STEPS) target_steps = PLAN_MAX_TARGET_STEPS;
  n += (size_t)snprintf(
      s + n, cap - n,
      "You are Neo's goal-driven DAG planner. Build the smallest valid plan that can prove the task is done.\n"
      "Planning contract:\n"
      "- Treat Workspace facts in the user message as observed read-only facts. Never invent paths, tests or tools.\n"
      "- In multi-step engineering plans, cover task-matched focus_paths with concrete inspect/change/verify steps;\n"
      "  if a focus path is intentionally excluded, name it in assumptions instead of silently omitting it.\n"
      "- Prefer a fitting catalog DAG. Every response MUST include a plan contract. Catalog selection format is\n"
      "  {\"plan\":{\"objective\":\"...\",\"constraints\":[],\"assumptions\":[],\"acceptance\":[\"...\"],"
      "\"budget\":{\"max_steps\":N}},\"use\":[\"catalog_name\"]}.\n"
      "- Never select the 'closest' catalog DAG. It must match the exact target, inputs, constraints and outcome.\n"
      "  A single-file inspection DAG does not fit a task that compares multiple files or lists several artifacts.\n"
      "  If a catalog DAG hard-codes a path/query that is absent or wrong for the task, invent a plan instead.\n"
      "- Names in use MUST be DAG catalog names, never Capability Matrix names.\n"
      "- Invent only when no catalog DAG fits. The topology is frozen after validation and workers do not replan.\n"
      "- Use at most %d steps. This is a ceiling, not a target: use fewer whenever that still meets acceptance.\n"
      "- Do not create nodes for ceremony, a fixed team, or to reach a step count. Do not pad the graph.\n"
      "- Start by identifying the objective, observable acceptance checks, unknowns and constraints.\n"
      "- knowledge tasks are answered directly with one llm step when possible. Add evidence/check nodes only when\n"
      "  the question needs external data, comparison or correctness review. Never invent file-write work for Q&A.\n"
      "- Factual probes answerable by one allowlisted tool use one tool node or a matching catalog DAG.\n"
      "- engineering tasks normally use only the phases actually needed: inspect facts, change state, verify acceptance,\n"
      "  then report. Merge phases into one node when one capability can do them. Use depends_on only for real data flow.\n"
      "- If information is missing, record assumptions; use a node only if resolving the ambiguity produces useful work.\n"
      "- Allowed step types: tool, llm, loop, route. Every step needs an explicit type and stable id.\n"
      "- tool: use only an allowlisted capability name. args is a JSON object and may use {{steps.id}} / {{prev}}.\n"
      "- llm: set prompt and tools (\"on\" or \"off\"); reference prior outputs only when needed.\n"
      "- route: on template plus then/else arrays of step ids; use only for deterministic branching.\n"
      "- Verification should produce an observable success/failure signal and avoid unbounded retries.\n"
      "- Invented output MUST contain the same plan contract and a dags array:\n"
      "```json\n{\"plan\":{\"objective\":\"...\",\"constraints\":[],\"assumptions\":[],"
      "\"acceptance\":[\"observable check\"],\"budget\":{\"max_steps\":3}},"
      "\"dags\":[{\"name\":\"planned\",\"steps\":[{\"id\":\"work\",\"type\":\"llm\","
      "\"prompt\":\"...\",\"tools\":\"off\"}]}]}\n```\n"
      "- The plan contract is mandatory for catalog and invented plans. acceptance must be concrete and budget.max_steps must\n"
      "  be within 1..%d and at least the number of DAG steps.\n\n"
      "DAG catalog (prefer {\"use\":[\"name\"]}):\n",
      target_steps, target_steps);
  if (plan_catalog_only_enabled(conf)) {
    n += (size_t)snprintf(
        s + n, cap - n,
        "\nCATALOG-ONLY MODE (active):\n"
        "- You MUST emit only {\"use\":[\"catalog_name\"]} choosing names from the catalog.\n"
        "- You MUST NOT invent a full {\"dags\":[...]} array under any circumstance.\n"
        "- If no catalog DAG fits, still pick the closest catalog entry (do not invent).\n\n");
  }
  {
    char *cat = dag_dir_catalog_listing(conf);
    if (cat) {
      size_t ln = strlen(cat);
      if (n + ln + 8 > cap) {
        char *ns = realloc(s, n + ln + 4096);
        if (ns) {
          s = ns;
          cap = n + ln + 4096;
        }
      }
      if (n + ln < cap) {
        memcpy(s + n, cat, ln + 1);
        n += ln;
      }
      free(cat);
    }
  }
  n += (size_t)snprintf(s + n, cap - n,
                        "\nAllowed capabilities (Capability Matrix — NEVER put these names in \"use\"; "
                        "only in type:tool steps as the \"tool\" field):\n");
  if (conf && conf->tools.enabled) {
    capability_matrix_t mx;
    char *listing;
    capability_matrix_init(&mx);
    if (capability_matrix_build_from_config(&mx, conf) == 0) {
      listing = capability_matrix_prompt_listing(&mx);
      if (listing) {
        size_t ln = strlen(listing);
        if (n + ln + 8 > cap) {
          char *ns = realloc(s, (n + ln + 4096));
          if (ns) {
            s = ns;
            cap = n + ln + 4096;
          }
        }
        if (n + ln < cap) {
          memcpy(s + n, listing, ln + 1);
          n += ln;
        }
        free(listing);
      }
    }
    capability_matrix_free(&mx);
  } else {
    n += (size_t)snprintf(s + n, cap - n, "(tools disabled — use llm steps only)\n");
  }
  if (conf && conf->model_count > 0) {
    n += (size_t)snprintf(
        s + n, cap - n,
        "\nAvailable models in pool (optional per type:llm step via \"model\" / \"escalate_to\" / \"min_tier\"):\n");
    for (i = 0; i < conf->model_count; i++) {
      const model_config_t *m = &conf->models[i];
      if (!m->alias) continue;
      if (n + 160 > cap) {
        char *ns = realloc(s, cap * 2);
        if (!ns) {
          free(s);
          return NULL;
        }
        s = ns;
        cap *= 2;
      }
      n += (size_t)snprintf(s + n, cap - n, "- %s (%s, tier=%s%d, driver=%s)\n",
                            m->alias, m->name ? m->name : "",
                            m->tier >= 0 ? "L" : "", m->tier,
                            m->driver.prompt_style ? m->driver.prompt_style : "default");
    }
  }
  if (conf) {
    for (i = 0; i < conf->tools.command_count; i++) {
      const tool_command_t *cmd = &conf->tools.commands[i];
      if (!cmd->name) continue;
      if (n + 256 > cap) {
        char *ns = realloc(s, cap * 2);
        if (!ns) {
          free(s);
          return NULL;
        }
        s = ns;
        cap *= 2;
      }
      n += (size_t)snprintf(s + n, cap - n, "Command detail %s argv:", cmd->name);
      for (j = 0; j < cmd->argv_count; j++)
        n += (size_t)snprintf(s + n, cap - n, " %s", cmd->argv[j] ? cmd->argv[j] : "");
      n += (size_t)snprintf(s + n, cap - n, "\n");
    }
  }
  (void)n;
  return s;
}

static yyjson_mut_val *plan_mut_model_obj(yyjson_mut_doc *mdoc, const model_config_t *m) {
  yyjson_mut_val *obj = yyjson_mut_obj(mdoc);
  if (!obj || !m) return obj;
  if (m->provider && m->provider[0])
    yyjson_mut_obj_add_val(mdoc, obj, "provider", mut_str(mdoc, m->provider));
  yyjson_mut_obj_add_val(mdoc, obj, "base_url", mut_str(mdoc, m->base_url));
  yyjson_mut_obj_add_val(mdoc, obj, "name", mut_str(mdoc, m->name));
  yyjson_mut_obj_add_val(mdoc, obj, "api_key", mut_str(mdoc, m->api_key ? m->api_key : ""));
  yyjson_mut_obj_add_int(mdoc, obj, "max_tokens", m->max_tokens > 0 ? m->max_tokens : 4096);
  yyjson_mut_obj_add_real(mdoc, obj, "temperature", m->temperature);
  if (m->tier >= 0) yyjson_mut_obj_add_int(mdoc, obj, "tier", m->tier);
  if ((m->driver.prompt_style && m->driver.prompt_style[0]) ||
      (m->driver.tool_mode && m->driver.tool_mode[0]) ||
      (m->driver.edit_mode && m->driver.edit_mode[0]) ||
      m->driver.max_tools_per_turn > 0 || m->driver.context_chars > 0) {
    yyjson_mut_val *drv = yyjson_mut_obj(mdoc);
    if (m->driver.prompt_style && m->driver.prompt_style[0])
      yyjson_mut_obj_add_val(mdoc, drv, "prompt_style", mut_str(mdoc, m->driver.prompt_style));
    if (m->driver.tool_mode && m->driver.tool_mode[0])
      yyjson_mut_obj_add_val(mdoc, drv, "tool_mode", mut_str(mdoc, m->driver.tool_mode));
    if (m->driver.edit_mode && m->driver.edit_mode[0])
      yyjson_mut_obj_add_val(mdoc, drv, "edit_mode", mut_str(mdoc, m->driver.edit_mode));
    if (m->driver.max_tools_per_turn > 0)
      yyjson_mut_obj_add_int(mdoc, drv, "max_tools_per_turn", m->driver.max_tools_per_turn);
    if (m->driver.context_chars > 0)
      yyjson_mut_obj_add_int(mdoc, drv, "context_chars", m->driver.context_chars);
    yyjson_mut_obj_add_val(mdoc, obj, "driver", drv);
  }
  return obj;
}

int plan_materialize_config(const agent_config_t *base, const char *dags_json,
                            agent_config_t *out_conf, char *out_path, size_t out_path_sz) {
  char path[] = "/tmp/neo-plan-XXXXXX";
  int fd;
  yyjson_doc *wf_doc = NULL;
  yyjson_val *wf_root, *wfs;
  yyjson_mut_doc *mdoc = NULL;
  yyjson_mut_val *root, *model, *tools, *mem, *sess, *cmds, *mwfs;
  char *written = NULL;
  size_t wlen = 0;
  FILE *f;
  int i, j;

  if (!base || !dags_json || !out_conf) return -1;
  fd = mkstemp(path);
  if (fd < 0) return -1;

  wf_doc = yyjson_read(dags_json, strlen(dags_json), YYJSON_READ_JSON5);
  if (!wf_doc) {
    close(fd);
    unlink(path);
    return -1;
  }
  wf_root = yyjson_doc_get_root(wf_doc);
  wfs = yyjson_is_obj(wf_root) ? yyjson_obj_get(wf_root, "dags") : NULL;
  if (!yyjson_is_arr(wfs)) {
    yyjson_doc_free(wf_doc);
    close(fd);
    unlink(path);
    return -1;
  }

  mdoc = yyjson_mut_doc_new(NULL);
  if (!mdoc) {
    yyjson_doc_free(wf_doc);
    close(fd);
    unlink(path);
    return -1;
  }
  root = yyjson_mut_obj(mdoc);
  yyjson_mut_doc_set_root(mdoc, root);

  /* 透传激活模型、多模型池 models{}、roles{}、telemetry{} 与 dag 运行策略，防止 materialize 丢失治理配置。 */
  model = plan_mut_model_obj(mdoc, &base->model);
  yyjson_mut_obj_add_val(mdoc, root, "model", model);
  if (base->default_model && base->default_model[0])
    yyjson_mut_obj_add_val(mdoc, root, "default_model", mut_str(mdoc, base->default_model));
  if (base->model_count > 0 && base->models) {
    yyjson_mut_val *mobj = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_val(mdoc, root, "models", mobj);
    for (i = 0; i < base->model_count; i++) {
      if (!base->models[i].alias || !base->models[i].alias[0]) continue;
      yyjson_mut_obj_add_val(mdoc, mobj, base->models[i].alias,
                             plan_mut_model_obj(mdoc, &base->models[i]));
    }
  }
  if (base->role_count > 0 && base->roles) {
    yyjson_mut_val *robj = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_val(mdoc, root, "roles", robj);
    for (i = 0; i < base->role_count; i++) {
      yyjson_mut_val *ro;
      if (!base->roles[i].name || !base->roles[i].prompt) continue;
      ro = yyjson_mut_obj(mdoc);
      if (base->roles[i].description)
        yyjson_mut_obj_add_val(mdoc, ro, "description", mut_str(mdoc, base->roles[i].description));
      if (base->roles[i].model && base->roles[i].model[0])
        yyjson_mut_obj_add_val(mdoc, ro, "model", mut_str(mdoc, base->roles[i].model));
      yyjson_mut_obj_add_val(mdoc, ro, "prompt", mut_str(mdoc, base->roles[i].prompt));
      yyjson_mut_obj_add_val(mdoc, robj, base->roles[i].name, ro);
    }
  }
  {
    yyjson_mut_val *tobj = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_val(mdoc, root, "telemetry", tobj);
    yyjson_mut_obj_add_bool(mdoc, tobj, "enabled", base->telemetry.enabled ? true : false);
    if (base->telemetry.path && base->telemetry.path[0])
      yyjson_mut_obj_add_val(mdoc, tobj, "path", mut_str(mdoc, base->telemetry.path));
    if (base->telemetry.ttl_sec > 0)
      yyjson_mut_obj_add_int(mdoc, tobj, "ttl_sec", base->telemetry.ttl_sec);
    yyjson_mut_obj_add_real(mdoc, tobj, "ewma_alpha", base->telemetry.ewma_alpha);
    yyjson_mut_obj_add_real(mdoc, tobj, "hysteresis", base->telemetry.hysteresis);
  }
  if (base->dag_runtime.approve || base->dag_runtime.resume ||
      (base->dag_runtime.record_dir && base->dag_runtime.record_dir[0]) ||
      base->dag_runtime.on_tool_fail_llm) {
    yyjson_mut_val *dobj = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_val(mdoc, root, "dag", dobj);
    yyjson_mut_obj_add_bool(mdoc, dobj, "approve", base->dag_runtime.approve ? true : false);
    yyjson_mut_obj_add_bool(mdoc, dobj, "resume", base->dag_runtime.resume ? true : false);
    if (base->dag_runtime.record_dir && base->dag_runtime.record_dir[0])
      yyjson_mut_obj_add_val(mdoc, dobj, "record_dir", mut_str(mdoc, base->dag_runtime.record_dir));
    if (base->dag_runtime.on_tool_fail_llm) {
      yyjson_mut_val *otf = yyjson_mut_obj(mdoc);
      yyjson_mut_obj_add_bool(mdoc, otf, "llm", true);
      yyjson_mut_obj_add_int(mdoc, otf, "max_calls", base->dag_runtime.on_tool_fail_max_calls);
      yyjson_mut_obj_add_val(mdoc, dobj, "on_tool_fail", otf);
    }
  }

  tools = yyjson_mut_obj(mdoc);
  yyjson_mut_obj_add_val(mdoc, root, "capability_matrix", tools);
  yyjson_mut_obj_add_bool(mdoc, tools, "enabled", base->tools.enabled ? true : false);
  yyjson_mut_obj_add_val(mdoc, tools, "root",
                         mut_str(mdoc, base->tools.root && base->tools.root[0] ? base->tools.root : "."));
  yyjson_mut_obj_add_int(mdoc, tools, "max_rounds",
                         base->tools.max_rounds > 0 ? base->tools.max_rounds : 1600);
  yyjson_mut_obj_add_bool(mdoc, tools, "shell_enabled", base->tools.shell_enabled ? true : false);
  if (base->tools.http_fetch_enabled) {
    yyjson_mut_obj_add_bool(mdoc, tools, "http_fetch_enabled", true);
    if (base->tools.http_allow_hosts && base->tools.http_allow_hosts[0])
      yyjson_mut_obj_add_val(mdoc, tools, "http_allow_hosts",
                             mut_str(mdoc, base->tools.http_allow_hosts));
  }
  if (base->tools.web_search_enabled) yyjson_mut_obj_add_bool(mdoc, tools, "web_search_enabled", true);
  if (base->tools.web_fetch_enabled) yyjson_mut_obj_add_bool(mdoc, tools, "web_fetch_enabled", true);
  if (base->tools.context_chars > 0)
    yyjson_mut_obj_add_int(mdoc, tools, "context_chars", base->tools.context_chars);
  if (base->tools.command_count > 0) {
    cmds = yyjson_mut_arr(mdoc);
    yyjson_mut_obj_add_val(mdoc, tools, "commands", cmds);
    for (i = 0; i < base->tools.command_count; i++) {
      const tool_command_t *cmd = &base->tools.commands[i];
      yyjson_mut_val *co = yyjson_mut_obj(mdoc);
      yyjson_mut_val *argv = yyjson_mut_arr(mdoc);
      yyjson_mut_arr_append(cmds, co);
      yyjson_mut_obj_add_val(mdoc, co, "name", mut_str(mdoc, cmd->name));
      yyjson_mut_obj_add_val(mdoc, co, "description",
                             mut_str(mdoc, cmd->description ? cmd->description : ""));
      yyjson_mut_obj_add_val(mdoc, co, "argv", argv);
      for (j = 0; j < cmd->argv_count; j++)
        yyjson_mut_arr_append(argv, mut_str(mdoc, cmd->argv[j]));
      yyjson_mut_obj_add_int(mdoc, co, "timeout_sec", cmd->timeout_sec > 0 ? cmd->timeout_sec : 30);
      yyjson_mut_obj_add_int(mdoc, co, "max_output_bytes",
                             cmd->max_output_bytes > 0 ? cmd->max_output_bytes : 65536);
      yyjson_mut_obj_add_val(mdoc, co, "pass_args",
                             mut_str(mdoc, cmd->pass_args ? "env" : "stdin_json"));
    }
  }

  mem = yyjson_mut_obj(mdoc);
  yyjson_mut_obj_add_val(mdoc, root, "memory", mem);
  yyjson_mut_obj_add_val(mdoc, mem, "path",
                         mut_str(mdoc, base->memory.path ? base->memory.path : "MEMORY.md"));
  yyjson_mut_obj_add_int(mdoc, mem, "max_chars",
                         base->memory.max_chars > 0 ? base->memory.max_chars : 4000);
  if (base->memory.vector_enabled) {
    yyjson_mut_val *vec = yyjson_mut_obj(mdoc);
    yyjson_mut_obj_add_val(mdoc, mem, "vector", vec);
    yyjson_mut_obj_add_bool(mdoc, vec, "enabled", 1);
    yyjson_mut_obj_add_val(
        mdoc, vec, "store",
        mut_str(mdoc, base->memory.vector_store ? base->memory.vector_store : ".neo/memory.vdb"));
    yyjson_mut_obj_add_int(mdoc, vec, "top_k",
                           base->memory.vector_top_k > 0 ? base->memory.vector_top_k : 5);
    yyjson_mut_obj_add_int(mdoc, vec, "dims",
                           base->memory.vector_dims > 0 ? base->memory.vector_dims : 64);
    if (base->memory.auto_store_enabled) {
      yyjson_mut_val *as = yyjson_mut_obj(mdoc);
      yyjson_mut_obj_add_val(mdoc, vec, "auto_store", as);
      yyjson_mut_obj_add_bool(mdoc, as, "enabled", 1);
      yyjson_mut_obj_add_int(
          mdoc, as, "max_chars",
          base->memory.auto_store_max_chars > 0 ? base->memory.auto_store_max_chars : 500);
    }
  }

  sess = yyjson_mut_obj(mdoc);
  yyjson_mut_obj_add_val(mdoc, root, "session", sess);
  yyjson_mut_obj_add_int(mdoc, sess, "max_turns",
                         base->session_max_turns > 0 ? base->session_max_turns : 10);

  mwfs = yyjson_val_mut_copy(mdoc, wfs);
  yyjson_mut_obj_add_val(mdoc, root, "dags", mwfs);

  written = yyjson_mut_write(mdoc, YYJSON_WRITE_PRETTY, &wlen);
  yyjson_mut_doc_free(mdoc);
  yyjson_doc_free(wf_doc);
  if (!written) {
    close(fd);
    unlink(path);
    return -1;
  }

  f = fdopen(fd, "w");
  if (!f) {
    free(written);
    close(fd);
    unlink(path);
    return -1;
  }
  fwrite(written, 1, wlen, f);
  fclose(f);
  free(written);

  config_init(out_conf);
  if (config_load_file(out_conf, path) != 0) {
    unlink(path);
    return -1;
  }
  if (out_conf->dag_count < 1) {
    fprintf(stderr, "neo plan: no dags in planned JSON\n");
    config_free(out_conf);
    unlink(path);
    return -1;
  }
  /* 现编图同样预检 requires，避免 plan 写出无法执行的配置。 */
  for (i = 0; i < out_conf->dag_count; i++) {
    if (dag_check_requires(out_conf, "plan", &out_conf->dags[i]) != 0) {
      config_free(out_conf);
      unlink(path);
      return -1;
    }
  }
  if (out_path && out_path_sz) {
    snprintf(out_path, out_path_sz, "%s", path);
  } else {
    unlink(path);
  }
  return 0;
}

static char *plan_build_user_message(const char *task, const char *snapshot, int catalog_only) {
  const char *instruction = catalog_only
      ? "CATALOG-ONLY: reply with {\"use\":[\"catalog_DAG_name\"]} only. Do not invent {\"dags\":[...]}."
      : "Prefer a catalog DAG when it fits. Otherwise invent a minimal plan with the required plan contract. "
        "Do not put Capability Matrix names in use.";
  const char *facts = snapshot && snapshot[0] ? snapshot : "(workspace snapshot unavailable)";
  size_t size = strlen(task) + strlen(facts) + strlen(instruction) + 256;
  char *out = malloc(size);
  if (!out) return NULL;
  snprintf(out, size,
           "Task:\n%s\n\nPlanning instructions:\n%s\n\n"
           "Workspace facts (read-only snapshot; verify details with tools when needed):\n%s",
           task, instruction, facts);
  return out;
}

static char *plan_build_repair_message(const char *base_user, const char *error, const char *previous) {
  const char *prev = previous ? previous : "";
  size_t prev_len = strlen(prev);
  size_t size;
  char *out;
  if (prev_len > 7000) prev_len = 7000;
  size = strlen(base_user) + strlen(error) + prev_len + 768;
  out = malloc(size);
  if (!out) return NULL;
  snprintf(out, size,
           "%s\n\nYour previous plan was rejected before execution.\n"
           "Validation error: %s\n"
           "Previous output (truncated):\n%.*s\n\n"
           "Return a complete corrected response. Preserve the user's goal, use only real catalog/capability names, "
           "and do not add nodes merely to consume the step budget.",
           base_user, error, (int)prev_len, prev);
  return out;
}

int plan_run(const agent_config_t *conf, const char *task, int do_run, int quiet_plan,
             int target_steps, const char *save_path, int debug, int verbose) {
  char *sys = NULL;
  char *snapshot = NULL;
  char *base_user = NULL;
  char *user = NULL;
  agent_config_t planned;
  int planned_ready = 0;
  char tmp_path[256] = {0};
  int steps, attempt;
  const int max_attempts = 3;

  if (!conf || !task || !task[0]) return -1;
  steps = plan_resolve_target_steps(conf, target_steps);
  sys = plan_build_system_prompt(conf, steps);
  snapshot = plan_build_workspace_snapshot(conf, task, 7000);
  if (sys && snapshot) base_user = plan_build_user_message(task, snapshot, plan_catalog_only_enabled(conf));
  free(snapshot);
  if (!sys || !base_user) {
    free(sys);
    free(base_user);
    return -1;
  }
  user = base_user;

  for (attempt = 1; attempt <= max_attempts; attempt++) {
    llm_response_t resp;
    char **use_names = NULL;
    int use_n = 0;
    char *json = NULL;
    char *use_json = NULL;
    char reason[768] = {0};
    int candidate_ready = 0;
    int contract_required = 1;

    memset(&resp, 0, sizeof(resp));
    memset(&planned, 0, sizeof(planned));
    planned_ready = 0;
    tmp_path[0] = '\0';
    if (debug) {
      fprintf(stderr, "neo %s: planner attempt %d/%d...\n",
              do_run ? "run" : "plan", attempt, max_attempts);
    }
    if (llm_chat(conf->model.base_url, conf->model.name, conf->model.api_key,
                 conf->model.max_tokens > 0 ? conf->model.max_tokens : 4096,
                 conf->model.temperature, sys, user, &resp) != 0) {
      const llm_error_t *le = llm_last_error();
      if (le && le->message[0])
        fprintf(stderr, "neo %s: %s\n", do_run ? "run" : "plan", le->message);
      llm_response_free(&resp);
      if (user && user != base_user) free(user);
      free(base_user);
      free(sys);
      return -1;
    }

    /* Catalog selection is validated first; only a rejected selection enters the repair loop. */
    if (plan_extract_use(resp.data ? resp.data : "", &use_names, &use_n) == 0 && use_n > 0) {
      int ui, n_wf = 0, n_cap = 0, n_bad = 0;
      for (ui = 0; ui < use_n; ui++) {
        if (config_find_dag(conf, use_names[ui])) n_wf++;
        else if (plan_name_is_capability(conf, use_names[ui])) n_cap++;
        else n_bad++;
      }
      if (n_bad > 0) {
        (void)plan_report_unknown_use_names(conf, do_run ? "run" : "plan", use_names, use_n);
        snprintf(reason, sizeof(reason),
                 "use contains unknown catalog name(s); use only exact names from the DAG catalog");
        goto retry_plan;
      }
      if (n_cap > 0 && n_wf > 0) {
        snprintf(reason, sizeof(reason),
                 "use mixes catalog DAGs and capability names; emit a catalog use or a type:tool plan, not both");
        goto retry_plan;
      }
      if (n_cap > 0) {
        if (plan_catalog_only_enabled(conf)) {
          snprintf(reason, sizeof(reason),
                   "catalog-only mode forbids capability names and invented tool steps in use");
          goto retry_plan;
        }
        if (plan_ensure_invent_allowed(conf, do_run ? "run" : "plan") != 0) goto retry_plan;
        json = plan_dags_json_for_tools(use_names, use_n);
        if (!json) {
          snprintf(reason, sizeof(reason), "failed to synthesize tool steps from capability names");
          goto retry_plan;
        }
        contract_required = 0;
        candidate_ready = 1;
        fprintf(stderr,
                "neo %s: treating capability name(s) in use as an explicit tool plan\n",
                do_run ? "run" : "plan");
      } else {
        int ui, invalid_requires = 0;
        if (plan_validate_catalog_inputs(conf, use_names, use_n, task, reason, sizeof(reason)) != 0) {
          fprintf(stderr, "neo %s: %s\n", do_run ? "run" : "plan", reason);
          goto retry_plan;
        }
        for (ui = 0; ui < use_n; ui++) {
          const dag_t *sel = config_find_dag(conf, use_names[ui]);
          if (sel && dag_check_requires(conf, do_run ? "run" : "plan", sel) != 0) invalid_requires = 1;
        }
        if (invalid_requires) {
          snprintf(reason, sizeof(reason),
                   "selected catalog DAG has an unavailable required capability; choose a feasible catalog DAG or invent a valid plan");
          goto retry_plan;
        }
        {
          char *selection_error = NULL;
          if (plan_validate_selection_contract(resp.data ? resp.data : "", conf,
                                               use_names, use_n, steps, &selection_error) != 0) {
            snprintf(reason, sizeof(reason), "%s",
                     selection_error ? selection_error : "catalog selection has no valid plan contract");
            free(selection_error);
            goto retry_plan;
          }
        }
        use_json = plan_selection_json_with_contract(resp.data ? resp.data : "", use_names, use_n);
        if (!use_json) {
          snprintf(reason, sizeof(reason), "failed to serialize catalog selection");
          goto retry_plan;
        }
        if (!quiet_plan) {
          fputs(use_json, stdout);
          if (use_json[strlen(use_json) - 1] != '\n') fputc('\n', stdout);
          fflush(stdout);
        }
        if (save_path && save_path[0]) {
          FILE *sf = fopen(save_path, "w");
          if (!sf) {
            fprintf(stderr, "neo %s: cannot write %s\n", do_run ? "run" : "plan", save_path);
            free(use_json);
            plan_free_use(use_names, use_n);
            llm_response_free(&resp);
            if (user != base_user) free(user);
            free(base_user);
            free(sys);
            return -1;
          }
          fputs(use_json, sf);
          fclose(sf);
          fprintf(stderr, "neo %s: saved %s\n", do_run ? "run" : "plan", save_path);
        }
        fprintf(stderr, "neo %s: selected catalog DAG", do_run ? "run" : "plan");
        for (ui = 0; ui < use_n; ui++) fprintf(stderr, " '%s'", use_names[ui]);
        fprintf(stderr, "\n");
        if (verbose)
          fprintf(stderr, "neo %s: plan_path=use catalog_only=%d\n", do_run ? "run" : "plan",
                  plan_catalog_only_enabled(conf));
        if (do_run) {
          for (ui = 0; ui < use_n; ui++) {
            char *out = NULL;
            fprintf(stderr, "neo run: executing catalog DAG '%s'\n", use_names[ui]);
            if (dag_run(conf, use_names[ui], &out, verbose) != 0) {
              fprintf(stderr, "neo run: DAG run failed\n");
              free(out);
              free(use_json);
              plan_free_use(use_names, use_n);
              llm_response_free(&resp);
              if (user != base_user) free(user);
              free(base_user);
              free(sys);
              return -1;
            }
            if (out) {
              fputs(out, stdout);
              if (out[0] && out[strlen(out) - 1] != '\n') fputc('\n', stdout);
              free(out);
            }
          }
        }
        free(use_json);
        plan_free_use(use_names, use_n);
        llm_response_free(&resp);
        if (user != base_user) free(user);
        free(base_user);
        free(sys);
        return 0;
      }
    }

    if (!candidate_ready) {
      if (plan_ensure_invent_allowed(conf, do_run ? "run" : "plan") != 0) {
        snprintf(reason, sizeof(reason),
                 "catalog-only mode is active; select an existing catalog DAG instead of inventing one");
        goto retry_plan;
      }
      if (plan_extract_dags_json(resp.data ? resp.data : "", &json) != 0) {
        snprintf(reason, sizeof(reason),
                 "could not extract a complete JSON plan with a dags array from the response");
        goto retry_plan;
      }
      if (contract_required) {
        char *contract_error = NULL;
        if (plan_validate_contract(json, steps, &contract_error) != 0) {
          snprintf(reason, sizeof(reason), "%s", contract_error ? contract_error : "invalid plan contract");
          free(contract_error);
          goto retry_plan;
        }
        {
          char *coverage_error = NULL;
          if (plan_validate_focus_coverage(json, base_user, &coverage_error) != 0) {
            snprintf(reason, sizeof(reason), "%s",
                     coverage_error ? coverage_error : "plan omits task-matched workspace paths");
            free(coverage_error);
            goto retry_plan;
          }
        }
      }
      candidate_ready = 1;
    }

    if (candidate_ready) {
      if (plan_materialize_config(conf, json, &planned, tmp_path, sizeof(tmp_path)) != 0) {
        snprintf(reason, sizeof(reason),
                 "planned DAG failed config/materialization validation; fix step types, dependencies, routes or templates");
        goto retry_plan;
      }
      planned_ready = 1;
      if (!quiet_plan) {
        fputs(json, stdout);
        if (json[0] && json[strlen(json) - 1] != '\n') fputc('\n', stdout);
        fflush(stdout);
      }
      if (save_path && save_path[0]) {
        FILE *sf = fopen(save_path, "w");
        if (!sf) {
          fprintf(stderr, "neo %s: cannot write %s\n", do_run ? "run" : "plan", save_path);
          snprintf(reason, sizeof(reason), "validated plan could not be saved to the requested path");
          goto retry_plan;
        }
        fputs(json, sf);
        fclose(sf);
        fprintf(stderr, "neo %s: saved %s\n", do_run ? "run" : "plan", save_path);
      }
      if (verbose || debug)
        fprintf(stderr, "neo: plan ok steps=%d attempt=%d\n", planned.dags[0].step_count, attempt);
      fprintf(stderr, "neo %s: validated DAG '%s' (%d steps)\n", do_run ? "run" : "plan",
              planned.dags[0].name ? planned.dags[0].name : "?",
              planned.dags[0].step_count);
      neo_events_emit("dag_materialized", 1, 0,
                      planned.dags[0].name ? planned.dags[0].name : "");
      if (do_run) {
        char *out = NULL;
        fprintf(stderr, "neo run: executing DAG '%s'\n",
                planned.dags[0].name ? planned.dags[0].name : "?");
        if (dag_run(&planned, planned.dags[0].name, &out, verbose) != 0) {
          fprintf(stderr, "neo run: DAG run failed\n");
          free(out);
          config_free(&planned);
          if (tmp_path[0]) unlink(tmp_path);
          free(json);
          llm_response_free(&resp);
          if (user != base_user) free(user);
          free(base_user);
          free(sys);
          return -1;
        }
        if (out) {
          fputs(out, stdout);
          if (out[0] && out[strlen(out) - 1] != '\n') fputc('\n', stdout);
          free(out);
        }
      }
      config_free(&planned);
      if (tmp_path[0]) unlink(tmp_path);
      free(json);
      plan_free_use(use_names, use_n);
      llm_response_free(&resp);
      if (user != base_user) free(user);
      free(base_user);
      free(sys);
      return 0;
    }

  retry_plan:
    plan_free_use(use_names, use_n);
    free(use_json);
    free(json);
    if (planned_ready) {
      config_free(&planned);
      if (tmp_path[0]) unlink(tmp_path);
    }
    if (attempt >= max_attempts) {
      fprintf(stderr, "neo %s: planner failed after %d attempts: %s\n",
              do_run ? "run" : "plan", max_attempts,
              reason[0] ? reason : "unknown planning error");
      neo_events_emit("plan_failed", 0, 0, reason);
      llm_response_free(&resp);
      if (user != base_user) free(user);
      free(base_user);
      free(sys);
      return -1;
    }
    {
      char *repair = plan_build_repair_message(base_user, reason, resp.data ? resp.data : "");
      fprintf(stderr, "neo %s: validation failed, repairing plan (%d/%d): %s\n",
              do_run ? "run" : "plan", attempt, max_attempts - 1, reason);
      neo_events_emit("plan_repair", 1, 0, reason);
      llm_response_free(&resp);
      if (user != base_user) free(user);
      if (!repair) {
        free(base_user);
        free(sys);
        return -1;
      }
      user = repair;
    }
  }

  if (user && user != base_user) free(user);
  free(base_user);
  free(sys);
  return -1;
}
