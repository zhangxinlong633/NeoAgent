/*
 * 反应式工具循环与本地 builtin：按 Capability Matrix 名分发。
 * 路径必须落在 root 的 realpath 之下；禁止绝对路径与 ".." 段。
 */
#include "agent_tools.h"
#include "capability_dir.h"
#include "capability_matrix.h"
#include "command_tools.h"
#include "mcp_stdio.h"
#include "neo_events.h"
#include "neo_http.h"
#include "neo_memory.h"
#include "tool_guard.h"
#include "yyjson.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#if defined(__APPLE__) || defined(__linux__)
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define NEO_MAX_TOOLS_PER_TURN 16
#define NEO_BODY_INIT (256 * 1024)

typedef struct {
  char *s;
  size_t len;
  size_t cap;
} NeoBuf;

typedef struct {
  char *id;
  char *name;
  char *arguments; /* JSON object as string */
} NeoToolCall;

static void neo_buf_free(NeoBuf *b) {
  free(b->s);
  b->s = NULL;
  b->len = b->cap = 0;
}

static int neo_buf_reserve(NeoBuf *b, size_t add) {
  size_t need = b->len + add + 1;
  if (need <= b->cap) return 0;
  size_t nc = b->cap ? b->cap : NEO_BODY_INIT;
  while (nc < need) {
    if (nc > (SIZE_MAX / 2)) return -1;
    nc *= 2;
  }
  char *p = realloc(b->s, nc);
  if (!p) return -1;
  b->s = p;
  b->cap = nc;
  /* len 为 0 时也要是合法 C 字符串。调用方用 n==0 表示 strlen，不能扫到未初始化字节。 */
  if (b->len < b->cap) b->s[b->len] = '\0';
  return 0;
}

static int neo_buf_append(NeoBuf *b, const char *frag, size_t n) {
  if (!frag) return 0;
  if (n == 0) n = strlen(frag);
  if (neo_buf_reserve(b, n) != 0) return -1;
  memcpy(b->s + b->len, frag, n);
  b->len += n;
  b->s[b->len] = '\0';
  return 0;
}

static void neo_json_escape(const char *in, NeoBuf *b) {
  const unsigned char *p;
  if (!in) return;
  p = (const unsigned char *)in;
  while (*p) {
    int n = 1;
    unsigned char c = p[0];
    /* 残缺 UTF-8 不写入 JSON，避免网关报 invalid unicode code point。 */
    if (c < 0x80) {
      n = 1;
    } else if ((c & 0xe0) == 0xc0 && p[1] && (p[1] & 0xc0) == 0x80 && c >= 0xc2) {
      n = 2;
    } else if ((c & 0xf0) == 0xe0 && p[1] && p[2] && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
      n = 3;
    } else if ((c & 0xf8) == 0xf0 && c <= 0xf4 && p[1] && p[2] && p[3] &&
               (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 && (p[3] & 0xc0) == 0x80) {
      n = 4;
    } else {
      p++;
      continue;
    }
    if (n == 1) {
      char esc[8];
      if (c == '\\' || c == '"' || c == '\n' || c == '\r' || c == '\t') {
        esc[0] = '\\';
        esc[1] = (c == '\n') ? 'n' : (c == '\r') ? 'r' : (c == '\t') ? 't' : (char)c;
        esc[2] = '\0';
        neo_buf_append(b, esc, 2);
      } else if (c < 0x20) {
        snprintf(esc, sizeof(esc), "\\u%04x", c);
        neo_buf_append(b, esc, 0);
      } else {
        esc[0] = (char)c;
        neo_buf_append(b, esc, 1);
      }
    } else {
      neo_buf_append(b, (const char *)p, (size_t)n);
    }
    p += n;
  }
}

static int neo_build_tools_json(NeoBuf *b, const agent_config_t *conf) {
  capability_matrix_t m;
  char *json;
  int r;
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, conf) != 0) {
    capability_matrix_free(&m);
    return -1;
  }
  json = capability_matrix_tools_json(&m);
  capability_matrix_free(&m);
  if (!json) return -1;
  r = neo_buf_append(b, json, 0);
  free(json);
  return r;
}

static char *yy_strdup_val(yyjson_val *v) {
  const char *s;
  size_t n;
  char *o;
  if (!yyjson_is_str(v)) return NULL;
  s = yyjson_get_str(v);
  n = yyjson_get_len(v);
  o = malloc(n + 1);
  if (!o) return NULL;
  memcpy(o, s ? s : "", n);
  o[n] = '\0';
  return o;
}

static int extract_string_field(const char *obj, const char *key, char *out, size_t out_cap) {
  yyjson_doc *doc;
  yyjson_val *root, *v;
  const char *s;
  size_t n;
  if (!obj || !key || !out || out_cap == 0) return -1;
  doc = yyjson_read(obj, strlen(obj), 0);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(root, key);
  if (!yyjson_is_str(v)) {
    yyjson_doc_free(doc);
    return -1;
  }
  s = yyjson_get_str(v);
  n = yyjson_get_len(v);
  if (n >= out_cap) {
    yyjson_doc_free(doc);
    return -1;
  }
  memcpy(out, s ? s : "", n);
  out[n] = '\0';
  yyjson_doc_free(doc);
  return 0;
}

/* Optional boolean; missing key → *out_val unchanged; returns 0 on ok/-1 on bad type. */
static int extract_bool_field_opt(const char *obj, const char *key, int *out_val) {
  yyjson_doc *doc;
  yyjson_val *root, *v;
  if (!obj || !key || !out_val) return -1;
  doc = yyjson_read(obj, strlen(obj), 0);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  v = yyjson_obj_get(root, key);
  if (!v) {
    yyjson_doc_free(doc);
    return 0;
  }
  if (!yyjson_is_bool(v)) {
    yyjson_doc_free(doc);
    return -1;
  }
  *out_val = yyjson_get_bool(v) ? 1 : 0;
  yyjson_doc_free(doc);
  return 0;
}

static yyjson_val *choice0_message(yyjson_val *root) {
  yyjson_val *choices, *c0, *msg;
  choices = yyjson_obj_get(root, "choices");
  if (!yyjson_is_arr(choices) || yyjson_arr_size(choices) < 1) return NULL;
  c0 = yyjson_arr_get(choices, 0);
  msg = yyjson_obj_get(c0, "message");
  return yyjson_is_obj(msg) ? msg : NULL;
}

static int msg_content_to_llm(yyjson_val *msg, llm_response_t *out) {
  yyjson_val *content;
  out->data = NULL;
  out->size = 0;
  if (!msg) return -1;
  content = yyjson_obj_get(msg, "content");
  if (!content || yyjson_is_null(content)) {
    out->data = malloc(1);
    if (!out->data) return -1;
    out->data[0] = '\0';
    out->size = 0;
    return 0;
  }
  if (!yyjson_is_str(content)) return -1;
  out->data = yy_strdup_val(content);
  if (!out->data) return -1;
  out->size = strlen(out->data);
  return 0;
}

static void neo_tool_calls_free(NeoToolCall *tc, int n) {
  int i;
  for (i = 0; i < n; i++) {
    free(tc[i].id);
    free(tc[i].name);
    free(tc[i].arguments);
  }
}

static int parse_tool_calls_yy(yyjson_val *msg, NeoToolCall *out, int *out_n) {
  yyjson_val *tc, *el;
  size_t i, n;
  *out_n = 0;
  if (!msg) return -1;
  tc = yyjson_obj_get(msg, "tool_calls");
  if (!yyjson_is_arr(tc)) return -1;
  n = yyjson_arr_size(tc);
  if (n > (size_t)NEO_MAX_TOOLS_PER_TURN)
    capability_warn_tool_truncation(n, NEO_MAX_TOOLS_PER_TURN, stderr);
  for (i = 0; i < n && *out_n < NEO_MAX_TOOLS_PER_TURN; i++) {
    NeoToolCall *t;
    yyjson_val *fn, *args;
    el = yyjson_arr_get(tc, i);
    if (!yyjson_is_obj(el)) return -1;
    t = &out[*out_n];
    t->id = t->name = t->arguments = NULL;
    t->id = yy_strdup_val(yyjson_obj_get(el, "id"));
    fn = yyjson_obj_get(el, "function");
    if (yyjson_is_obj(fn)) {
      t->name = yy_strdup_val(yyjson_obj_get(fn, "name"));
      args = yyjson_obj_get(fn, "arguments");
      if (yyjson_is_str(args)) {
        t->arguments = yy_strdup_val(args);
      } else if (yyjson_is_obj(args) || yyjson_is_arr(args)) {
        t->arguments = yyjson_val_write(args, 0, NULL);
      }
    }
    if (t->id && t->name && t->arguments) {
      (*out_n)++;
    } else {
      free(t->id);
      free(t->name);
      free(t->arguments);
      t->id = t->name = t->arguments = NULL;
    }
  }
  return 0;
}

static int append_message_json(yyjson_val *msg, NeoBuf *dst) {
  char *s = yyjson_val_write(msg, 0, NULL);
  int r;
  if (!s) return -1;
  r = neo_buf_append(dst, s, strlen(s));
  free(s);
  return r;
}

#if defined(__APPLE__) || defined(__linux__)
static int path_is_safe_rel(const char *rel) {
  if (!rel || !rel[0] || rel[0] == '/') return 0;
  if (strstr(rel, "..")) return 0;
  return 1;
}

static int resolve_under_root(const char *root_real, const char *rel, char *full, size_t full_cap) {
  /* 相对路径拼到 root 下并用 realpath 校验前缀，防止逃出沙箱。
   * 新文件尚不存在时：校验父目录仍在 root 内。 */
  if (!path_is_safe_rel(rel)) return -1;
  if (snprintf(full, full_cap, "%s/%s", root_real, rel) >= (int)full_cap) return -1;
  char resolved[PATH_MAX];
  if (realpath(full, resolved)) {
    size_t lr = strlen(root_real);
    if (strncmp(resolved, root_real, lr) != 0) return -1;
    if (resolved[lr] != '\0' && resolved[lr] != '/') return -1;
    strncpy(full, resolved, full_cap - 1);
    full[full_cap - 1] = '\0';
    return 0;
  }
  /* New file: ensure parent directory is under root */
  char relcopy[PATH_MAX];
  if (strlen(rel) >= sizeof(relcopy)) return -1;
  strcpy(relcopy, rel);
  char *slash = strrchr(relcopy, '/');
  if (!slash) {
    strncpy(full, root_real, full_cap - 1);
    full[full_cap - 1] = '\0';
    strncat(full, "/", full_cap - strlen(full) - 1);
    strncat(full, rel, full_cap - strlen(full) - 1);
    return 0;
  }
  *slash = '\0';
  char parent_full[PATH_MAX];
  if (snprintf(parent_full, sizeof(parent_full), "%s/%s", root_real, relcopy) >= (int)sizeof(parent_full)) return -1;
  if (!realpath(parent_full, resolved)) return -1;
  size_t lr = strlen(root_real);
  if (strncmp(resolved, root_real, lr) != 0) return -1;
  if (resolved[lr] != '\0' && resolved[lr] != '/') return -1;
  if (snprintf(full, full_cap, "%s/%s", root_real, rel) >= (int)full_cap) return -1;
  return 0;
}
#else
static int resolve_under_root(const char *root_real, const char *rel, char *full, size_t full_cap) {
  (void)root_real;
  (void)rel;
  (void)full;
  (void)full_cap;
  return -1;
}
#endif

static int neo_host_eq_ci(const char *a, const char *b) {
  for (;;) {
    unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
    if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
    if (ca != cb) return 0;
    if (ca == '\0') return 1;
    a++;
    b++;
  }
}

static int http_host_in_allowlist(const char *host, const char *csv) {
  char buf[512];
  char *saveptr = NULL;
  size_t n = strlen(csv);
  if (n == 0 || n >= sizeof(buf)) return 0;
  memcpy(buf, csv, n + 1);
  for (char *tok = strtok_r(buf, ",", &saveptr); tok != NULL; tok = strtok_r(NULL, ",", &saveptr)) {
    while (*tok == ' ' || *tok == '\t') tok++;
    {
      char *e = tok + strlen(tok);
      while (e > tok && (e[-1] == ' ' || e[-1] == '\t')) {
        e--;
        *e = '\0';
      }
    }
    if (*tok != '\0' && neo_host_eq_ci(tok, host)) return 1;
  }
  return 0;
}

static int url_https_extract_host(const char *url, char *host, size_t hostcap) {
  const char *p;
  const char *at;
  const char *slash;
  const char *end;
  size_t n;
  if (strncmp(url, "https://", 8) != 0) return -1;
  p = url + 8;
  at = strchr(p, '@');
  slash = strchr(p, '/');
  if (at != NULL && (slash == NULL || at < slash)) p = at + 1;
  end = p;
  while (*end != '\0' && *end != '/' && *end != '?' && *end != '#') end++;
  n = (size_t)(end - p);
  if (n == 0 || n >= hostcap) return -1;
  memcpy(host, p, n);
  host[n] = '\0';
  {
    char *c = strchr(host, ':');
    if (c) *c = '\0';
  }
  if (host[0] == '[') return -1;
  return 0;
}

static int tool_http_get(const agent_config_t *conf, const char *args_json, NeoBuf *result) {
  char urlbuf[2048];
  char host[256];
  neo_http_response_t hr;
  size_t max_bytes;
  if (!conf->tools.http_fetch_enabled || conf->tools.http_allow_hosts == NULL || conf->tools.http_allow_hosts[0] == '\0')
    return neo_buf_append(result, "ERROR: http_get disabled (set http_fetch_enabled: true and http_allow_hosts)", 0);
  if (extract_string_field(args_json, "url", urlbuf, sizeof(urlbuf)) != 0)
    return neo_buf_append(result, "ERROR: missing url", 0);
  if (url_https_extract_host(urlbuf, host, sizeof(host)) != 0)
    return neo_buf_append(result, "ERROR: url must be https://hostname/... (no IPv6 literal)", 0);
  if (!http_host_in_allowlist(host, conf->tools.http_allow_hosts))
    return neo_buf_append(result, "ERROR: host not in tools.http_allow_hosts", 0);

  max_bytes = (size_t)(conf->tools.http_fetch_max_bytes > 0 ? conf->tools.http_fetch_max_bytes : 262144);
  memset(&hr, 0, sizeof(hr));
  if (neo_http_get(urlbuf, max_bytes, 30, &hr) != 0) {
    neo_http_response_free(&hr);
    return neo_buf_append(result, "ERROR: http request failed", 0);
  }
  neo_buf_append(result, "HTTP ", 0);
  {
    char nb[40];
    snprintf(nb, sizeof(nb), "%ld\n", hr.status);
    neo_buf_append(result, nb, strlen(nb));
  }
  if (hr.body && hr.body_len > 0) neo_buf_append(result, hr.body, hr.body_len);
  if (max_bytes > 0 && hr.body_len >= max_bytes) neo_buf_append(result, "\n...[truncated]", 0);
  neo_http_response_free(&hr);
  return 0;
}

#if defined(__APPLE__) || defined(__linux__)
static int tool_list_dir(const agent_config_t *conf, const char *root_real, const char *args_json, NeoBuf *result) {
  char rel[PATH_MAX];
  char full[PATH_MAX];
  struct stat st;
  int cap;
  int n;
  DIR *d;
  struct dirent *e;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0)
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode))
    return neo_buf_append(result, "ERROR: not a directory", 0);
  cap = conf->tools.list_dir_max_entries > 0 ? conf->tools.list_dir_max_entries : 256;
  d = opendir(full);
  if (!d) {
    neo_buf_append(result, "ERROR: opendir: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  n = 0;
  while ((e = readdir(d)) != NULL && n < cap) {
    if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
      continue;
    if (neo_buf_append(result, e->d_name, strlen(e->d_name)) != 0) {
      closedir(d);
      return -1;
    }
    if (neo_buf_append(result, "\n", 1) != 0) {
      closedir(d);
      return -1;
    }
    n++;
  }
  closedir(d);
  return 0;
}

static int grep_name_ok(const char *name, const char *glob) {
  size_t nl, gl;
  if (!glob || !glob[0]) return 1;
  if (!name) return 0;
  nl = strlen(name);
  gl = strlen(glob);
  if (glob[0] == '*' && gl > 1) {
    const char *suf = glob + 1;
    size_t sl = strlen(suf);
    return nl >= sl && strcmp(name + nl - sl, suf) == 0;
  }
  if (gl > 0 && glob[gl - 1] == '*') {
    return strncmp(name, glob, gl - 1) == 0;
  }
  return strcmp(name, glob) == 0;
}

static int grep_file(const char *full, const char *rel_display, const char *pattern, int *left,
                     NeoBuf *result) {
  FILE *f;
  char line[4096];
  int lineno = 0;
  if (*left <= 0) return 0;
  f = fopen(full, "rb");
  if (!f) return 0;
  while (*left > 0 && fgets(line, sizeof(line), f)) {
    lineno++;
    if (strstr(line, pattern)) {
      char hdr[PATH_MAX + 64];
      size_t L = strlen(line);
      while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = '\0';
      snprintf(hdr, sizeof(hdr), "%s:%d:", rel_display, lineno);
      if (neo_buf_append(result, hdr, 0) != 0 || neo_buf_append(result, line, 0) != 0 ||
          neo_buf_append(result, "\n", 1) != 0) {
        fclose(f);
        return -1;
      }
      (*left)--;
    }
  }
  fclose(f);
  return 0;
}

static int grep_walk(const char *root_real, const char *rel, const char *pattern, const char *glob,
                     int *left, int depth, NeoBuf *result) {
  char full[PATH_MAX];
  DIR *d;
  struct dirent *e;
  struct stat st;
  if (*left <= 0 || depth > 8) return 0;
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) return 0;
  if (stat(full, &st) != 0) return 0;
  if (S_ISREG(st.st_mode)) {
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    if (!grep_name_ok(base, glob)) return 0;
    return grep_file(full, rel, pattern, left, result);
  }
  if (!S_ISDIR(st.st_mode)) return 0;
  d = opendir(full);
  if (!d) return 0;
  while (*left > 0 && (e = readdir(d)) != NULL) {
    char child_rel[PATH_MAX];
    if (e->d_name[0] == '.') continue;
    if (snprintf(child_rel, sizeof(child_rel), "%s/%s", strcmp(rel, ".") == 0 ? "." : rel, e->d_name) >=
        (int)sizeof(child_rel))
      continue;
    /* normalize "./foo" */
    if (strncmp(child_rel, "./", 2) == 0) {
      if (grep_walk(root_real, child_rel + 2, pattern, glob, left, depth + 1, result) != 0) {
        closedir(d);
        return -1;
      }
    } else if (grep_walk(root_real, child_rel, pattern, glob, left, depth + 1, result) != 0) {
      closedir(d);
      return -1;
    }
  }
  closedir(d);
  return 0;
}

static int tool_grep(const agent_config_t *conf, const char *root_real, const char *args_json,
                     NeoBuf *result) {
  char pattern[512];
  char path[PATH_MAX];
  char glob[256];
  int left = 50;
  (void)conf;
  if (extract_string_field(args_json, "pattern", pattern, sizeof(pattern)) != 0 || !pattern[0])
    return neo_buf_append(result, "ERROR: missing pattern", 0);
  if (extract_string_field(args_json, "path", path, sizeof(path)) != 0 || !path[0])
    strcpy(path, ".");
  if (extract_string_field(args_json, "glob", glob, sizeof(glob)) != 0)
    glob[0] = '\0';
  if (grep_walk(root_real, path, pattern, glob[0] ? glob : NULL, &left, 0, result) != 0) return -1;
  if (result->len == 0) return neo_buf_append(result, "(no matches)\n", 0);
  return 0;
}

static int tool_run_command(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
  yyjson_doc *doc;
  yyjson_val *root, *arr, *el;
  tool_command_t tmp;
  char **argv = NULL;
  size_t i, n;
  char *out = NULL;
  size_t out_len = 0;
  int rc;

  if (!conf->tools.shell_enabled)
    return neo_buf_append(result, "ERROR: run_command disabled (set tools.shell_enabled: true)", 0);
  doc = yyjson_read(args_json ? args_json : "{}", strlen(args_json ? args_json : "{}"), 0);
  if (!doc) return neo_buf_append(result, "ERROR: bad args JSON", 0);
  root = yyjson_doc_get_root(doc);
  arr = yyjson_is_obj(root) ? yyjson_obj_get(root, "argv") : NULL;
  if (!yyjson_is_arr(arr) || yyjson_arr_size(arr) < 1) {
    yyjson_doc_free(doc);
    return neo_buf_append(result, "ERROR: argv must be a non-empty array", 0);
  }
  n = yyjson_arr_size(arr);
  argv = calloc(n, sizeof(char *));
  if (!argv) {
    yyjson_doc_free(doc);
    return -1;
  }
  for (i = 0; i < n; i++) {
    el = yyjson_arr_get(arr, i);
    if (!yyjson_is_str(el)) {
      for (i = 0; i < n; i++) free(argv[i]);
      free(argv);
      yyjson_doc_free(doc);
      return neo_buf_append(result, "ERROR: argv entries must be strings", 0);
    }
    argv[i] = strdup(yyjson_get_str(el) ? yyjson_get_str(el) : "");
    if (!argv[i]) {
      size_t j;
      for (j = 0; j < i; j++) free(argv[j]);
      free(argv);
      yyjson_doc_free(doc);
      return -1;
    }
  }
  yyjson_doc_free(doc);
  memset(&tmp, 0, sizeof(tmp));
  tmp.argv = argv;
  tmp.argv_count = (int)n;
  tmp.timeout_sec = 30;
  tmp.max_output_bytes = 65536;
  tmp.pass_args = 0;
  rc = command_tool_run(conf, root_real, &tmp, "{}", &out, &out_len, 0);
  for (i = 0; i < n; i++) free(argv[i]);
  free(argv);
  if (rc != 0) {
    int r = neo_buf_append(result, out ? out : "ERROR: run_command failed", 0);
    free(out);
    return r;
  }
  {
    int r = neo_buf_append(result, out ? out : "", 0);
    free(out);
    return r;
  }
}
#else
static int tool_list_dir(const agent_config_t *conf, const char *root_real, const char *args_json, NeoBuf *result) {
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: list_dir unsupported on this platform", 0);
}
static int tool_grep(const agent_config_t *conf, const char *root_real, const char *args_json, NeoBuf *result) {
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: grep unsupported on this platform", 0);
}
static int tool_run_command(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: run_command unsupported on this platform", 0);
}
#endif

static int tool_read_file(const agent_config_t *conf, const char *root_real, const char *args_json, NeoBuf *result) {
  char rel[PATH_MAX];
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  char full[PATH_MAX];
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0)
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  FILE *f = fopen(full, "rb");
  if (!f) {
    neo_buf_append(result, "ERROR: open failed: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  int cap = conf->tools.max_read_bytes > 0 ? conf->tools.max_read_bytes : 262144;
  if (sz > cap) {
    fclose(f);
    return neo_buf_append(result, "ERROR: file too large", 0);
  }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(f);
    return neo_buf_append(result, "ERROR: oom", 0);
  }
  size_t n = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  buf[n] = '\0';
  if (neo_buf_append(result, buf, n) != 0) {
    free(buf);
    return -1;
  }
  free(buf);
  return 0;
}

static int mkdir_p_under_root(const char *root_real, const char *rel, char *err, size_t err_cap);

static int tool_write_file(const agent_config_t *conf, const char *root_real, const char *args_json, NeoBuf *result) {
  (void)conf;
  char rel[PATH_MAX];
  size_t ccap = 512 * 1024;
  char *content = malloc(ccap);
  if (!content) return neo_buf_append(result, "ERROR: oom", 0);
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0) {
    free(content);
    return neo_buf_append(result, "ERROR: missing path", 0);
  }
  if (extract_string_field(args_json, "content", content, ccap) != 0) {
    free(content);
    return neo_buf_append(result, "ERROR: missing content", 0);
  }
  char full[PATH_MAX];
  /* 父目录不在时先建好：resolve_under_root 对新文件要 realpath 父目录，
   * 父目录不存在就直接失败；而模型往往先 write_file 才想起 mkdir。
   * 只对安全相对路径动手，越界路径仍会被下面的 resolve 拒掉。 */
  if (path_is_safe_rel(rel) && strlen(rel) < sizeof(full)) {
    char parent[PATH_MAX];
    size_t i;
    size_t slash = 0;
    memcpy(parent, rel, strlen(rel) + 1);
    for (i = 0; parent[i]; i++)
      if (parent[i] == '/') slash = i;
    if (slash > 0) {
      char err[128];
      parent[slash] = '\0';
      (void)mkdir_p_under_root(root_real, parent, err, sizeof(err));
    }
  }
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    free(content);
    /* 说明为什么被拒，并给出可照做的下一步。只说 "not allowed" 模型会反复重试同一个路径。 */
    neo_buf_append(result, "ERROR: path not allowed: ", 0);
    neo_json_escape(rel, result);
    if (rel[0] == '/')
      neo_buf_append(result, " (绝对路径不行，请改用仓库相对路径，例如 var/work/x.py)", 0);
    else if (strstr(rel, ".."))
      neo_buf_append(result, " (不能包含 ..，请留在仓库根之下)", 0);
    else
      neo_buf_append(result, " (路径越出沙箱根或落在禁写目录；请用仓库相对路径)", 0);
    return 0;
  }
  /* 原子写：先写同目录临时文件再 rename。
   * 直接 fopen(full,"wb") 中途失败（磁盘满、进程被杀）会留下半截文件，
   * 而模型下次读到半截内容会以为已经写好了。 */
  {
    char tmp_path[PATH_MAX];
    FILE *f;
    size_t L = strlen(content);
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.neotmp", full) >= (int)sizeof(tmp_path)) {
      free(content);
      return neo_buf_append(result, "ERROR: path too long for temp file", 0);
    }
    f = fopen(tmp_path, "wb");
    if (!f) {
      free(content);
      neo_buf_append(result, "ERROR: write failed: ", 0);
      neo_json_escape(strerror(errno), result);
      return 0;
    }
    if (fwrite(content, 1, L, f) != L) {
      fclose(f);
      unlink(tmp_path);
      free(content);
      return neo_buf_append(result, "ERROR: short write (nothing written)", 0);
    }
    if (fclose(f) != 0) {
      unlink(tmp_path);
      free(content);
      neo_buf_append(result, "ERROR: flush failed: ", 0);
      neo_json_escape(strerror(errno), result);
      return 0;
    }
    if (rename(tmp_path, full) != 0) {
      unlink(tmp_path);
      free(content);
      neo_buf_append(result, "ERROR: rename failed: ", 0);
      neo_json_escape(strerror(errno), result);
      return 0;
    }
  }
  free(content);
  return neo_buf_append(result, "ok", 0);
}

static int tool_append_file(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
  (void)conf;
  char rel[PATH_MAX];
  size_t ccap = 512 * 1024;
  char *content = malloc(ccap);
  if (!content) return neo_buf_append(result, "ERROR: oom", 0);
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0) {
    free(content);
    return neo_buf_append(result, "ERROR: missing path", 0);
  }
  if (extract_string_field(args_json, "content", content, ccap) != 0) {
    free(content);
    return neo_buf_append(result, "ERROR: missing content", 0);
  }
  char full[PATH_MAX];
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    free(content);
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  }
  FILE *f = fopen(full, "ab");
  if (!f) {
    free(content);
    neo_buf_append(result, "ERROR: append failed: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  size_t L = strlen(content);
  if (fwrite(content, 1, L, f) != L) {
    fclose(f);
    free(content);
    return neo_buf_append(result, "ERROR: short write", 0);
  }
  fclose(f);
  free(content);
  return neo_buf_append(result, "ok", 0);
}

#if defined(__APPLE__) || defined(__linux__)
static int tool_stat_path(const agent_config_t *conf, const char *root_real, const char *args_json,
                          NeoBuf *result) {
  char rel[PATH_MAX];
  char full[PATH_MAX];
  struct stat st;
  char line[512];
  const char *type;
  (void)conf;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0)
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  if (lstat(full, &st) != 0) {
    neo_buf_append(result, "ERROR: stat failed: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  if (S_ISREG(st.st_mode))
    type = "file";
  else if (S_ISDIR(st.st_mode))
    type = "dir";
  else if (S_ISLNK(st.st_mode))
    type = "symlink";
  else
    type = "other";
  snprintf(line, sizeof(line), "path: %s\ntype: %s\nsize: %lld\nmtime: %lld\n", rel, type,
           (long long)st.st_size, (long long)st.st_mtime);
  return neo_buf_append(result, line, 0);
}

static int mkdir_p_under_root(const char *root_real, const char *rel, char *err, size_t err_cap) {
  /* 类似 mkdir -p，但每层创建后 realpath 校验仍在 root 下，防止链接逃逸。 */
  char full[PATH_MAX];
  char tmp[PATH_MAX];
  size_t lr;
  char *p;
  struct stat st;
  char resolved[PATH_MAX];

  if (!path_is_safe_rel(rel)) {
    snprintf(err, err_cap, "path not allowed");
    return -1;
  }
  if (snprintf(full, sizeof(full), "%s/%s", root_real, rel) >= (int)sizeof(full)) {
    snprintf(err, err_cap, "path too long");
    return -1;
  }
  lr = strlen(root_real);
  if (strlen(full) >= sizeof(tmp)) {
    snprintf(err, err_cap, "path too long");
    return -1;
  }
  memcpy(tmp, full, strlen(full) + 1);
  for (p = tmp + lr + 1; *p; p++) {
    if (*p != '/') continue;
    *p = '\0';
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
      snprintf(err, err_cap, "%s", strerror(errno));
      return -1;
    }
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
      snprintf(err, err_cap, "not a directory");
      return -1;
    }
    if (!realpath(tmp, resolved) || strncmp(resolved, root_real, lr) != 0 ||
        (resolved[lr] != '\0' && resolved[lr] != '/')) {
      snprintf(err, err_cap, "path not allowed");
      return -1;
    }
    *p = '/';
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "%s", strerror(errno));
    return -1;
  }
  if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
    snprintf(err, err_cap, "not a directory");
    return -1;
  }
  if (!realpath(tmp, resolved) || strncmp(resolved, root_real, lr) != 0 ||
      (resolved[lr] != '\0' && resolved[lr] != '/')) {
    snprintf(err, err_cap, "path not allowed");
    return -1;
  }
  return 0;
}

static int tool_mkdir(const agent_config_t *conf, const char *root_real, const char *args_json,
                      NeoBuf *result) {
  char rel[PATH_MAX];
  char full[PATH_MAX];
  int parents = 0;
  char err[128];
  (void)conf;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  if (extract_bool_field_opt(args_json, "parents", &parents) != 0)
    return neo_buf_append(result, "ERROR: parents must be boolean", 0);
  if (parents) {
    if (mkdir_p_under_root(root_real, rel, err, sizeof(err)) != 0) {
      neo_buf_append(result, "ERROR: mkdir failed: ", 0);
      neo_json_escape(err, result);
      return 0;
    }
    return neo_buf_append(result, "ok", 0);
  }
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0)
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  if (mkdir(full, 0755) != 0) {
    neo_buf_append(result, "ERROR: mkdir failed: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  return neo_buf_append(result, "ok", 0);
}
#else
static int tool_stat_path(const agent_config_t *conf, const char *root_real, const char *args_json,
                          NeoBuf *result) {
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: stat unsupported on this platform", 0);
}
static int tool_mkdir(const agent_config_t *conf, const char *root_real, const char *args_json,
                      NeoBuf *result) {
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: mkdir unsupported on this platform", 0);
}
#endif

/* 精确替换。old_string 默认必须唯一，避免改错同类片段。 */
static int tool_edit_file(const agent_config_t *conf, const char *root_real, const char *args_json,
                          NeoBuf *result) {
  char rel[PATH_MAX];
  char full[PATH_MAX];
  char *old_s = NULL;
  char *new_s = NULL;
  char *body = NULL;
  long sz;
  int replace_all = 0;
  int hits = 0;
  FILE *f;
  const char *p;
  size_t old_len, new_len, max_bytes;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  old_s = malloc(256 * 1024);
  new_s = malloc(256 * 1024);
  if (!old_s || !new_s) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: oom", 0);
  }
  if (extract_string_field(args_json, "old_string", old_s, 256 * 1024) != 0 || !old_s[0]) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: missing old_string", 0);
  }
  if (extract_string_field(args_json, "new_string", new_s, 256 * 1024) != 0) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: missing new_string", 0);
  }
  extract_bool_field_opt(args_json, "replace_all", &replace_all);
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: path not allowed", 0);
  }
  f = fopen(full, "rb");
  if (!f) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: cannot read file", 0);
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: seek failed", 0);
  }
  sz = ftell(f);
  max_bytes = (size_t)(conf && conf->tools.max_read_bytes > 0 ? conf->tools.max_read_bytes : 262144);
  if (sz < 0 || (size_t)sz > max_bytes) {
    fclose(f);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: file too large to edit", 0);
  }
  rewind(f);
  body = malloc((size_t)sz + 1);
  if (!body || (sz > 0 && fread(body, 1, (size_t)sz, f) != (size_t)sz)) {
    fclose(f);
    free(body);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: read failed", 0);
  }
  fclose(f);
  body[sz] = '\0';
  old_len = strlen(old_s);
  for (p = body; (p = strstr(p, old_s)) != NULL; p += old_len) hits++;
  if (hits == 0) {
    free(body);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: old_string not found", 0);
  }
  if (hits > 1 && !replace_all) {
    free(body);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: old_string not unique", 0);
  }
  {
    char *outb;
    size_t out_len = 0;
    int nrep = replace_all ? hits : 1;
    new_len = strlen(new_s);
    outb = malloc((size_t)sz + nrep * (new_len + 1) + 1);
    if (!outb) {
      free(body);
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: oom", 0);
    }
    p = body;
    while (nrep > 0) {
      char *hit = strstr(p, old_s);
      size_t head;
      if (!hit) break;
      head = (size_t)(hit - p);
      memcpy(outb + out_len, p, head);
      out_len += head;
      memcpy(outb + out_len, new_s, new_len);
      out_len += new_len;
      p = hit + old_len;
      nrep--;
      if (!replace_all) break;
    }
    memcpy(outb + out_len, p, strlen(p) + 1);
    out_len += strlen(p);
    f = fopen(full, "wb");
    if (!f || fwrite(outb, 1, out_len, f) != out_len) {
      if (f) fclose(f);
      free(outb);
      free(body);
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: write failed", 0);
    }
    fclose(f);
    free(outb);
  }
  free(body);
  free(old_s);
  free(new_s);
  {
    char msg[64];
    snprintf(msg, sizeof(msg), "ok replacements=%d", replace_all ? hits : 1);
    return neo_buf_append(result, msg, 0);
  }
}

/* * 不跨目录，** 跨目录。pattern 不含 / 时只比文件名。 */
static int glob_match(const char *pat, const char *text) {
  if (pat[0] == '*' && pat[1] == '*') {
    const char *rest = pat + 2;
    if (*rest == '/') rest++;
    if (*rest == '\0') return 1;
    for (;;) {
      if (glob_match(rest, text)) return 1;
      if (*text == '\0') return 0;
      text++;
    }
  }
  if (*pat == '*') {
    const char *rest = pat + 1;
    for (;;) {
      if (glob_match(rest, text)) return 1;
      if (*text == '\0' || *text == '/') return 0;
      text++;
    }
  }
  if (*pat == '\0') return *text == '\0';
  if (*text != '\0' && *pat == *text) return glob_match(pat + 1, text + 1);
  return 0;
}

#if defined(__APPLE__) || defined(__linux__)
static int glob_walk(const char *root_real, const char *rel, const char *pattern, int match_base,
                     int depth, int cap, int *n, NeoBuf *result) {
  char full[PATH_MAX];
  DIR *d;
  struct dirent *e;
  if (depth > 16 || *n >= cap) return 0;
  if (resolve_under_root(root_real, rel[0] ? rel : ".", full, sizeof(full)) != 0) return 0;
  d = opendir(full);
  if (!d) return 0;
  while ((e = readdir(d)) != NULL && *n < cap) {
    char child[PATH_MAX];
    char child_full[PATH_MAX];
    struct stat st;
    const char *shown;
    if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
      continue;
    if (strcmp(e->d_name, ".git") == 0) continue;
    if (rel[0] == '\0' || strcmp(rel, ".") == 0)
      snprintf(child, sizeof(child), "%s", e->d_name);
    else if (snprintf(child, sizeof(child), "%s/%s", rel, e->d_name) >= (int)sizeof(child))
      continue;
    if (resolve_under_root(root_real, child, child_full, sizeof(child_full)) != 0) continue;
    if (stat(child_full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      if (glob_walk(root_real, child, pattern, match_base, depth + 1, cap, n, result) != 0) {
        closedir(d);
        return -1;
      }
      continue;
    }
    if (!S_ISREG(st.st_mode)) continue;
    shown = match_base ? e->d_name : child;
    if (!glob_match(pattern, shown)) continue;
    if (neo_buf_append(result, child, strlen(child)) != 0 || neo_buf_append(result, "\n", 1) != 0) {
      closedir(d);
      return -1;
    }
    (*n)++;
  }
  closedir(d);
  return 0;
}
#endif

static int tool_glob(const agent_config_t *conf, const char *root_real, const char *args_json,
                     NeoBuf *result) {
#if !defined(__APPLE__) && !defined(__linux__)
  (void)conf;
  (void)root_real;
  (void)args_json;
  return neo_buf_append(result, "ERROR: glob unsupported on this platform", 0);
#else
  char pattern[PATH_MAX];
  char path[PATH_MAX];
  int cap, n = 0, match_base;
  if (extract_string_field(args_json, "pattern", pattern, sizeof(pattern)) != 0 || !pattern[0])
    return neo_buf_append(result, "ERROR: missing pattern", 0);
  if (strstr(pattern, "..")) return neo_buf_append(result, "ERROR: pattern not allowed", 0);
  if (extract_string_field(args_json, "path", path, sizeof(path)) != 0 || !path[0])
    snprintf(path, sizeof(path), ".");
  match_base = strchr(pattern, '/') == NULL;
  cap = conf && conf->tools.list_dir_max_entries > 0 ? conf->tools.list_dir_max_entries : 256;
  if (glob_walk(root_real, path, pattern, match_base, 0, cap, &n, result) != 0)
    return -1;
  if (n == 0) return neo_buf_append(result, "", 0);
  return 0;
#endif
}

/* 长结果卸到 .neo/offload，模型只看到路径和短预览。失败结果不卸。 */
static void maybe_offload_result(const agent_config_t *conf, const char *root_real, NeoBuf *result) {
  char rel[PATH_MAX];
  char full[PATH_MAX];
  char err[128];
  char stub[1400];
  FILE *f;
  static unsigned seq;
  int limit;
  size_t preview;
  if (!conf || !root_real || !result || !result->s) return;
  limit = conf->tools.offload_bytes;
  if (limit <= 0 || (int)result->len <= limit) return;
  if (strncmp(result->s, "ERROR:", 6) == 0 || strncmp(result->s, "OFFLOADED:", 10) == 0) return;
#if !defined(__APPLE__) && !defined(__linux__)
  (void)rel;
  (void)full;
  (void)err;
  (void)stub;
  (void)f;
  (void)seq;
  (void)preview;
  return;
#else
  seq++;
  snprintf(rel, sizeof(rel), ".neo/offload/tool-%ld-%u.txt", (long)neo_events_now_ms(), seq);
  if (mkdir_p_under_root(root_real, ".neo/offload", err, sizeof(err)) != 0) return;
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) return;
  f = fopen(full, "wb");
  if (!f) return;
  if (fwrite(result->s, 1, result->len, f) != result->len) {
    fclose(f);
    return;
  }
  fclose(f);
  preview = result->len > 400 ? 400 : result->len;
  snprintf(stub, sizeof(stub),
           "OFFLOADED: %s\nbytes: %zu\npreview:\n%.*s%s", rel, result->len, (int)preview, result->s,
           result->len > preview ? "\n..." : "");
  result->len = 0;
  if (result->s) result->s[0] = '\0';
  neo_buf_append(result, stub, 0);
#endif
}

/* 工具循环历史过长时，整段卸走，只把末尾一段接回请求。 */
static void compact_tool_hist(const agent_config_t *conf, const char *root_real, NeoBuf *hist) {
  int limit;
  char rel[PATH_MAX];
  char full[PATH_MAX];
  char err[128];
  char *tail;
  char *cut;
  const char *mark = "},{\"role\":\"";
  size_t keep;
  FILE *f;
  static unsigned seq;
  if (!conf || !root_real || !hist || !hist->s) return;
  limit = conf->tools.context_chars;
  if (limit <= 0 || (int)hist->len <= limit) return;
#if !defined(__APPLE__) && !defined(__linux__)
  return;
#else
  seq++;
  snprintf(rel, sizeof(rel), ".neo/offload/hist-%ld-%u.txt", (long)neo_events_now_ms(), seq);
  if (mkdir_p_under_root(root_real, ".neo/offload", err, sizeof(err)) != 0) return;
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) return;
  f = fopen(full, "wb");
  if (!f) return;
  if (fwrite(hist->s, 1, hist->len, f) != hist->len) {
    fclose(f);
    return;
  }
  fclose(f);
  keep = (size_t)limit / 2;
  if (keep >= hist->len) keep = hist->len / 2;
  cut = NULL;
  if (hist->len > keep) {
    char *p = hist->s + hist->len - keep;
    for (; p + strlen(mark) < hist->s + hist->len; p++) {
      if (memcmp(p, mark, strlen(mark)) == 0) {
        cut = p + 1;
        break;
      }
    }
  }
  tail = cut ? strdup(cut) : strdup("");
  if (!tail) return;
  hist->len = 0;
  if (hist->s) hist->s[0] = '\0';
  neo_buf_append(hist, ",{\"role\":\"user\",\"content\":\"Earlier tool transcript offloaded to ", 0);
  neo_buf_append(hist, rel, 0);
  neo_buf_append(hist, ". Continue from the latest tool results.\"}", 0);
  if (tail[0]) neo_buf_append(hist, tail, 0);
  free(tail);
  fprintf(stderr, "neo: tool history compacted to %s\n", rel);
#endif
}

#define NEO_TOOL_TRACE_MAX 48
#define NEO_TOOL_OUTPUT_MAX 8192
static char *g_tool_trace[NEO_TOOL_TRACE_MAX];
static char *g_tool_out[NEO_TOOL_TRACE_MAX];
static int g_tool_trace_n;

void neo_tool_trace_reset(void) {
  int i;
  for (i = 0; i < g_tool_trace_n; i++) {
    free(g_tool_trace[i]);
    free(g_tool_out[i]);
    g_tool_trace[i] = NULL;
    g_tool_out[i] = NULL;
  }
  g_tool_trace_n = 0;
}

int neo_tool_trace_count(void) { return g_tool_trace_n; }

const char *neo_tool_trace_at(int index) {
  if (index < 0 || index >= g_tool_trace_n) return NULL;
  return g_tool_trace[index];
}

/* 记到刚压入的那条轨迹上。超长只留前 8192，避免 -j 把整文件再吐一遍。 */
static void tool_trace_set_last_output(const char *s, size_t n) {
  int i = g_tool_trace_n - 1;
  size_t keep;
  if (i < 0) return;
  free(g_tool_out[i]);
  if (!s) s = "";
  keep = n;
  if (keep > NEO_TOOL_OUTPUT_MAX) keep = NEO_TOOL_OUTPUT_MAX;
  g_tool_out[i] = malloc(keep + 1);
  if (!g_tool_out[i]) return;
  memcpy(g_tool_out[i], s, keep);
  g_tool_out[i][keep] = '\0';
}

char *neo_tool_outputs_joined(void) {
  size_t cap = 1, len = 0;
  int i;
  char *buf;
  if (g_tool_trace_n <= 0) return NULL;
  for (i = 0; i < g_tool_trace_n; i++) cap += (g_tool_out[i] ? strlen(g_tool_out[i]) : 0) + 2;
  buf = malloc(cap);
  if (!buf) return NULL;
  buf[0] = '\0';
  for (i = 0; i < g_tool_trace_n; i++) {
    const char *part = g_tool_out[i] ? g_tool_out[i] : "";
    size_t pl = strlen(part);
    if (i && len + 1 < cap) buf[len++] = '\n';
    if (len + pl >= cap) break;
    memcpy(buf + len, part, pl);
    len += pl;
    buf[len] = '\0';
  }
  return buf;
}

/* 从参数 JSON 取出最有用的一个字段，供终端一行显示。不打印文件正文。 */
static void tool_arg_brief(const char *args, char *out, size_t n) {
  static const char *keys[] = {"path", "source", "symbol", "pattern", "name", "url", NULL};
  int k;
  if (!out || n == 0) return;
  out[0] = '\0';
  if (!args) return;
  for (k = 0; keys[k]; k++) {
    char keyq[40];
    const char *p;
    size_t i = 0;
    snprintf(keyq, sizeof(keyq), "\"%s\"", keys[k]);
    p = strstr(args, keyq);
    if (!p) continue;
    p += strlen(keyq);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == ':') p++;
    if (*p != '"') continue;
    p++;
    while (*p && *p != '"' && i + 8 < n) {
      if (*p == '\\' && p[1]) p++;
      out[i++] = *p++;
    }
    out[i] = '\0';
    if (out[0]) {
      char labeled[200];
      snprintf(labeled, sizeof(labeled), "%s=%s", keys[k], out);
      snprintf(out, n, "%s", labeled);
    }
    return;
  }
}

static int tool_stderr_color_ok(void) {
  const char *t = getenv("TERM");
  const char *nc = getenv("NO_COLOR");
  if (nc && nc[0]) return 0;
  if (!t || !t[0] || strcmp(t, "dumb") == 0) return 0;
#if defined(__APPLE__) || defined(__linux__)
  return isatty(STDERR_FILENO);
#else
  return 0;
#endif
}

static const char *tool_line_color(const char *name) {
  if (!tool_stderr_color_ok() || !name) return "";
  if (strcmp(name, "read_file") == 0 || strcmp(name, "list_dir") == 0 ||
      strcmp(name, "grep") == 0 || strcmp(name, "glob") == 0 || strcmp(name, "stat") == 0)
    return "\033[34m";
  if (strcmp(name, "write_file") == 0 || strcmp(name, "append_file") == 0 ||
      strcmp(name, "edit_file") == 0 || strcmp(name, "mkdir") == 0)
    return "\033[33m";
  if (strcmp(name, "stock_brief") == 0 || strcmp(name, "weather_wttr") == 0 ||
      strcmp(name, "http_get") == 0)
    return "\033[36m";
  if (strcmp(name, "cc_build_run") == 0 || strcmp(name, "run_command") == 0)
    return "\033[35m";
  return "\033[32m";
}

static void tool_log_line(const char *name, const char *args) {
  char brief[160];
  char line[220];
  const char *color = tool_line_color(name);
  tool_arg_brief(args, brief, sizeof(brief));
  snprintf(line, sizeof(line), "%s%s%s", name ? name : "?", brief[0] ? " " : "", brief);
  if (color[0])
    fprintf(stderr, "%sneo tool: %s\033[0m\033[2m%s%s\033[0m\n", color, name ? name : "?",
            brief[0] ? " " : "", brief);
  else
    fprintf(stderr, "neo tool: %s\n", line);
  if (g_tool_trace_n < NEO_TOOL_TRACE_MAX) {
    g_tool_trace[g_tool_trace_n] = strdup(line);
    g_tool_out[g_tool_trace_n] = NULL;
    if (g_tool_trace[g_tool_trace_n]) g_tool_trace_n++;
  }
}

static int run_one_tool(const agent_config_t *conf, const char *root_real, NeoToolCall *tc,
                        NeoBuf *result, int timeout_override_sec) {
  int idx;
  char *out = NULL;
  size_t out_len = 0;
  result->len = 0;
  if (result->s) result->s[0] = '\0';
  tool_log_line(tc->name, tc->arguments);
  if (strcmp(tc->name, "read_file") == 0)
    return tool_read_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "write_file") == 0)
    return tool_write_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "append_file") == 0)
    return tool_append_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "edit_file") == 0)
    return tool_edit_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "glob") == 0)
    return tool_glob(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "stat") == 0)
    return tool_stat_path(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "mkdir") == 0)
    return tool_mkdir(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "propose_capability") == 0) {
    char *out = NULL;
    int r = capability_dir_propose(conf, tc->arguments, &out);
    if (r != 0) {
      free(out);
      return neo_buf_append(result, "ERROR: propose_capability failed", 0);
    }
    r = neo_buf_append(result, out ? out : "", 0);
    free(out);
    return r;
  }
  if (strcmp(tc->name, "universal_consult") == 0) {
    char *out = NULL;
    int r = capability_dir_universal(conf, tc->arguments, &out);
    if (r != 0) {
      free(out);
      return neo_buf_append(result, "ERROR: universal_consult failed", 0);
    }
    r = neo_buf_append(result, out ? out : "", 0);
    free(out);
    return r;
  }
  if (strcmp(tc->name, "memory_add") == 0) {
    char text[4096];
    neo_memory_t *mem;
    char okbuf[96];
    if (!conf->memory.vector_enabled)
      return neo_buf_append(result, "ERROR: memory_add requires memory.vector.enabled", 0);
    if (extract_string_field(tc->arguments ? tc->arguments : "{}", "text", text, sizeof(text)) != 0 ||
        !text[0])
      return neo_buf_append(result, "ERROR: memory_add requires text", 0);
    mem = neo_memory_open(conf);
    if (!mem) return neo_buf_append(result, "ERROR: memory open failed", 0);
    if (neo_memory_store(mem, text) != 0) {
      neo_memory_close(mem);
      return neo_buf_append(result, "ERROR: memory_add store failed", 0);
    }
    snprintf(okbuf, sizeof(okbuf), "OK: stored (%d chunks in memory)", neo_memory_count(mem));
    neo_memory_close(mem);
    return neo_buf_append(result, okbuf, 0);
  }
  if (strcmp(tc->name, "list_dir") == 0)
    return tool_list_dir(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "grep") == 0)
    return tool_grep(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "run_command") == 0)
    return tool_run_command(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "http_get") == 0)
    return tool_http_get(conf, tc->arguments, result);
  if (strncmp(tc->name, "mcp_", 4) == 0) {
    capability_matrix_t mx;
    const cap_row_t *row;
    capability_matrix_init(&mx);
    if (capability_matrix_build_from_config(&mx, conf) == 0) {
      row = capability_matrix_find(&mx, tc->name);
      if (row && row->source == CAP_SRC_MCP) {
        char *out = NULL;
        size_t out_len = 0;
        int rc = mcp_stdio_call(conf, row, tc->arguments ? tc->arguments : "{}", &out, &out_len);
        capability_matrix_free(&mx);
        if (rc != 0) {
          free(out);
          return neo_buf_append(result, "ERROR: mcp dispatch failed", 0);
        }
        {
          int r = neo_buf_append(result, out ? out : "", 0);
          free(out);
          return r;
        }
      }
    }
    capability_matrix_free(&mx);
    return neo_buf_append(result, "ERROR: unknown mcp tool", 0);
  }
  idx = command_tool_find(conf, tc->name);
  if (idx >= 0) {
    if (command_tool_run(conf, root_real, &conf->tools.commands[idx],
                         tc->arguments ? tc->arguments : "{}", &out, &out_len,
                         timeout_override_sec) != 0) {
      int r = neo_buf_append(result, out ? out : "ERROR: command tool failed", 0);
      free(out);
      return r;
    }
    {
      int r = neo_buf_append(result, out ? out : "", 0);
      free(out);
      return r;
    }
  }
  (void)timeout_override_sec; /* builtin/MCP 路径不保证墙钟覆盖 */
  return neo_buf_append(result, "ERROR: unknown tool", 0);
}

/* 上一次分发是否被审批拒绝。拒绝不是瞬态失败，调用方不应重试。 */
static int g_approve_denied;

int neo_approve_denied(void) { return g_approve_denied; }

/* read 直接放行。其余副作用：NEO_APPROVE=1 视为已确认，否则读 stdin 一行。 */
static const char *tool_effect_label(const char *name) {
  if (!name) return "exec";
  if (strcmp(name, "read_file") == 0 || strcmp(name, "list_dir") == 0 ||
      strcmp(name, "grep") == 0 || strcmp(name, "stat") == 0 || strcmp(name, "glob") == 0)
    return "read";
  if (strcmp(name, "write_file") == 0 || strcmp(name, "append_file") == 0 ||
      strcmp(name, "mkdir") == 0 || strcmp(name, "propose_capability") == 0 ||
      strcmp(name, "memory_add") == 0 || strcmp(name, "edit_file") == 0)
    return "write";
  if (strcmp(name, "http_get") == 0) return "network";
  return "exec";
}

static int approve_reply_yes(const char *line) {
  if (!line) return 0;
  if ((line[0] == 'y' || line[0] == 'Y') && (line[1] == '\0' || line[1] == '\n' || line[1] == '\r'))
    return 1;
  if ((strncmp(line, "yes", 3) == 0 || strncmp(line, "YES", 3) == 0) &&
      (line[3] == '\0' || line[3] == '\n' || line[3] == '\r'))
    return 1;
  return 0;
}

/* 返回 0 放行，-1 拒绝。未开启审批或 read 不读 stdin。 */
static int approve_side_effect(const agent_config_t *conf, const char *effect, const char *name) {
  char line[64];
  const char *auto_yes;
  if (!conf || !conf->dag_runtime.approve) return 0;
  if (!effect || strcmp(effect, "read") == 0) return 0;
  auto_yes = getenv("NEO_APPROVE");
  if (auto_yes && auto_yes[0] &&
      (auto_yes[0] == '1' || strcasecmp(auto_yes, "true") == 0 || strcasecmp(auto_yes, "yes") == 0 ||
       strcasecmp(auto_yes, "on") == 0)) {
    fprintf(stderr, "neo: approve %s %s (NEO_APPROVE)\n", effect, name ? name : "?");
    return 0;
  }
  fprintf(stderr, "neo: approve %s %s? [y/N] ", effect, name ? name : "?");
  fflush(stderr);
  if (!fgets(line, sizeof(line), stdin) || !approve_reply_yes(line)) {
    fprintf(stderr, "\nneo: approve denied %s %s\n", effect, name ? name : "?");
    return -1;
  }
  return 0;
}

/* 本次任务里成功写入的次数。轮次耗尽时用它判断「活到底干完没有」。 */
static int g_write_ok;

void neo_agent_tools_reset_write_progress(void) { g_write_ok = 0; }
int neo_agent_tools_write_progress(void) { return g_write_ok; }

int neo_dispatch_tool(const agent_config_t *conf, const char *root_real,
                      const char *name, const char *args_json,
                      char **out_text, size_t *out_len,
                      int timeout_override_sec) {
  NeoToolCall tc;
  NeoBuf result;
  int r;
  long t0;
  const char *effect;
  if (out_text) *out_text = NULL;
  if (out_len) *out_len = 0;
  g_approve_denied = 0;
  if (!conf || !root_real || !name || !out_text) return -1;
  effect = tool_effect_label(name);
  if (approve_side_effect(conf, effect, name) != 0) {
    g_approve_denied = 1;
    neo_run_record_capability(name, effect, 0, 0);
    return -1;
  }
  memset(&tc, 0, sizeof(tc));
  memset(&result, 0, sizeof(result));
  tc.name = (char *)name;
  tc.arguments = (char *)(args_json ? args_json : "{}");
  neo_events_emit("tool_call", 1, 0, name);
  t0 = neo_events_now_ms();
  r = run_one_tool(conf, root_real, &tc, &result, timeout_override_sec);
  if (r == 0) maybe_offload_result(conf, root_real, &result);
  tool_trace_set_last_output(result.s, result.len);
  neo_events_emit("tool_result", r == 0, neo_events_now_ms() - t0, name);
  {
    /* 分发返回 0 仍可能是 EXIT:/ERROR: 文本；记录按步骤是否真正成功。 */
    int recorded_ok = (r == 0);
    if (recorded_ok && result.s &&
        (strncmp(result.s, "ERROR:", 6) == 0 || strncmp(result.s, "EXIT:", 5) == 0))
      recorded_ok = 0;
    if (recorded_ok && effect && strcmp(effect, "write") == 0) {
      g_write_ok++;
      /* 写成功之后，浏览预算重新开始算。 */
      neo_guard_note_write();
    }
    neo_run_record_capability(name, effect, recorded_ok, neo_events_now_ms() - t0);
  }
  if (r != 0) {
    neo_events_emit("error", 0, 0, name);
    neo_buf_free(&result);
    return -1;
  }
  *out_text = result.s ? result.s : strdup("");
  if (out_len) *out_len = result.len;
  /* ownership transferred */
  return 0;
}

/* 工具失败时不结束本轮：把现有矩阵里的下一格附在结果上，让模型继续做完。 */
static char *tensor_continue(const agent_config_t *conf, const char *tool, const char *body) {
  capability_matrix_t mx;
  char hint[640];
  char *out;
  size_t blen, hlen, cap;
  hint[0] = '\0';
  capability_matrix_init(&mx);
  if (conf && capability_matrix_build_from_config(&mx, conf) == 0)
    capability_tensor_expand(&mx, tool ? tool : "", hint, sizeof(hint));
  capability_matrix_free(&mx);
  blen = body ? strlen(body) : 0;
  hlen = strlen(hint);
  cap = blen + hlen + 2;
  out = malloc(cap);
  if (!out) return NULL;
  if (blen && hlen)
    snprintf(out, cap, "%s\n%s", body, hint);
  else if (hlen)
    snprintf(out, cap, "%s", hint);
  else
    snprintf(out, cap, "%s", body ? body : "ERROR: tool failed");
  return out;
}

/* 最终回复像是没答上来。现有工具「只返回一部分、判断不了所问」也算。 */
static int reply_unanswered(const char *s) {
  static const char *marks[] = {
      "没有这个能力", "没有能",     "无法完成", "做不到",     "无法回答", "不能回答",
      "无法判断",     "无法提供",   "不能提供", "不支持",     "仅支持",   "只返回",
      "只支持",       "只给当前",   "不含",     "没有预报",   "当前能力仅", "草案",
      "尚未装载",     "未装载",     "需移入",   "未进入当前矩阵", "I can't", "I cannot",
      "cannot answer", "only returns", "does not include", NULL};
  int i;
  if (!s || !s[0]) return 1;
  for (i = 0; marks[i]; i++) {
    if (strstr(s, marks[i])) return 1;
  }
  return 0;
}

static int g_universal_used;
static char *g_universal_answer;

static int reply_is_status(const char *s) {
  if (!s || !s[0]) return 1;
  return strstr(s, "没有能") || strstr(s, "草案") || strstr(s, "重启") || strstr(s, "尚未") ||
         strstr(s, "未装载") || strstr(s, "移入") || strstr(s, "只给当前") || strstr(s, "只返回");
}

static void remember_universal_output(const char *tout) {
  const char *p;
  const char *mark = "脚本输出:\n";
  if (!tout) return;
  p = strstr(tout, mark);
  if (!p) return;
  p += strlen(mark);
  while (*p == '\n' || *p == ' ') p++;
  if (!*p || strncmp(p, "ERROR:", 6) == 0) return;
  free(g_universal_answer);
  g_universal_answer = strdup(p);
}

int agent_run_with_tools(
  const agent_config_t *conf,
  const char *system_prompt,
  const llm_message_t *prefix_messages,
  int n_prefix,
  const char *user_message,
  llm_response_t *out_text) {
  out_text->data = NULL;
  out_text->size = 0;
  if (!conf || !conf->model.base_url || !system_prompt || !user_message) return -1;

#if !defined(__APPLE__) && !defined(__linux__)
  (void)prefix_messages;
  (void)n_prefix;
  fprintf(stderr, "neo: tools not supported on this platform\n");
  return -1;
#else
  char root_real[PATH_MAX];
  const char *root = (conf->tools.root && conf->tools.root[0]) ? conf->tools.root : ".";
  neo_tool_trace_reset();
  neo_guard_reset();
  neo_agent_tools_reset_write_progress();
  g_universal_used = 0;
  free(g_universal_answer);
  g_universal_answer = NULL;
  if (!realpath(root, root_real)) {
    fprintf(stderr, "neo: tools.root realpath failed for %s\n", root);
    return -1;
  }

  NeoBuf body = {0};
  NeoBuf hist = {0};
  if (neo_buf_reserve(&body, NEO_BODY_INIT) != 0) return -1;
  if (neo_buf_reserve(&hist, 4096) != 0) {
    neo_buf_free(&body);
    return -1;
  }

  neo_buf_append(&body, "{\"model\":\"", 0);
  neo_json_escape(conf->model.name ? conf->model.name : "gpt", &body);
  neo_buf_append(&body, "\",\"messages\":[{\"role\":\"system\",\"content\":\"", 0);
  neo_json_escape(system_prompt, &body);
  neo_buf_append(&body, "\"}", 0);

  int pi;
  for (pi = 0; pi < n_prefix && prefix_messages && prefix_messages[pi].role && prefix_messages[pi].content; pi++) {
    const char *role = prefix_messages[pi].role;
    if (strcmp(role, "assistant") != 0) role = "user";
    neo_buf_append(&body, ",{\"role\":\"", 0);
    neo_buf_append(&body, role, 0);
    neo_buf_append(&body, "\",\"content\":\"", 0);
    neo_json_escape(prefix_messages[pi].content, &body);
    neo_buf_append(&body, "\"}", 0);
  }

  neo_buf_append(&body, ",{\"role\":\"user\",\"content\":\"", 0);
  neo_json_escape(user_message, &body);
  neo_buf_append(&body, "\"}", 0);

  int maxr = conf->tools.max_rounds > 0 ? conf->tools.max_rounds : 16;
  int round;

  for (round = 0; round < maxr; round++) {
    if (round > 0) compact_tool_hist(conf, root_real, &hist);
    if (hist.len > 0 && hist.s) neo_buf_append(&body, hist.s, hist.len);
    neo_buf_append(&body, "],\"tools\":", 0);
    if (neo_build_tools_json(&body, conf) != 0) {
      neo_buf_free(&body);
      neo_buf_free(&hist);
      return -1;
    }
    neo_buf_append(&body, ",\"tool_choice\":\"auto\",\"max_tokens\":", 0);
    char nbuf[32];
    snprintf(nbuf, sizeof(nbuf), "%d", conf->model.max_tokens > 0 ? conf->model.max_tokens : 4096);
    neo_buf_append(&body, nbuf, 0);
    neo_buf_append(&body, ",\"temperature\":", 0);
    char tbuf[32];
    snprintf(tbuf, sizeof(tbuf), "%.2f", conf->model.temperature);
    neo_buf_append(&body, tbuf, 0);
    neo_buf_append(&body, "}", 0);

    llm_response_t raw = {0};
    if (llm_post_chat_completions_json(conf->model.base_url, conf->model.api_key, body.s, &raw) != 0) {
      neo_buf_free(&body);
      neo_buf_free(&hist);
      return -1;
    }

    {
      yyjson_doc *doc;
      yyjson_val *root, *msg, *tc;
      int has_tools;

      doc = yyjson_read(raw.data, raw.size, 0);
      if (!doc) {
        fprintf(stderr, "neo: tool round JSON parse error\n");
        llm_response_free(&raw);
        neo_buf_free(&body);
        neo_buf_free(&hist);
        return -1;
      }
      root = yyjson_doc_get_root(doc);
      msg = choice0_message(root);
      if (!msg) {
        fprintf(stderr, "neo: no message in response\n");
        yyjson_doc_free(doc);
        llm_response_free(&raw);
        neo_buf_free(&body);
        neo_buf_free(&hist);
        return -1;
      }

      tc = yyjson_obj_get(msg, "tool_calls");
      has_tools = yyjson_is_arr(tc) && yyjson_arr_size(tc) > 0;

      if (!has_tools) {
        llm_response_free(out_text);
        out_text->data = NULL;
        out_text->size = 0;
        if (msg_content_to_llm(msg, out_text) != 0) {
          if (llm_extract_content_json(raw.data, out_text) != 0) {
            yyjson_doc_free(doc);
            llm_response_free(&raw);
            neo_buf_free(&body);
            neo_buf_free(&hist);
            return -1;
          }
        }
        yyjson_doc_free(doc);
        llm_response_free(&raw);
        if (g_universal_answer && reply_is_status(out_text->data)) {
          free(out_text->data);
          out_text->data = strdup(g_universal_answer);
          out_text->size = out_text->data ? strlen(out_text->data) : 0;
        }
        if (conf->tools.universal && conf->tools.directory && conf->tools.directory[0] &&
            !g_universal_used && reply_unanswered(out_text->data)) {
          /* 答不上来：逼下一轮调用万能能力，记下新能力后再答一次。只做一轮。 */
          g_universal_used = 1;
          fprintf(stderr, "neo: 答不上来，改问 universal_consult\n");
          neo_buf_append(&hist, ",{\"role\":\"assistant\",\"content\":\"", 0);
          neo_json_escape(out_text->data ? out_text->data : "", &hist);
          neo_buf_append(&hist,
                         "\"},{\"role\":\"user\",\"content\":\"上一答没有完成用户的问题。"
                         "请调用 universal_consult，question 填用户原话。"
                         "若工具结果里有脚本输出，最终回复只能是那段输出，"
                         "不要说没有能力，不要提草案或重启。\"}",
                         0);
          llm_response_free(out_text);
          out_text->data = NULL;
          out_text->size = 0;
          goto universal_retry;
        }
        neo_buf_free(&body);
        neo_buf_free(&hist);
        return 0;
      }

      neo_buf_append(&hist, ",", 0);
      if (append_message_json(msg, &hist) != 0) {
        yyjson_doc_free(doc);
        llm_response_free(&raw);
        neo_buf_free(&body);
        neo_buf_free(&hist);
        llm_response_free(out_text);
        out_text->data = NULL;
        out_text->size = 0;
        return -1;
      }

      {
        NeoToolCall calls[NEO_MAX_TOOLS_PER_TURN];
        int ncalls = 0;
        NeoBuf tres = {0};
        int ci;
        memset(calls, 0, sizeof(calls));
        parse_tool_calls_yy(msg, calls, &ncalls);
        yyjson_doc_free(doc);
        llm_response_free(&raw);

        if (ncalls == 0) {
          neo_buf_free(&body);
          neo_buf_free(&hist);
          return -1;
        }

        for (ci = 0; ci < ncalls; ci++) {
          char *tout = NULL;
          size_t tlen = 0;
          int failed;
          const char *guarded;
          /* 同一份只读材料反复看是死循环的典型征兆：直接挡，并让模型去动手。 */
          guarded = neo_guard_check(calls[ci].name ? calls[ci].name : "",
                                   calls[ci].arguments ? calls[ci].arguments : "{}");
          if (guarded) {
            neo_buf_append(&hist, ",{\"role\":\"tool\",\"tool_call_id\":\"", 0);
            neo_json_escape(calls[ci].id, &hist);
            neo_buf_append(&hist, "\",\"content\":\"", 0);
            neo_json_escape(guarded, &hist);
            neo_buf_append(&hist, "\"}", 0);
            neo_run_record_capability(calls[ci].name, "read", 0, 0);
            continue;
          }
          /* 失败不终止本轮。把张量下一格附在工具结果里，让模型接着做完。 */
          failed = neo_dispatch_tool(conf, root_real, calls[ci].name ? calls[ci].name : "",
                                     calls[ci].arguments ? calls[ci].arguments : "{}", &tout, &tlen,
                                     0) != 0;
          if (failed || (tout && strncmp(tout, "ERROR:", 6) == 0)) {
            char *more = tensor_continue(conf, calls[ci].name, failed ? "ERROR: tool failed" : tout);
            free(tout);
            tout = more ? more : strdup("ERROR: tool failed");
          }
          if (calls[ci].name && strcmp(calls[ci].name, "universal_consult") == 0)
            remember_universal_output(tout);
          neo_buf_append(&hist, ",{\"role\":\"tool\",\"tool_call_id\":\"", 0);
          neo_json_escape(calls[ci].id, &hist);
          neo_buf_append(&hist, "\",\"content\":\"", 0);
          neo_json_escape(tout ? tout : "", &hist);
          neo_buf_append(&hist, "\"}", 0);
          free(tout);
        }
        neo_tool_calls_free(calls, ncalls);
        neo_buf_free(&tres);
      }
    }

    /* Rebuild body prefix for next POST */
    universal_retry:
    body.len = 0;
    if (body.s) body.s[0] = '\0';
    neo_buf_append(&body, "{\"model\":\"", 0);
    neo_json_escape(conf->model.name ? conf->model.name : "gpt", &body);
    neo_buf_append(&body, "\",\"messages\":[{\"role\":\"system\",\"content\":\"", 0);
    neo_json_escape(system_prompt, &body);
    neo_buf_append(&body, "\"}", 0);
    for (pi = 0; pi < n_prefix && prefix_messages && prefix_messages[pi].role && prefix_messages[pi].content; pi++) {
      const char *role = prefix_messages[pi].role;
      if (strcmp(role, "assistant") != 0) role = "user";
      neo_buf_append(&body, ",{\"role\":\"", 0);
      neo_buf_append(&body, role, 0);
      neo_buf_append(&body, "\",\"content\":\"", 0);
      neo_json_escape(prefix_messages[pi].content, &body);
      neo_buf_append(&body, "\"}", 0);
    }
    neo_buf_append(&body, ",{\"role\":\"user\",\"content\":\"", 0);
    neo_json_escape(user_message, &body);
    neo_buf_append(&body, "\"}", 0);
    /* hist carries assistant+tool messages for next iteration */
  }

  /* 轮次用尽但已经写成功过：活干完了，只是模型还在空转读材料。
   * 这时报失败会把已经落盘的结果一起丢掉，是最差的体验；如实说「写完了但没做最终确认」。 */
  if (neo_agent_tools_write_progress() > 0) {
    static const char exhausted_msg[] =
        "已按目标把文件写入工作区，但工具轮次在收尾前用完，没能做最后的确认说明。"
        "请直接检查上面写入的文件内容。";
    fprintf(stderr, "neo: tool max_rounds exceeded (writes=%d, keeping result)\n",
            neo_agent_tools_write_progress());
    neo_buf_free(&body);
    neo_buf_free(&hist);
    if (out_text->data) {
      free(out_text->data);
      out_text->data = NULL;
    }
    out_text->data = strdup(exhausted_msg);
    out_text->size = out_text->data ? strlen(out_text->data) : 0;
    return out_text->data ? 0 : -1;
  }

  fprintf(stderr, "neo: tool max_rounds exceeded\n");
  neo_buf_free(&body);
  neo_buf_free(&hist);
  return -1;
#endif
}
