/*
 * 确定性 DAG runner：tool、llm、loop、route。
 * 有 depends_on 或 route 时走拓扑排序；route 未选中分支 skip，汇合步按「依赖是否全 skip」决定。
 */
#include "dag.h"
#include "agent_tools.h"
#include "capability_matrix.h"
#include "llm.h"
#include "neo_events.h"
#include "neo_govern.h"
#include "neo_telemetry.h"
#include "yyjson.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#endif

#define DAG_MAX_STEPS 32

typedef struct {
  char *id;
  char *text;
} dag_out_map_t;

static size_t utf8_prefix_len(const char *s, size_t max);

static int dag_is_word_char(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

/* 大小写不敏感整词查找。 */
static int dag_find_word_ci(const char *hay, const char *needle) {
  size_t nlen;
  const char *p;
  if (!hay || !needle || !needle[0]) return 0;
  nlen = strlen(needle);
  for (p = hay; *p; p++) {
    size_t i;
    for (i = 0; i < nlen; i++) {
      unsigned char a = (unsigned char)p[i];
      unsigned char b = (unsigned char)needle[i];
      if (!a) return 0;
      if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
      if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
      if (a != b) break;
    }
    if (i == nlen) {
      unsigned char before = (p == hay) ? 0 : (unsigned char)p[-1];
      unsigned char after = (unsigned char)p[nlen];
      if (!dag_is_word_char(before) && !dag_is_word_char(after)) return 1;
    }
  }
  return 0;
}

int dag_parse_fail_llm_reply(const char *text) {
  if (!text || !text[0]) return 0;
  /* ABORT 优先，避免「retry then abort」误成 RETRY */
  if (dag_find_word_ci(text, "abort")) return 0;
  if (dag_find_word_ci(text, "retry")) return 1;
  return 0;
}

/* 本趟已向用户报过的步骤数。dag_run 入口清零。 */
static int g_dag_step_n;

/* 从工具 args JSON 里取一个字符串字段。只服务步骤说明，不替代 yyjson 执行路径。 */
static void dag_pick_json_str(const char *json, const char *key, char *out, size_t n) {
  char keyq[80];
  const char *p;
  size_t i = 0;
  if (!out || n == 0) return;
  out[0] = '\0';
  if (!json || !key) return;
  snprintf(keyq, sizeof(keyq), "\"%s\"", key);
  p = strstr(json, keyq);
  if (!p) return;
  p += strlen(keyq);
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':') p++;
  if (*p != '"') return;
  p++;
  while (*p && *p != '"' && i + 1 < n) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p++;
  }
  out[i] = '\0';
}

/* 给终端看的一步说明，不打印内部 type=/tool= 字段。 */
static void dag_action_phrase(const dag_step_t *st, char *buf, size_t n) {
  char target[180];
  const char *tool;
  if (!buf || n == 0) return;
  target[0] = '\0';
  if (!st) {
    snprintf(buf, n, "执行步骤");
    return;
  }
  if (st->type == DAG_STEP_LLM) {
    snprintf(buf, n, "根据前面的材料写一段说明");
    return;
  }
  if (st->type == DAG_STEP_ROUTE) {
    snprintf(buf, n, "按条件选择分支");
    return;
  }
  if (st->type == DAG_STEP_LOOP) {
    snprintf(buf, n, "重复执行一组步骤");
    return;
  }
  tool = st->tool ? st->tool : "";
  if (strcmp(tool, "cc_build_run") == 0)
    dag_pick_json_str(st->args_json, "source", target, sizeof(target));
  else if (strcmp(tool, "glob") == 0 || strcmp(tool, "grep") == 0)
    dag_pick_json_str(st->args_json, "pattern", target, sizeof(target));
  if (!target[0]) dag_pick_json_str(st->args_json, "path", target, sizeof(target));
  if (strcmp(tool, "append_file") == 0)
    snprintf(buf, n, "追加写入 %s", target[0] ? target : "文件");
  else if (strcmp(tool, "write_file") == 0)
    snprintf(buf, n, "写入 %s", target[0] ? target : "文件");
  else if (strcmp(tool, "edit_file") == 0)
    snprintf(buf, n, "修改 %s", target[0] ? target : "文件");
  else if (strcmp(tool, "read_file") == 0)
    snprintf(buf, n, "读取 %s", target[0] ? target : "文件");
  else if (strcmp(tool, "glob") == 0)
    snprintf(buf, n, "查找 %s", target[0] ? target : "文件");
  else if (strcmp(tool, "list_dir") == 0)
    snprintf(buf, n, "列出 %s", target[0] ? target : "目录");
  else if (strcmp(tool, "grep") == 0)
    snprintf(buf, n, "搜索 %s", target[0] ? target : "内容");
  else if (strcmp(tool, "cc_build_run") == 0)
    snprintf(buf, n, "编译并运行 %s", target[0] ? target : "C 源文件");
  else if (tool[0])
    snprintf(buf, n, "调用 %s%s%s", tool, target[0] ? "  " : "", target);
  else
    snprintf(buf, n, "执行 %s", st->id ? st->id : "步骤");
}

static void dag_say(const dag_step_t *st, const char *mark) {
  char phrase[240];
  int color = 0;
  dag_action_phrase(st, phrase, sizeof(phrase));
  g_dag_step_n++;
#if defined(__APPLE__) || defined(__linux__)
  {
    const char *term = getenv("TERM");
    const char *nc = getenv("NO_COLOR");
    color = isatty(STDERR_FILENO) && term && term[0] && strcmp(term, "dumb") != 0 && !(nc && nc[0]);
  }
#endif
  if (color)
    fprintf(stderr, "\033[1;96m[%d]\033[0m \033[97m%s\033[0m\n", g_dag_step_n, phrase);
  else
    fprintf(stderr, "[%d] %s\n", g_dag_step_n, phrase);
  if (mark && mark[0] && strcmp(mark, "完成") != 0) {
    if (color)
      fprintf(stderr, "    \033[33m%s\033[0m\n", mark);
    else
      fprintf(stderr, "    %s\n", mark);
  }
  fflush(stderr);
}

/* 把最后一步的原文收成「结果 + 总结」。原文仍留在结果里，方便脚本匹配。 */
static void dag_present(const char *dag, char **out) {
  const char *last = (out && *out) ? *out : "";
  char *report;
  size_t cap;
  const char *path = "";
  const char *bytes = "";
  const char *preview = "";
  int offloaded = strncmp(last, "OFFLOADED:", 10) == 0;
  if (offloaded) {
    const char *p = strchr(last, ' ');
    const char *nl;
    static char pathbuf[256], bytebuf[64], prevbuf[500];
    pathbuf[0] = bytebuf[0] = prevbuf[0] = '\0';
    if (p) {
      nl = strchr(p + 1, '\n');
      if (nl && (size_t)(nl - (p + 1)) < sizeof(pathbuf)) {
        memcpy(pathbuf, p + 1, (size_t)(nl - (p + 1)));
        pathbuf[nl - (p + 1)] = '\0';
      }
    }
    p = strstr(last, "bytes:");
    if (p) {
      p += 6;
      while (*p == ' ') p++;
      nl = strchr(p, '\n');
      if (nl && (size_t)(nl - p) < sizeof(bytebuf)) {
        memcpy(bytebuf, p, (size_t)(nl - p));
        bytebuf[nl - p] = '\0';
      }
    }
    p = strstr(last, "preview:\n");
    if (p) {
      snprintf(prevbuf, sizeof(prevbuf), "%s", p + strlen("preview:\n"));
    }
    path = pathbuf;
    bytes = bytebuf;
    preview = prevbuf;
  }
  cap = strlen(last) + 512;
  report = malloc(cap);
  if (!report) return;
  if (offloaded) {
    snprintf(report, cap,
             "结果\n"
             "这一步的正文较长，已存到 %s（%s 字节）。\n"
             "预览：\n%s\n"
             "\n总结\n"
             "%s 共 %d 步，全部完成。\n",
             path[0] ? path : "卸载文件", bytes[0] ? bytes : "?", preview, dag ? dag : "DAG",
             g_dag_step_n);
  } else {
    snprintf(report, cap,
             "结果\n%s%s"
             "\n总结\n"
             "%s 共 %d 步，全部完成。\n",
             last, (last[0] && last[strlen(last) - 1] != '\n') ? "\n" : "", dag ? dag : "DAG",
             g_dag_step_n);
  }
  if (out) {
    free(*out);
    *out = report;
  } else {
    free(report);
  }
}

/* 拼步骤类型摘要，供 -v / 失败路径 stderr 可读（如 type=tool tool=date_iso）。 */
static void dag_step_kind(const dag_step_t *st, char *buf, size_t buf_sz) {
  if (!buf || buf_sz < 8) return;
  buf[0] = '\0';
  if (!st) {
    snprintf(buf, buf_sz, "type=?");
    return;
  }
  switch (st->type) {
    case DAG_STEP_TOOL:
      snprintf(buf, buf_sz, "type=tool tool=%s", st->tool && st->tool[0] ? st->tool : "?");
      break;
    case DAG_STEP_LLM:
      snprintf(buf, buf_sz, "type=llm tools=%s", st->tools_on ? "on" : "off");
      break;
    case DAG_STEP_LOOP:
      snprintf(buf, buf_sz, "type=loop");
      break;
    case DAG_STEP_ROUTE:
      snprintf(buf, buf_sz, "type=route");
      break;
    default:
      snprintf(buf, buf_sz, "type=?");
      break;
  }
}

/* 给结构化事件提供不含空格和展示文案的稳定类型；tool 只在 tool 步骤填写。 */
static const char *dag_step_type_name(const dag_step_t *st) {
  if (!st) return "unknown";
  switch (st->type) {
    case DAG_STEP_TOOL: return "tool";
    case DAG_STEP_LLM: return "llm";
    case DAG_STEP_LOOP: return "loop";
    case DAG_STEP_ROUTE: return "route";
    default: return "unknown";
  }
}

static void dag_emit_step_event(const char *name, const char *dag, const dag_step_t *st,
                                int ok, long ms) {
  const char *type = dag_step_type_name(st);
  const char *tool = st && st->type == DAG_STEP_TOOL && st->tool ? st->tool : "";
  neo_events_emit_step(name, dag ? dag : "?", st && st->id ? st->id : "?",
                       type, tool, ok, ms);
}

static void dag_map_free(dag_out_map_t *m, int n) {
  int i;
  for (i = 0; i < n; i++) {
    free(m[i].id);
    free(m[i].text);
  }
}

static void dag_map_set(dag_out_map_t *m, int *n, const char *id, const char *text) {
  int i;
  for (i = 0; i < *n; i++) {
    if (m[i].id && id && strcmp(m[i].id, id) == 0) {
      free(m[i].text);
      m[i].text = text ? strdup(text) : strdup("");
      return;
    }
  }
  if (*n >= DAG_MAX_STEPS) return;
  m[*n].id = id ? strdup(id) : NULL;
  m[*n].text = text ? strdup(text) : strdup("");
  (*n)++;
}

/* 本趟 dag_run 是否从检查点续跑。单线程；入口设置、出口清零。 */
static int g_dag_resume;

static const char *dag_map_text(const dag_out_map_t *m, int n, const char *id) {
  int i;
  for (i = 0; i < n; i++) {
    if (m[i].id && id && strcmp(m[i].id, id) == 0) return m[i].text ? m[i].text : "";
  }
  return NULL;
}

static int dag_ckpt_path(const agent_config_t *conf, const char *dag_name, char *buf, size_t buf_sz) {
  const char *dir;
  if (!conf || !dag_name || !dag_name[0] || strchr(dag_name, '/') || strchr(dag_name, '\\'))
    return -1;
  dir = conf->dag_runtime.record_dir;
  if (!dir || !dir[0] || strstr(dir, "..")) return -1;
  if (snprintf(buf, buf_sz, "%s/%s.ckpt.json", dir, dag_name) >= (int)buf_sz) return -1;
  return 0;
}

/* 把已成功步骤写回检查点。失败只打日志，不把本步改成失败。 */
static void dag_ckpt_save(const agent_config_t *conf, const char *dag_name, const dag_out_map_t *map,
                          int map_n) {
  char path[PATH_MAX];
  yyjson_mut_doc *doc;
  yyjson_mut_val *root, *arr;
  int i;
  if (!g_dag_resume) return;
  if (dag_ckpt_path(conf, dag_name, path, sizeof(path)) != 0) return;
  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return;
  root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strcpy(doc, root, "dag", dag_name);
  arr = yyjson_mut_arr(doc);
  yyjson_mut_obj_add_val(doc, root, "steps", arr);
  for (i = 0; i < map_n; i++) {
    yyjson_mut_val *el = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, el, "id", map[i].id ? map[i].id : "");
    yyjson_mut_obj_add_strcpy(doc, el, "text", map[i].text ? map[i].text : "");
    yyjson_mut_arr_add_val(arr, el);
  }
  if (!yyjson_mut_write_file(path, doc, 0, NULL, NULL))
    fprintf(stderr, "neo: checkpoint write failed %s\n", path);
  yyjson_mut_doc_free(doc);
}

static void dag_ckpt_clear(const agent_config_t *conf, const char *dag_name) {
  char path[PATH_MAX];
  if (!g_dag_resume) return;
  if (dag_ckpt_path(conf, dag_name, path, sizeof(path)) != 0) return;
  unlink(path);
}

/* 0：无检查点或已装入；-1：文件在但解析失败（拒绝盲目重跑副作用）。 */
static int dag_ckpt_load(const agent_config_t *conf, const char *dag_name, dag_out_map_t *map,
                         int *map_n, char **prev) {
  char path[PATH_MAX];
  yyjson_doc *doc;
  yyjson_val *root, *steps, *el;
  size_t idx, max;
  FILE *probe;
  if (!g_dag_resume) return 0;
  if (dag_ckpt_path(conf, dag_name, path, sizeof(path)) != 0) return 0;
  probe = fopen(path, "rb");
  if (!probe) return 0;
  fclose(probe);
  doc = yyjson_read_file(path, 0, NULL, NULL);
  if (!doc) {
    fprintf(stderr, "neo: checkpoint unreadable %s\n", path);
    return -1;
  }
  root = yyjson_doc_get_root(doc);
  steps = yyjson_obj_get(root, "steps");
  if (yyjson_is_arr(steps)) {
    yyjson_arr_foreach(steps, idx, max, el) {
      const char *id = yyjson_get_str(yyjson_obj_get(el, "id"));
      const char *text = yyjson_get_str(yyjson_obj_get(el, "text"));
      if (!id || !id[0]) continue;
      dag_map_set(map, map_n, id, text ? text : "");
    }
  }
  yyjson_doc_free(doc);
  if (*map_n > 0) {
    const char *last = map[*map_n - 1].text ? map[*map_n - 1].text : "";
    free(*prev);
    *prev = strdup(last);
    fprintf(stderr, "neo: resume dag=%s steps=%d\n", dag_name, *map_n);
  }
  return 0;
}

/* 检查点里已有该步：恢复 prev 并让调用方跳过执行。返回 1 表示跳过。 */
static int dag_take_restored(dag_out_map_t *map, int map_n, const char *id, char **prev) {
  const char *text;
  if (!g_dag_resume || !id) return 0;
  text = dag_map_text(map, map_n, id);
  if (!text) return 0;
  free(*prev);
  *prev = strdup(text);
  return 1;
}

/* json_escape=1：替换值按 JSON 字符串内容转义。tool args 里的 {{steps}} 常含换行与引号。 */
static char *dag_expand_template_mode(const char *tmpl, const char *prev, const char **ids,
                                      const char **texts, int n_maps, int json_escape) {
  size_t cap = tmpl ? strlen(tmpl) + 64 : 64;
  size_t len = 0;
  char *out;
  const char *p;
  if (!tmpl) return NULL;
  out = malloc(cap);
  if (!out) return NULL;
  out[0] = '\0';
  p = tmpl;
  while (*p) {
    if (p[0] == '{' && p[1] == '{') {
      const char *end = strstr(p + 2, "}}");
      char key[128];
      size_t klen;
      const char *rep = NULL;
      const char *r;
      if (!end) {
        free(out);
        return NULL;
      }
      klen = (size_t)(end - (p + 2));
      if (klen >= sizeof(key)) {
        free(out);
        return NULL;
      }
      memcpy(key, p + 2, klen);
      key[klen] = '\0';
      if (strcmp(key, "prev") == 0) {
        rep = prev ? prev : "";
      } else if (strncmp(key, "steps.", 6) == 0) {
        const char *sid = key + 6;
        int i;
        rep = ""; /* skipped / not-yet-run steps expand to empty */
        for (i = 0; i < n_maps; i++) {
          if (ids[i] && strcmp(ids[i], sid) == 0) {
            rep = texts[i] ? texts[i] : "";
            break;
          }
        }
      } else {
        free(out);
        return NULL;
      }
      for (r = rep; *r; r++) {
        char esc[8];
        const char *chunk = esc;
        size_t clen = 1;
        unsigned char c = (unsigned char)*r;
        if (!json_escape) {
          esc[0] = (char)c;
        } else if (c == '"' || c == '\\') {
          esc[0] = '\\';
          esc[1] = (char)c;
          clen = 2;
        } else if (c == '\n') {
          esc[0] = '\\';
          esc[1] = 'n';
          clen = 2;
        } else if (c == '\r') {
          esc[0] = '\\';
          esc[1] = 'r';
          clen = 2;
        } else if (c == '\t') {
          esc[0] = '\\';
          esc[1] = 't';
          clen = 2;
        } else if (c < 0x20) {
          clen = (size_t)snprintf(esc, sizeof(esc), "\\u%04x", c);
        } else {
          esc[0] = (char)c;
        }
        if (len + clen + 1 > cap) {
          size_t ncap = (len + clen + 64) * 2;
          char *nb = realloc(out, ncap);
          if (!nb) {
            free(out);
            return NULL;
          }
          out = nb;
          cap = ncap;
        }
        memcpy(out + len, chunk, clen);
        len += clen;
        out[len] = '\0';
      }
      p = end + 2;
      continue;
    }
    if (len + 2 > cap) {
      size_t ncap = cap * 2;
      char *nb = realloc(out, ncap);
      if (!nb) {
        free(out);
        return NULL;
      }
      out = nb;
      cap = ncap;
    }
    out[len++] = *p++;
    out[len] = '\0';
  }
  return out;
}

char *dag_expand_template(const char *tmpl, const char *prev,
                               const char **ids, const char **texts, int n_maps) {
  return dag_expand_template_mode(tmpl, prev, ids, texts, n_maps, 0);
}

static int dag_run_step(const agent_config_t *conf, const char *root_real, const char *dag_name,
                       const dag_t *wf, const dag_step_t *st,
                       dag_out_map_t *map, int *map_n, char **prev_io);

static int dag_run_tool_step(const agent_config_t *conf, const char *root_real, const char *dag_name,
                            const dag_step_t *st, dag_out_map_t *map, int *map_n, char **prev_io) {
  char *out = NULL;
  size_t out_len = 0;
  const char *args_tmpl = (st->args_json && st->args_json[0]) ? st->args_json : "{}";
  char *args = NULL;
  const char *ids[DAG_MAX_STEPS];
  const char *texts[DAG_MAX_STEPS];
  int i;
  int attempts = 1 + (st->retry_max > 0 ? st->retry_max : 0);
  int attempt;
  int last_fail = -1;

  for (i = 0; i < *map_n; i++) {
    ids[i] = map[i].id;
    texts[i] = map[i].text;
  }
  /* tool args 也支持 {{steps.id}} / {{prev}}，便于把上一步输出写入 path/content 等字段。 */
  /* args 是 JSON。步骤输出里的换行和引号必须转义，否则 yyjson 解析失败。 */
  args = dag_expand_template_mode(args_tmpl, *prev_io, ids, texts, *map_n, 1);
  if (!args) {
    fprintf(stderr, "neo: DAG:%s step:%s: args template expand failed\n", dag_name, st->id);
    return -1;
  }
  if (!conf->tools.enabled) {
    fprintf(stderr, "neo: DAG:%s step:%s: tools disabled\n", dag_name, st->id);
    free(args);
    return -1;
  }

  for (attempt = 0; attempt < attempts; attempt++) {
    free(out);
    out = NULL;
    out_len = 0;
    if (attempt > 0)
      fprintf(stderr, "neo: DAG:%s step:%s: retry attempt %d/%d\n", dag_name,
              st->id ? st->id : "?", attempt + 1, attempts);
    if (neo_dispatch_tool(conf, root_real, st->tool, args, &out, &out_len,
                          st->timeout_sec) != 0) {
      fprintf(stderr, "neo: DAG:%s step:%s: tool dispatch failed\n", dag_name, st->id);
      last_fail = -1;
      if (neo_approve_denied()) break;
      continue;
    }
    if (out && strncmp(out, "ERROR:", 6) == 0) {
      fprintf(stderr, "neo: DAG:%s step:%s: %s\n", dag_name, st->id, out);
      last_fail = -1;
      continue;
    }
    if (out && strncmp(out, "EXIT:", 5) == 0) {
      fprintf(stderr, "neo: DAG:%s step:%s: tool non-zero exit\n", dag_name, st->id);
      last_fail = -1;
      continue;
    }
    free(args);
    dag_map_set(map, map_n, st->id, out ? out : "");
    free(*prev_io);
    *prev_io = out ? strdup(out) : strdup("");
    free(out);
    return 0;
  }

  /* 本地 retry 耗尽：可选 LLM 热线（只答 RETRY/ABORT，不改图、不改 args） */
  if (conf->dag_runtime.on_tool_fail_llm && conf->dag_runtime.on_tool_fail_max_calls > 0) {
    int llm_i, max_llm = conf->dag_runtime.on_tool_fail_max_calls;
    const char *sys =
        "You are Neo's tool-failure hotline. Decide whether to RETRY the same tool "
        "with the same arguments, or ABORT the DAG. Reply with a short reason, then "
        "a final line that is exactly RETRY or ABORT. Do not call tools.";
    for (llm_i = 0; llm_i < max_llm; llm_i++) {
      char user_buf[8192];
      size_t err_take;
      llm_response_t resp;
      int action;
      const char *err = out ? out : "(no output)";
      err_take = utf8_prefix_len(err, 1500);
      snprintf(user_buf, sizeof(user_buf),
               "DAG=%s\nstep=%s\ntool=%s\nlocal_attempts=%d\nerror:\n%.*s\n",
               dag_name ? dag_name : "?", st->id ? st->id : "?",
               st->tool ? st->tool : "?", attempts, (int)err_take, err);
      memset(&resp, 0, sizeof(resp));
      if (llm_chat(conf->model.base_url, conf->model.name, conf->model.api_key,
                   conf->model.max_tokens > 256 ? 256 : conf->model.max_tokens,
                   conf->model.temperature, sys, user_buf, &resp) != 0) {
        fprintf(stderr, "neo: DAG:%s step:%s: on_fail_llm call=%d/%d failed → ABORT\n",
                dag_name, st->id ? st->id : "?", llm_i + 1, max_llm);
        llm_response_free(&resp);
        break;
      }
      action = dag_parse_fail_llm_reply(resp.data);
      fprintf(stderr, "neo: DAG:%s step:%s: on_fail_llm call=%d/%d action=%s\n",
              dag_name, st->id ? st->id : "?", llm_i + 1, max_llm,
              action ? "RETRY" : "ABORT");
      llm_response_free(&resp);
      if (!action) break;

      free(out);
      out = NULL;
      out_len = 0;
      if (neo_dispatch_tool(conf, root_real, st->tool, args, &out, &out_len,
                          st->timeout_sec) != 0) {
        fprintf(stderr, "neo: DAG:%s step:%s: tool dispatch failed after LLM RETRY\n",
                dag_name, st->id);
        last_fail = -1;
        if (neo_approve_denied()) break;
        continue;
      }
      if (out && (strncmp(out, "ERROR:", 6) == 0 || strncmp(out, "EXIT:", 5) == 0)) {
        fprintf(stderr, "neo: DAG:%s step:%s: tool still failing after LLM RETRY\n",
                dag_name, st->id);
        last_fail = -1;
        continue;
      }
      free(args);
      dag_map_set(map, map_n, st->id, out ? out : "");
      free(*prev_io);
      *prev_io = out ? strdup(out) : strdup("");
      free(out);
      return 0;
    }
  }

  free(args);
  free(out);
  return last_fail;
}

/* 多路 cases：返回选中下标；无 cases 返回 -1；未命中且无默认返回 -1。 */
static int dag_route_select_case(const dag_step_t *st, const char *expanded) {
  int i, def = -1;
  if (!st || st->route_case_count < 1) return -1;
  for (i = 0; i < st->route_case_count; i++) {
    const char *m = st->route_cases[i].match;
    if (!m || !m[0]) {
      def = i;
      continue;
    }
    if (expanded && strstr(expanded, m)) return i;
  }
  return def;
}

/* Max byte length ending on a UTF-8 boundary. */
static size_t utf8_prefix_len(const char *s, size_t max) {
  size_t i, n;
  if (!s || max == 0) return 0;
  n = strlen(s);
  if (n <= max) return n;
  i = max;
  while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
  return i;
}

static char *dag_append_prior_outputs(char *prompt, const dag_out_map_t *map, int map_n) {
  size_t cap, len, i;
  size_t prior_budget = 20000; /* keep prompts bounded for LLM providers */
  char *out;
  if (!prompt) return NULL;
  if (map_n <= 0) return prompt;
  len = strlen(prompt);
  cap = len + prior_budget + 256;
  if (cap > 120000) cap = 120000;
  out = realloc(prompt, cap);
  if (!out) return prompt;
  prompt = out;
  len = strlen(prompt);
  if (len + 80 < cap) {
    snprintf(prompt + len, cap - len,
             "\n\n---\nPrior step outputs (already available — do NOT ask the user to paste them):\n");
    len = strlen(prompt);
  }
  for (i = 0; i < (size_t)map_n; i++) {
    size_t idl, tl, room, take, max_take;
    if (!map[i].id || !map[i].text || !map[i].text[0]) continue;
    if (strcmp(map[i].text, "then") == 0 || strcmp(map[i].text, "else") == 0) continue;
    idl = strlen(map[i].id);
    tl = strlen(map[i].text);
    /* Skip if template expand already inlined this output */
    if (tl >= 48) {
      char tip[64];
      size_t tip_n = utf8_prefix_len(map[i].text, 48);
      if (tip_n >= 24) {
        memcpy(tip, map[i].text, tip_n);
        tip[tip_n] = '\0';
        if (strstr(prompt, tip)) continue;
      }
    }
    room = (len + 1 < cap) ? (cap - len - 1) : 0;
    if (room < idl + 32) break;
    max_take = 6000;
    if (prior_budget < max_take) max_take = prior_budget;
    take = tl;
    if (take > max_take) take = max_take;
    if (idl + take + 16 > room) take = room > idl + 16 ? room - idl - 16 : 0;
    take = utf8_prefix_len(map[i].text, take);
    if (take == 0 && tl > 0) continue;
    snprintf(prompt + len, cap - len, "\n### %s\n", map[i].id);
    len = strlen(prompt);
    if (take > 0 && len + take < cap) {
      memcpy(prompt + len, map[i].text, take);
      len += take;
      prompt[len] = '\0';
      if (prior_budget > take) prior_budget -= take;
      else prior_budget = 0;
      if (take < tl && len + 24 < cap) {
        snprintf(prompt + len, cap - len, "\n...[truncated]...\n");
        len = strlen(prompt);
      } else if (len + 2 < cap) {
        prompt[len++] = '\n';
        prompt[len] = '\0';
      }
    }
    if (prior_budget < 64) break;
  }
  return prompt;
}

/*
 * 校验 LLM 节点输出（确定性裁判路标）：
 * 1) validate_json：剥离可选 Markdown ```json 围栏后用 yyjson 校验是否为合法 JSON；
 * 2) validate_contains：逐项检查必需子串；
 * 3) validate_tool：调用 Capability Matrix 内只读/校验能力，返回 ERROR: 视为不通过。
 * 返回 0 表示通过，-1 表示失败（reason 写入简洁原因供重试/升级反馈）。
 */
static int dag_validate_llm_output(const agent_config_t *view, const char *root_real,
                                   const dag_step_t *st, const char *text,
                                   char *reason, size_t reason_cap) {
  int i;
  const char *body = text ? text : "";
  if (reason && reason_cap > 0) reason[0] = '\0';
  if (!st) return 0;

  if (st->validate_json) {
    const char *p = body;
    const char *end;
    size_t len;
    yyjson_doc *doc;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (strncmp(p, "```", 3) == 0) {
      const char *nl = strchr(p + 3, '\n');
      if (nl) p = nl + 1;
      end = strstr(p, "```");
      len = end ? (size_t)(end - p) : strlen(p);
    } else {
      len = strlen(p);
    }
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\n' ||
                       p[len - 1] == '\r'))
      len--;
    doc = (len > 0) ? yyjson_read(p, len, 0) : NULL;
    if (!doc) {
      if (reason && reason_cap > 0)
        snprintf(reason, reason_cap, "output is not valid JSON");
      return -1;
    }
    yyjson_doc_free(doc);
  }

  for (i = 0; i < st->validate_contains_count; i++) {
    const char *needle = st->validate_contains[i];
    if (needle && needle[0] && !strstr(body, needle)) {
      if (reason && reason_cap > 0)
        snprintf(reason, reason_cap, "missing required text '%s'", needle);
      return -1;
    }
  }

  if (st->validate_tool && st->validate_tool[0]) {
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *mroot;
    char *args_json = NULL;
    char *vout = NULL;
    size_t vlen = 0;
    int rc;
    if (!mdoc) {
      if (reason && reason_cap > 0) snprintf(reason, reason_cap, "oom building validator args");
      return -1;
    }
    mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);
    yyjson_mut_obj_add_str(mdoc, mroot, "output", body);
    args_json = yyjson_mut_write(mdoc, 0, NULL);
    yyjson_mut_doc_free(mdoc);
    if (!args_json) {
      if (reason && reason_cap > 0) snprintf(reason, reason_cap, "validator args serialize failed");
      return -1;
    }
    rc = neo_dispatch_tool(view, root_real, st->validate_tool, args_json, &vout, &vlen, 0);
    free(args_json);
    if (rc != 0 || (vout && strncmp(vout, "ERROR:", 6) == 0)) {
      if (reason && reason_cap > 0) {
        snprintf(reason, reason_cap, "validator '%s' rejected: %.180s", st->validate_tool,
                 (vout && vout[0]) ? vout : "dispatch failed");
      }
      free(vout);
      return -1;
    }
    free(vout);
  }
  return 0;
}

/*
 * 执行单个 LLM 节点，支持：
 * - 节点级模型别名（st->model）与角色绑定模型（role->model）；
 * - 最低能力档位门控（st->min_tier）：当前模型不达标时自动在模型池寻找达标模型，无达标则拒跑；
 * - 确定性校验（validate_json / validate_contains / validate_tool）+ 局部重试（retry_max）；
 * - 重试耗尽或调用失败后自动升级到更强模型（st->escalate_to）。
 */
static int dag_run_llm_step(const agent_config_t *conf, const char *root_real, const char *dag_name,
                            const dag_step_t *st, dag_out_map_t *map, int *map_n, char **prev_io) {
  const char *ids[DAG_MAX_STEPS];
  const char *texts[DAG_MAX_STEPS];
  const neo_role_t *role = NULL;
  const model_config_t *chosen = NULL;
  const model_config_t *esc_model = NULL;
  char *base_prompt = NULL;
  int i;
  int max_attempts;
  int escalated = 0;
  char fail_reason[256];

  if (st->role && st->role[0]) role = config_find_role(conf, st->role);
  if (st->model && st->model[0])
    chosen = config_find_model(conf, st->model);
  else if (role && role->model && role->model[0])
    chosen = config_find_model(conf, role->model);
  if (!chosen) chosen = &conf->model;

  if (st->escalate_to && st->escalate_to[0])
    esc_model = config_find_model(conf, st->escalate_to);

  /* 能力档位准入门控与认知熔断：优先读取实时 Telemetry 水位，再回退静态 model.tier。 */
  if (st->min_tier >= 0) {
    double live_score = -1.0;
    int from_live = 0;
    int eff_tier = neo_telemetry_effective_tier(conf, chosen, &live_score, &from_live);
    if (eff_tier < st->min_tier) {
      int qual_tier = -1;
      const model_config_t *qual =
          neo_telemetry_pick_model_by_tier(conf, st->min_tier, st->escalate_to, &qual_tier);
      if (!qual) {
        char cur_tier_str[16];
        if (eff_tier >= 0)
          snprintf(cur_tier_str, sizeof(cur_tier_str), "L%d", eff_tier);
        else
          snprintf(cur_tier_str, sizeof(cur_tier_str), "unset");
        fprintf(stderr,
                "neo: DAG:%s step:%s: requires min_tier L%d, current model '%s' is %s and no qualifying model in pool\n",
                dag_name, st->id, st->min_tier,
                chosen->alias ? chosen->alias : (chosen->name ? chosen->name : "?"),
                cur_tier_str);
        neo_events_emit("dag_tier_blocked", 0, 0, st->id);
        if ((conf->dag_runtime.record_dir && conf->dag_runtime.record_dir[0]) ||
            (getenv("NEO_INCIDENT_DIR") && getenv("NEO_INCIDENT_DIR")[0])) {
          char inc_path[PATH_MAX];
          char msg[128];
          snprintf(msg, sizeof(msg), "min_tier L%d not met (current %s)", st->min_tier, cur_tier_str);
          if (neo_govern_record_incident(conf, dag_name, st->id, "llm", chosen, msg,
                                         inc_path, sizeof(inc_path)) == 0)
            fprintf(stderr, "neo: incident saved -> %s\n", inc_path);
        }
        return -1;
      }
      if (from_live) {
        fprintf(stderr,
                "neo: DAG:%s step:%s: cognitive failover (live score=%.1f L%d < L%d) '%s' -> '%s' (L%d)\n",
                dag_name, st->id, live_score, eff_tier, st->min_tier,
                chosen->alias ? chosen->alias : (chosen->name ? chosen->name : "?"),
                qual->alias ? qual->alias : (qual->name ? qual->name : "?"),
                qual_tier);
        neo_events_emit("cognitive_failover", 1, 0, qual->alias ? qual->alias : qual->name);
      } else {
        fprintf(stderr,
                "neo: DAG:%s step:%s: min_tier L%d routed '%s' -> '%s' (L%d)\n",
                dag_name, st->id, st->min_tier,
                chosen->alias ? chosen->alias : (chosen->name ? chosen->name : "?"),
                qual->alias ? qual->alias : (qual->name ? qual->name : "?"),
                qual_tier);
        neo_events_emit("dag_model_route", 1, 0, qual->alias ? qual->alias : qual->name);
      }
      chosen = qual;
    }
  }

  for (i = 0; i < *map_n; i++) {
    ids[i] = map[i].id;
    texts[i] = map[i].text;
  }
  base_prompt = dag_expand_template(st->prompt, *prev_io, ids, texts, *map_n);
  if (!base_prompt) {
    fprintf(stderr, "neo: DAG:%s step:%s: template expand failed\n", dag_name, st->id);
    return -1;
  }
  base_prompt = dag_append_prior_outputs(base_prompt, map, *map_n);

  max_attempts = 1 + (st->retry_max > 0 ? st->retry_max : 0);
  fail_reason[0] = '\0';

  for (;;) {
    int attempt;
    agent_config_t view;
    char sys_buf[16384];
    config_view_with_model(&view, conf, chosen);

    snprintf(sys_buf, sizeof(sys_buf),
             "You are a Neo DAG worker step. Follow the user instruction. "
             "If prior step outputs are included below, treat them as given context and "
             "never ask the human to paste or re-send earlier drafts.");
    if (role && role->prompt) {
      strncat(sys_buf, "\n\n## Role: ", sizeof(sys_buf) - strlen(sys_buf) - 1);
      strncat(sys_buf, role->name ? role->name : "worker", sizeof(sys_buf) - strlen(sys_buf) - 1);
      strncat(sys_buf, "\n\n", sizeof(sys_buf) - strlen(sys_buf) - 1);
      strncat(sys_buf, role->prompt, sizeof(sys_buf) - strlen(sys_buf) - 1);
    }
    config_append_driver_hint(sys_buf, sizeof(sys_buf), &view.model.driver);

    for (attempt = 0; attempt < (escalated ? 1 : max_attempts); attempt++) {
      llm_response_t resp;
      char *call_prompt = NULL;
      int call_rc;
      long call_t0 = neo_events_now_ms();
      long call_ms;

      if (fail_reason[0]) {
        size_t plen = strlen(base_prompt) + strlen(fail_reason) + 192;
        call_prompt = malloc(plen);
        if (!call_prompt) {
          free(base_prompt);
          return -1;
        }
        snprintf(call_prompt, plen,
                 "%s\n\n---\n[Validation feedback]: Previous attempt failed (%s). "
                 "Fix the issue and output only the corrected result.",
                 base_prompt, fail_reason);
      } else {
        call_prompt = strdup(base_prompt);
        if (!call_prompt) {
          free(base_prompt);
          return -1;
        }
      }

      memset(&resp, 0, sizeof(resp));
      if (st->tools_on) {
        call_rc = agent_run_with_tools(&view, sys_buf, NULL, 0, call_prompt, &resp);
      } else {
        call_rc = llm_chat(view.model.base_url, view.model.name, view.model.api_key,
                           view.model.max_tokens, view.model.temperature, sys_buf, call_prompt,
                           &resp);
      }
      call_ms = neo_events_now_ms() - call_t0;
      free(call_prompt);

      if (call_rc != 0) {
        snprintf(fail_reason, sizeof(fail_reason), "llm call failed on model '%s'",
                 view.model.alias ? view.model.alias : (view.model.name ? view.model.name : "?"));
        (void)neo_telemetry_record_passive(conf, &view.model, 0, attempt + 1, call_ms, 0);
        llm_response_free(&resp);
        if (!escalated && attempt + 1 < max_attempts) {
          fprintf(stderr, "neo: DAG:%s step:%s: %s; retry attempt %d/%d\n",
                  dag_name, st->id, fail_reason, attempt + 2, max_attempts);
        }
        continue;
      }

      if (dag_validate_llm_output(&view, root_real, st, resp.data ? resp.data : "",
                                  fail_reason, sizeof(fail_reason)) == 0) {
        (void)neo_telemetry_record_passive(conf, &view.model, 1, attempt + 1, call_ms, 0);
        free(base_prompt);
        dag_map_set(map, map_n, st->id, resp.data ? resp.data : "");
        free(*prev_io);
        *prev_io = resp.data ? strdup(resp.data) : strdup("");
        llm_response_free(&resp);
        return 0;
      }

      (void)neo_telemetry_record_passive(conf, &view.model, 0, attempt + 1, call_ms, 0);
      fprintf(stderr, "neo: DAG:%s step:%s: validation failed (%s)\n", dag_name, st->id,
              fail_reason);
      neo_events_emit("dag_llm_validate_fail", 0, 0, fail_reason);
      llm_response_free(&resp);
      if (!escalated && attempt + 1 < max_attempts) {
        fprintf(stderr, "neo: DAG:%s step:%s: retry attempt %d/%d\n",
                dag_name, st->id, attempt + 2, max_attempts);
      }
    }

    /* 若当前模型重试耗尽且配置了更强的 escalate_to 别名，自动升级尝试一次。 */
    if (!escalated && esc_model && esc_model != chosen) {
      fprintf(stderr, "neo: DAG:%s step:%s: escalating '%s' -> '%s' (%s)\n",
              dag_name, st->id,
              chosen->alias ? chosen->alias : (chosen->name ? chosen->name : "?"),
              esc_model->alias ? esc_model->alias : (esc_model->name ? esc_model->name : "?"),
              fail_reason[0] ? fail_reason : "failed");
      neo_events_emit("dag_llm_escalate", 1, 0,
                      esc_model->alias ? esc_model->alias : esc_model->name);
      chosen = esc_model;
      escalated = 1;
      continue;
    }
    break;
  }

  fprintf(stderr, "neo: DAG:%s step:%s: llm failed (%s)\n", dag_name, st->id,
          fail_reason[0] ? fail_reason : "unknown");
  if ((conf->dag_runtime.record_dir && conf->dag_runtime.record_dir[0]) ||
      (getenv("NEO_INCIDENT_DIR") && getenv("NEO_INCIDENT_DIR")[0])) {
    char inc_path[PATH_MAX];
    if (neo_govern_record_incident(conf, dag_name, st->id, "llm", chosen,
                                   fail_reason[0] ? fail_reason : "llm failed",
                                   inc_path, sizeof(inc_path)) == 0)
      fprintf(stderr, "neo: incident saved -> %s\n", inc_path);
  }
  free(base_prompt);
  return -1;
}

static const dag_step_t *dag_find_step(const dag_t *wf, const char *id) {
  int i;
  for (i = 0; i < wf->step_count; i++) {
    if (wf->steps[i].id && strcmp(wf->steps[i].id, id) == 0) return &wf->steps[i];
  }
  return NULL;
}

static int dag_run_step(const agent_config_t *conf, const char *root_real, const char *dag_name,
                       const dag_t *wf, const dag_step_t *st,
                       dag_out_map_t *map, int *map_n, char **prev_io) {
  int i, iter;
  if (st->type == DAG_STEP_TOOL)
    return dag_run_tool_step(conf, root_real, dag_name, st, map, map_n, prev_io);
  if (st->type == DAG_STEP_LLM)
    return dag_run_llm_step(conf, root_real, dag_name, st, map, map_n, prev_io);
  if (st->type == DAG_STEP_LOOP) {
    for (iter = 0; iter < st->max_iters; iter++) {
      for (i = 0; i < st->over_count; i++) {
        const dag_step_t *inner = dag_find_step(wf, st->over_ids[i]);
        if (!inner) {
          fprintf(stderr, "neo: DAG:%s step:%s: missing over id\n", dag_name, st->id);
          return -1;
        }
        if (dag_run_step(conf, root_real, dag_name, wf, inner, map, map_n, prev_io) != 0)
          return -1;
      }
    }
    return 0;
  }
  if (st->type == DAG_STEP_ROUTE) {
    /* route handled by DAG runner; treat as no-op success if called directly */
    return 0;
  }
  fprintf(stderr, "neo: DAG:%s step:%s: unknown type\n", dag_name, st->id);
  return -1;
}

static int dag_index_of(const dag_t *wf, const char *id) {
  int i;
  for (i = 0; i < wf->step_count; i++) {
    if (wf->steps[i].id && id && strcmp(wf->steps[i].id, id) == 0) return i;
  }
  return -1;
}

static int dag_is_graph_mode(const dag_t *wf) {
  /* 任一 depends_on 或 route 步 → DAG 模式；否则保持线性 + loop。 */
  int i;
  for (i = 0; i < wf->step_count; i++) {
    if (wf->steps[i].depends_count > 0) return 1;
    if (wf->steps[i].type == DAG_STEP_ROUTE) return 1;
  }
  return 0;
}

/* Kahn 拓扑排序；遇环返回 -1。order[] 为步骤下标。 */
static int dag_topo_sort(const dag_t *wf, int *order, int *order_n) {
  int n = wf->step_count;
  int indeg[DAG_MAX_STEPS];
  int i, j, left;
  if (n > DAG_MAX_STEPS) return -1;
  memset(indeg, 0, sizeof(indeg));
  for (i = 0; i < n; i++) {
    for (j = 0; j < wf->steps[i].depends_count; j++) {
      if (dag_index_of(wf, wf->steps[i].depends_on[j]) < 0) return -1;
      indeg[i]++;
    }
  }
  *order_n = 0;
  left = n;
  while (left > 0) {
    int picked = -1;
    for (i = 0; i < n; i++) {
      if (indeg[i] == 0) {
        picked = i;
        break;
      }
    }
    if (picked < 0) {
      fprintf(stderr, "neo: DAG:%s: dependency cycle\n", wf->name);
      return -1;
    }
    order[(*order_n)++] = picked;
    indeg[picked] = -1;
    left--;
    for (i = 0; i < n; i++) {
      for (j = 0; j < wf->steps[i].depends_count; j++) {
        int d = dag_index_of(wf, wf->steps[i].depends_on[j]);
        if (d == picked && indeg[i] > 0) indeg[i]--;
      }
    }
  }
  return 0;
}

static void dag_mark_skip_ids(const dag_t *wf, int *skip, char **ids, int nids) {
  int i, idx;
  for (i = 0; i < nids; i++) {
    idx = dag_index_of(wf, ids[i]);
    if (idx >= 0) skip[idx] = 1;
  }
}

/* 续跑跳过已完成的 route 时，按当时写下的标签重新 skip 未选分支。 */
static void dag_reapply_route(const dag_t *wf, const dag_step_t *st, const char *label, int *skip) {
  int i, sel;
  if (!st || !label) return;
  if (st->route_case_count > 0) {
    sel = -1;
    if (strncmp(label, "case:", 5) == 0 && strcmp(label, "case:none") != 0) sel = atoi(label + 5);
    for (i = 0; i < st->route_case_count; i++) {
      if (i == sel) continue;
      dag_mark_skip_ids(wf, skip, st->route_cases[i].then_ids, st->route_cases[i].then_count);
    }
    return;
  }
  if (strcmp(label, "then") == 0)
    dag_mark_skip_ids(wf, skip, st->route_else, st->route_else_count);
  else
    dag_mark_skip_ids(wf, skip, st->route_then, st->route_then_count);
}

static int dag_run_graph(const agent_config_t *conf, const char *root_real, const dag_t *wf,
                      char **out_text, int verbose) {
  /* DAG 执行：拓扑序串行。route 命中则 skip 另一侧分支；
   * 汇合步仅当「全部 depends_on 都被 skip」时才 skip（一侧跑通仍执行）。 */
  int order[DAG_MAX_STEPS];
  int order_n = 0;
  int skip[DAG_MAX_STEPS];
  dag_out_map_t map[DAG_MAX_STEPS];
  int map_n = 0;
  char *prev = NULL;
  int oi, i, j;

  memset(skip, 0, sizeof(skip));
  memset(map, 0, sizeof(map));
  if (dag_ckpt_load(conf, wf->name, map, &map_n, &prev) != 0) return -1;
  if (dag_topo_sort(wf, order, &order_n) != 0) return -1;

  for (oi = 0; oi < order_n; oi++) {
    int idx = order[oi];
    const dag_step_t *st = &wf->steps[idx];
    int dep_all_skipped = 1;
    int has_dep = 0;

    for (j = 0; j < st->depends_count; j++) {
      int d = dag_index_of(wf, st->depends_on[j]);
      if (d < 0) continue;
      has_dep = 1;
      if (!skip[d]) dep_all_skipped = 0;
    }
    /* 路由汇合：只有依赖全部被 skip 才 skip 本步；任一依赖跑过则继续。 */
    if (has_dep && dep_all_skipped) {
      char kind[96];
      skip[idx] = 1;
      dag_step_kind(st, kind, sizeof(kind));
      if (verbose)
        fprintf(stderr, "neo: step end   dag=%s id=%s %s status=skip\n", wf->name,
                st->id ? st->id : "?", kind);
      continue;
    }
    if (skip[idx]) {
      char kind[96];
      dag_step_kind(st, kind, sizeof(kind));
      dag_emit_step_event("dag_step_skip", wf->name, st, 1, 0);
      if (verbose)
        fprintf(stderr, "neo: step end   dag=%s id=%s %s status=skip\n", wf->name,
                st->id ? st->id : "?", kind);
      continue;
    }

    if (dag_take_restored(map, map_n, st->id, &prev)) {
      if (st->type == DAG_STEP_ROUTE)
        dag_reapply_route(wf, st, dag_map_text(map, map_n, st->id), skip);
      if (verbose)
        fprintf(stderr, "neo: step end   dag=%s id=%s status=resume\n", wf->name,
                st->id ? st->id : "?");
      dag_emit_step_event("dag_step_skip", wf->name, st, 1, 0);
      continue;
    }

    if (st->type == DAG_STEP_ROUTE) {
      const char *ids[DAG_MAX_STEPS];
      const char *texts[DAG_MAX_STEPS];
      char *expanded;
      char kind[96];
      long t0 = neo_events_now_ms();
      int hit = 0;
      int sel = -1;
      dag_emit_step_event("dag_step_start", wf->name, st, 1, 0);
      for (i = 0; i < map_n; i++) {
        ids[i] = map[i].id;
        texts[i] = map[i].text;
      }
      expanded = dag_expand_template(st->route_on, prev, ids, texts, map_n);
      if (!expanded) {
        fprintf(stderr, "neo: DAG:%s step:%s: route on expand failed\n", wf->name, st->id);
        dag_emit_step_event("dag_step_end", wf->name, st, 0, neo_events_now_ms() - t0);
        dag_map_free(map, map_n);
        free(prev);
        return -1;
      }
      dag_step_kind(st, kind, sizeof(kind));
      if (st->route_case_count > 0) {
        /* 多路 cases：选中一支，skip 其余支的 then[] */
        sel = dag_route_select_case(st, expanded);
        for (i = 0; i < st->route_case_count; i++) {
          if (i == sel) continue;
          dag_mark_skip_ids(wf, skip, st->route_cases[i].then_ids, st->route_cases[i].then_count);
        }
        if (verbose)
          fprintf(stderr, "neo: step end   dag=%s id=%s %s case=%d status=ok\n", wf->name,
                  st->id ? st->id : "?", kind, sel);
        {
          char label[32];
          if (sel >= 0)
            snprintf(label, sizeof(label), "case:%d", sel);
          else
            snprintf(label, sizeof(label), "case:none");
          dag_map_set(map, &map_n, st->id, label);
        }
      } else {
        if (st->route_match && st->route_match[0] && strstr(expanded, st->route_match))
          hit = 1;
        if (verbose)
          fprintf(stderr, "neo: step end   dag=%s id=%s %s hit=%d status=ok\n", wf->name,
                  st->id ? st->id : "?", kind, hit);
        if (hit)
          dag_mark_skip_ids(wf, skip, st->route_else, st->route_else_count);
        else
          dag_mark_skip_ids(wf, skip, st->route_then, st->route_then_count);
        dag_map_set(map, &map_n, st->id, hit ? "then" : "else");
      }
      free(expanded);
      dag_ckpt_save(conf, wf->name, map, map_n);
      dag_say(st, "完成");
      dag_emit_step_event("dag_step_end", wf->name, st, 1, neo_events_now_ms() - t0);
      continue;
    }

    {
      char kind[96];
      char detail[160];
      long t0;
      int step_rc;
      dag_step_kind(st, kind, sizeof(kind));
      snprintf(detail, sizeof(detail), "%s:%s", wf->name ? wf->name : "?",
               st->id ? st->id : "?");
      neo_run_record_set_step(st->id);
      dag_say(st, "完成");
      t0 = neo_events_now_ms();
      dag_emit_step_event("dag_step_start", wf->name, st, 1, 0);
      step_rc = dag_run_step(conf, root_real, wf->name, wf, st, map, &map_n, &prev);
      {
        long elapsed = neo_events_now_ms() - t0;
        neo_events_emit("dag_step", step_rc == 0, elapsed, detail);
        dag_emit_step_event("dag_step_end", wf->name, st, step_rc == 0, elapsed);
      }
      if (step_rc != 0) {
        fprintf(stderr, "    失败\n");
        fprintf(stderr, "neo: step end   dag=%s id=%s %s status=fail\n", wf->name,
                st->id ? st->id : "?", kind);
        neo_events_emit("error", 0, 0, detail);
        dag_map_free(map, map_n);
        free(prev);
        return -1;
      }
      (void)verbose;
      dag_ckpt_save(conf, wf->name, map, map_n);
    }
  }

  *out_text = prev ? prev : strdup("");
  dag_map_free(map, map_n);
  return 0;
}

/*
 * 解析 dag->requires（JSON 数组文本或单个能力名），逐个查矩阵。
 * 不做 PATH/模糊匹配；缺省或空串视为无依赖。
 */
int dag_check_requires(const agent_config_t *conf, const char *cmd, const dag_t *dag) {
  capability_matrix_t mx;
  const char *c;
  const char *req;
  const char *dname;
  int n_miss = 0;

  if (!conf || !dag) return -1;
  c = (cmd && cmd[0]) ? cmd : "dag";
  dname = (dag->name && dag->name[0]) ? dag->name : "?";
  req = dag->requires;
  if (!req || !req[0]) return 0;

  capability_matrix_init(&mx);
  if (capability_matrix_build_from_config(&mx, conf) != 0) {
    capability_matrix_free(&mx);
    fprintf(stderr, "neo %s: cannot build Capability Matrix to check requires for DAG '%s'\n",
            c, dname);
    return -1;
  }

  if (req[0] == '[') {
    yyjson_doc *doc = yyjson_read(req, strlen(req), 0);
    yyjson_val *arr, *el;
    size_t idx, max;
    if (!doc || !(arr = yyjson_doc_get_root(doc)) || !yyjson_is_arr(arr)) {
      fprintf(stderr, "neo %s: DAG '%s' has invalid requires (want JSON string array)\n",
              c, dname);
      if (doc) yyjson_doc_free(doc);
      capability_matrix_free(&mx);
      return -1;
    }
    yyjson_arr_foreach(arr, idx, max, el) {
      const char *nm;
      if (!yyjson_is_str(el)) {
        fprintf(stderr, "neo %s: DAG '%s' requires entry must be string\n", c, dname);
        n_miss++;
        continue;
      }
      nm = yyjson_get_str(el);
      if (!nm || !nm[0]) continue;
      if (!capability_matrix_find(&mx, nm)) {
        fprintf(stderr,
                "neo %s: DAG '%s' missing required capability '%s' "
                "(not in Capability Matrix or not enabled)\n",
                c, dname, nm);
        n_miss++;
      }
    }
    yyjson_doc_free(doc);
  } else {
    /* 单名字符串形式 */
    if (!capability_matrix_find(&mx, req)) {
      fprintf(stderr,
              "neo %s: DAG '%s' missing required capability '%s' "
              "(not in Capability Matrix or not enabled)\n",
              c, dname, req);
      n_miss = 1;
    }
  }

  capability_matrix_free(&mx);
  return n_miss;
}

int dag_run(const agent_config_t *conf, const char *dag_name, char **out_text,
                 int verbose) {
  const dag_t *wf;
  char root_real[PATH_MAX];
  const char *root;
  dag_out_map_t map[DAG_MAX_STEPS];
  int map_n = 0;
  char *prev = NULL;
  int i;

  if (out_text) *out_text = NULL;
  if (!conf || !dag_name || !out_text) return -1;
  wf = config_find_dag(conf, dag_name);
  if (!wf) {
    fprintf(stderr, "neo: unknown DAG '%s'\n", dag_name);
    if (conf->dag_count > 0) {
      fprintf(stderr, "neo: available:");
      for (i = 0; i < conf->dag_count; i++)
        fprintf(stderr, " %s", conf->dags[i].name ? conf->dags[i].name : "?");
      fprintf(stderr, "\n");
    }
    return -1;
  }
  /* 执行前预检 requires：缺能力则拒绝跑图（plan/run/dag 共用此入口）。 */
  if (dag_check_requires(conf, "run", wf) != 0) {
    neo_events_emit("error", 0, 0, dag_name);
    return -1;
  }
  g_dag_step_n = 0;
  neo_events_emit("session_start", 1, 0, dag_name);
  g_dag_resume = 0;
  if (conf->dag_runtime.resume) {
    if (!conf->dag_runtime.record_dir || !conf->dag_runtime.record_dir[0])
      fprintf(stderr, "neo: dag.resume requires dag.record_dir\n");
    else
      g_dag_resume = 1;
  }
  neo_run_record_begin(conf->dag_runtime.record_dir, dag_name);

#if !defined(__APPLE__) && !defined(__linux__)
  fprintf(stderr, "neo: DAG not supported on this platform\n");
  return -1;
#else
  root = (conf->tools.root && conf->tools.root[0]) ? conf->tools.root : ".";
  if (!realpath(root, root_real)) {
    fprintf(stderr, "neo: tools.root realpath failed\n");
    neo_events_emit("error", 0, 0, "tools.root realpath");
    neo_run_record_end(0);
    g_dag_resume = 0;
    return -1;
  }

  if (dag_is_graph_mode(wf))
    {
      int r = dag_run_graph(conf, root_real, wf, out_text, verbose);
      if (r == 0) {
        dag_present(wf->name, out_text);
        fprintf(stderr, "neo: run done dag=%s status=ok\n", wf->name);
        dag_ckpt_clear(conf, wf->name);
      }
      neo_run_record_end(r == 0);
      g_dag_resume = 0;
      return r;
    }

  memset(map, 0, sizeof(map));
  if (dag_ckpt_load(conf, wf->name, map, &map_n, &prev) != 0) {
    neo_run_record_end(0);
    g_dag_resume = 0;
    return -1;
  }

  /* Legacy: steps referenced by a loop's over are definition-only until the loop runs them. */
  for (i = 0; i < wf->step_count; i++) {
    int skip = 0;
    int j, k;
    if (wf->steps[i].type == DAG_STEP_LOOP) {
      char kind[96];
      char detail[160];
      long t0;
      int step_rc;
      if (dag_take_restored(map, map_n, wf->steps[i].id, &prev)) {
        if (verbose)
          fprintf(stderr, "neo: step end   dag=%s id=%s status=resume\n", wf->name,
                  wf->steps[i].id ? wf->steps[i].id : "?");
        continue;
      }
      dag_step_kind(&wf->steps[i], kind, sizeof(kind));
      snprintf(detail, sizeof(detail), "%s:%s", wf->name ? wf->name : "?",
               wf->steps[i].id ? wf->steps[i].id : "?");
      neo_run_record_set_step(wf->steps[i].id);
      dag_say(&wf->steps[i], "完成");
      t0 = neo_events_now_ms();
      dag_emit_step_event("dag_step_start", wf->name, &wf->steps[i], 1, 0);
      step_rc = dag_run_step(conf, root_real, wf->name, wf, &wf->steps[i], map, &map_n, &prev);
      {
        long elapsed = neo_events_now_ms() - t0;
        neo_events_emit("dag_step", step_rc == 0, elapsed, detail);
        dag_emit_step_event("dag_step_end", wf->name, &wf->steps[i], step_rc == 0, elapsed);
      }
      if (step_rc != 0) {
        fprintf(stderr, "    失败\n");
        fprintf(stderr, "neo: step end   dag=%s id=%s %s status=fail\n", wf->name,
                wf->steps[i].id ? wf->steps[i].id : "?", kind);
        neo_events_emit("error", 0, 0, detail);
        dag_map_free(map, map_n);
        free(prev);
        neo_run_record_end(0);
        g_dag_resume = 0;
        return -1;
      }
      dag_ckpt_save(conf, wf->name, map, map_n);
      continue;
    }
    for (j = 0; j < wf->step_count; j++) {
      if (wf->steps[j].type != DAG_STEP_LOOP) continue;
      for (k = 0; k < wf->steps[j].over_count; k++) {
        if (wf->steps[j].over_ids[k] && wf->steps[i].id &&
            strcmp(wf->steps[j].over_ids[k], wf->steps[i].id) == 0)
          skip = 1;
      }
    }
    if (skip) continue;
    if (dag_take_restored(map, map_n, wf->steps[i].id, &prev)) {
      if (verbose)
        fprintf(stderr, "neo: step end   dag=%s id=%s status=resume\n", wf->name,
                wf->steps[i].id ? wf->steps[i].id : "?");
      continue;
    }
    {
      char kind[96];
      char detail[160];
      long t0;
      int step_rc;
      dag_step_kind(&wf->steps[i], kind, sizeof(kind));
      snprintf(detail, sizeof(detail), "%s:%s", wf->name ? wf->name : "?",
               wf->steps[i].id ? wf->steps[i].id : "?");
      neo_run_record_set_step(wf->steps[i].id);
      dag_say(&wf->steps[i], "完成");
      t0 = neo_events_now_ms();
      dag_emit_step_event("dag_step_start", wf->name, &wf->steps[i], 1, 0);
      step_rc = dag_run_step(conf, root_real, wf->name, wf, &wf->steps[i], map, &map_n, &prev);
      {
        long elapsed = neo_events_now_ms() - t0;
        neo_events_emit("dag_step", step_rc == 0, elapsed, detail);
        dag_emit_step_event("dag_step_end", wf->name, &wf->steps[i], step_rc == 0, elapsed);
      }
      if (step_rc != 0) {
        fprintf(stderr, "    失败\n");
        fprintf(stderr, "neo: step end   dag=%s id=%s %s status=fail\n", wf->name,
                wf->steps[i].id ? wf->steps[i].id : "?", kind);
        neo_events_emit("error", 0, 0, detail);
        dag_map_free(map, map_n);
        free(prev);
        neo_run_record_end(0);
        g_dag_resume = 0;
        return -1;
      }
      dag_ckpt_save(conf, wf->name, map, map_n);
      (void)verbose;
    }
  }

  *out_text = prev ? prev : strdup("");
  dag_map_free(map, map_n);
  dag_ckpt_clear(conf, wf->name);
  neo_run_record_end(1);
  g_dag_resume = 0;
  dag_present(wf->name, out_text);
  fprintf(stderr, "neo: run done dag=%s status=ok\n", wf->name);
  return 0;
#endif
}
