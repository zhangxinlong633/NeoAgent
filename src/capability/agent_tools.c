/*
 * 反应式工具循环与本地 builtin：按 Capability Matrix 名分发。
 * 路径必须落在 root 的 realpath 之下；禁止绝对路径与 ".." 段。
 */
#include "agent_tools.h"
#include "capability_dir.h"
#include "capability_matrix.h"
#include "command_tools.h"
#include "doc_read.h"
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
#include <regex.h>
#include <sys/stat.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#endif

#define NEO_MAX_TOOLS_PER_TURN 16
#define NEO_BODY_INIT (256 * 1024)

/* 定义在文件末尾（万能兜底），分发处要先看到原型。 */
int capability_dir_universal(const agent_config_t *conf, const char *args_json, char **out_text);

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

static int neo_build_tools_json(NeoBuf *b, const agent_config_t *conf, const char *query_hint) {
  capability_matrix_t m;
  char *json;
  int r;
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, conf) != 0) {
    capability_matrix_free(&m);
    return -1;
  }
  json = capability_matrix_tools_json_for_task(&m, conf ? &conf->model.driver : NULL, query_hint);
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

/* 可选整数；缺省返回 0 且 *out_val 不变，类型不对返回 -1。 */
static int extract_int_field_opt(const char *obj, const char *key, long *out_val) {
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
  if (!yyjson_is_int(v) && !yyjson_is_uint(v)) {
    yyjson_doc_free(doc);
    return -1;
  }
  *out_val = (long)yyjson_get_sint(v);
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

/* 路径被拒时的统一说明：带上当前沙箱根，并给出一步就能照做的做法。
 * 只回一句 "path not allowed"，模型只能自己编一段解释倒给用户。 */
static void append_path_denied(NeoBuf *result, const char *root_real, const char *rel) {
  neo_buf_append(result, "ERROR: path not allowed: ", 0);
  neo_json_escape(rel ? rel : "", result);
  neo_buf_append(result, "（沙箱根是 ", 0);
  neo_json_escape(root_real ? root_real : ".", result);
  if (rel && rel[0] == '/')
    neo_buf_append(result,
                   "；绝对路径不读。若目标在根之外：用 `neo -C <目录> \"问题\"` 从那里运行"
                   "（shell 里也可以先内建 cd 再问）。不要就此停下，也不要让用户手动搬仓库。",
                   0);
  else if (rel && strstr(rel, ".."))
    neo_buf_append(result, "；不能含 ..。改用根下的相对路径。", 0);
  else
    neo_buf_append(result, "；路径越出根或落在禁写目录。改用根下的相对路径。", 0);
}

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
  const char *auth_end;
  const char *at;
  const char *end;
  size_t n;
  if (strncmp(url, "https://", 8) != 0) return -1;
  p = url + 8;
  /* 先界定 authority 段（到 / ? # 为止），再在里面找 userinfo 的 '@'。
   * 必须在段内找：否则 https://evil.example?u=@allowed.example 会被解析成
   * allowed.example，而实际请求打到 evil.example —— 白名单被绕过。 */
  auth_end = p;
  while (*auth_end != '\0' && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;
  at = NULL;
  {
    const char *q;
    for (q = p; q < auth_end; q++) {
      if (*q == '@') at = q; /* 取最后一个 '@'，与浏览器语义一致 */
    }
  }
  if (at != NULL) p = at + 1;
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

/* 把 3xx 的 Location 解析成绝对 URL。
 * 支持 https 绝对地址与以 / 开头的同站路径；其余（http://、//host、相对路径）一律拒绝，
 * 避免顺着跳转跑出白名单或降级到明文。成功返回 0。 */
static int http_resolve_location(const char *base, const char *loc, char *out, size_t out_cap) {
  char basehost[256];
  const char *p;
  size_t plen;
  if (!base || !loc || !out || out_cap < 16) return -1;
  if (strncmp(loc, "https://", 8) == 0) {
    if (strlen(loc) + 1 > out_cap) return -1;
    memcpy(out, loc, strlen(loc) + 1);
    return 0;
  }
  if (loc[0] != '/' || loc[1] == '/') return -1;
  if (url_https_extract_host(base, basehost, sizeof(basehost)) != 0) return -1;
  /* base 到 host+port 结束处，保留端口。 */
  p = strstr(base, "://");
  if (!p) return -1;
  p += 3;
  plen = strcspn(p, "/?#");
  if ((size_t)(p - base) + plen + strlen(loc) + 1 > out_cap) return -1;
  {
    size_t pre = (size_t)(p - base) + plen;
    memcpy(out, base, pre);
    memcpy(out + pre, loc, strlen(loc) + 1);
  }
  return 0;
}

#define HTTP_MAX_REDIRECTS 3

static int tool_http_get(const agent_config_t *conf, const char *args_json, NeoBuf *result) {
  char urlbuf[2048];
  char cur[2048];
  char next[2048];
  char host[256];
  neo_http_response_t hr;
  size_t max_bytes;
  int hop;
  if (!conf->tools.http_fetch_enabled || conf->tools.http_allow_hosts == NULL || conf->tools.http_allow_hosts[0] == '\0')
    return neo_buf_append(result, "ERROR: http_get disabled (set http_fetch_enabled: true and http_allow_hosts)", 0);
  if (extract_string_field(args_json, "url", urlbuf, sizeof(urlbuf)) != 0)
    return neo_buf_append(result, "ERROR: missing url", 0);
  if (url_https_extract_host(urlbuf, host, sizeof(host)) != 0)
    return neo_buf_append(result, "ERROR: url must be https://hostname/... (no IPv6 literal)", 0);
  if (!http_host_in_allowlist(host, conf->tools.http_allow_hosts))
    return neo_buf_append(result, "ERROR: host not in tools.http_allow_hosts", 0);

  max_bytes = (size_t)(conf->tools.http_fetch_max_bytes > 0 ? conf->tools.http_fetch_max_bytes : 262144);
  snprintf(cur, sizeof(cur), "%s", urlbuf);

  /* 逐跳跟随 3xx：每一跳都重新过 https + 主机白名单，不跟随就永远拿不到跳转后的正文。 */
  for (hop = 0;; hop++) {
    memset(&hr, 0, sizeof(hr));
    if (neo_http_get(cur, max_bytes, 30, &hr) != 0) {
      neo_http_response_free(&hr);
      return neo_buf_append(result, "ERROR: http request failed", 0);
    }
    if (hr.status < 300 || hr.status >= 400 || !hr.location) break;
    if (hop >= HTTP_MAX_REDIRECTS) {
      neo_http_response_free(&hr);
      return neo_buf_append(result, "ERROR: too many redirects (limit 3)", 0);
    }
    if (http_resolve_location(cur, hr.location, next, sizeof(next)) != 0) {
      /* 先拿 location 文案再 free，否则日志里恒为空。 */
      char locbuf[512];
      snprintf(locbuf, sizeof(locbuf), "%s", hr.location ? hr.location : "");
      neo_http_response_free(&hr);
      neo_buf_append(result, "ERROR: cannot follow redirect: ", 0);
      neo_buf_append(result, locbuf, 0);
      neo_buf_append(result, "（只跟随 https 绝对地址或同站 / 路径）", 0);
      return 0;
    }
    if (url_https_extract_host(next, host, sizeof(host)) != 0 ||
        !http_host_in_allowlist(host, conf->tools.http_allow_hosts)) {
      neo_http_response_free(&hr);
      neo_buf_append(result, "ERROR: redirect target not allowed: ", 0);
      neo_buf_append(result, next, 0);
      return 0;
    }
    fprintf(stderr, "neo tool: http_get redirect -> %s\n", next);
    snprintf(cur, sizeof(cur), "%s", next);
    neo_http_response_free(&hr);
  }

  if (hop > 0) {
    char hb[64];
    snprintf(hb, sizeof(hb), "redirects: %d\n", hop);
    neo_buf_append(result, hb, 0);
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

static int host_is_public(const char *host) {
  struct addrinfo hints, *res = NULL, *rp;
  int ok = 0;
  if (!host || !host[0]) return 0;
  if (strcasecmp(host, "localhost") == 0) return 0;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, "443", &hints, &res) != 0) return 0;
  for (rp = res; rp; rp = rp->ai_next) {
    if (rp->ai_family == AF_INET) {
      unsigned ip = ntohl(((struct sockaddr_in *)rp->ai_addr)->sin_addr.s_addr);
      unsigned a = ip >> 24, b = (ip >> 16) & 255;
      if (a == 0 || a == 10 || a == 127 || (a == 169 && b == 254) ||
          (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || a >= 224)
        continue;
      ok = 1;
      break;
    }
    if (rp->ai_family == AF_INET6) {
      const unsigned char *b = ((struct sockaddr_in6 *)rp->ai_addr)->sin6_addr.s6_addr;
      int loop = 1, i;
      for (i = 0; i < 15; i++) if (b[i]) loop = 0;
      if (loop && b[15] == 1) continue;
      if ((b[0] & 0xfe) == 0xfc) continue;
      if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) continue;
      ok = 1;
      break;
    }
  }
  freeaddrinfo(res);
  return ok;
}

static void url_encode_query(const char *in, char *out, size_t cap) {
  static const char *hex = "0123456789ABCDEF";
  size_t n = 0;
  for (; in && *in && n + 4 < cap; in++) {
    unsigned char c = (unsigned char)*in;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out[n++] = (char)c;
    } else if (c == ' ') {
      out[n++] = '+';
    } else {
      out[n++] = '%';
      out[n++] = hex[c >> 4];
      out[n++] = hex[c & 15];
    }
  }
  out[n] = '\0';
}

static int url_decode_inplace(char *s) {
  char *r = s, *w = s;
  while (*r) {
    if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
      char hex[3] = {r[1], r[2], 0};
      *w++ = (char)strtol(hex, NULL, 16);
      r += 3;
    } else if (*r == '+') {
      *w++ = ' ';
      r++;
    } else {
      *w++ = *r++;
    }
  }
  *w = '\0';
  return 0;
}

/* 从 DuckDuckGo HTML 结果里抽出标题和链接。页面结构变了就少给几条，不编造结果。 */
static void search_collect(const char *html, NeoBuf *result) {
  const char *p = html;
  int n = 0;
  while (p && n < 8) {
    const char *hit = strstr(p, "result__a");
    const char *href, *gt, *end, *uddg;
    char url[1024], title[300];
    size_t tlen;
    if (!hit) break;
    href = strstr(hit, "href=\"");
    if (!href) break;
    href += 6;
    end = strchr(href, '"');
    if (!end || (size_t)(end - href) >= sizeof(url)) break;
    memcpy(url, href, (size_t)(end - href));
    url[end - href] = '\0';
    uddg = strstr(url, "uddg=");
    if (uddg) {
      char *amp;
      memmove(url, uddg + 5, strlen(uddg + 5) + 1);
      amp = strchr(url, '&');
      if (amp) *amp = '\0';
      url_decode_inplace(url);
    }
    gt = strchr(end, '>');
    if (!gt) break;
    end = strstr(gt + 1, "</a>");
    if (!end) break;
    tlen = (size_t)(end - gt - 1);
    if (tlen >= sizeof(title)) tlen = sizeof(title) - 1;
    memcpy(title, gt + 1, tlen);
    title[tlen] = '\0';
    neo_buf_append(result, title, 0);
    neo_buf_append(result, "\n", 0);
    neo_buf_append(result, url, 0);
    neo_buf_append(result, "\n\n", 0);
    n++;
    p = end + 4;
  }
  if (n == 0) neo_buf_append(result, "ERROR: no search results parsed", 0);
}

static int tool_web_search(const agent_config_t *conf, const char *args_json, NeoBuf *result) {
  char query[512], encoded[1536], url[1800];
  neo_http_response_t hr;
  if (!conf->tools.web_search_enabled)
    return neo_buf_append(result, "ERROR: web_search disabled (set web_search_enabled: true)", 0);
  if (extract_string_field(args_json, "query", query, sizeof(query)) != 0 || !query[0])
    return neo_buf_append(result, "ERROR: missing query", 0);
  url_encode_query(query, encoded, sizeof(encoded));
  snprintf(url, sizeof(url), "https://html.duckduckgo.com/html/?q=%s", encoded);
  memset(&hr, 0, sizeof(hr));
  if (neo_http_get(url, 262144, 30, &hr) != 0 || !hr.body) {
    neo_http_response_free(&hr);
    return neo_buf_append(result, "ERROR: web_search request failed", 0);
  }
  search_collect(hr.body, result);
  neo_http_response_free(&hr);
  return 0;
}

static int tool_web_fetch(const agent_config_t *conf, const char *args_json, NeoBuf *result) {
  char urlbuf[2048], cur[2048], next[2048], host[256];
  neo_http_response_t hr;
  size_t max_bytes;
  int hop;
  if (!conf->tools.web_fetch_enabled)
    return neo_buf_append(result, "ERROR: web_fetch disabled (set web_fetch_enabled: true)", 0);
  if (extract_string_field(args_json, "url", urlbuf, sizeof(urlbuf)) != 0)
    return neo_buf_append(result, "ERROR: missing url", 0);
  max_bytes = (size_t)(conf->tools.http_fetch_max_bytes > 0 ? conf->tools.http_fetch_max_bytes : 262144);
  snprintf(cur, sizeof(cur), "%s", urlbuf);
  for (hop = 0;; hop++) {
    if (url_https_extract_host(cur, host, sizeof(host)) != 0)
      return neo_buf_append(result, "ERROR: url must be https://hostname/...", 0);
    /* 搜索和任意抓取不能变成打内网的跳板。 */
    if (!host_is_public(host))
      return neo_buf_append(result, "ERROR: host is not a public address", 0);
    memset(&hr, 0, sizeof(hr));
    if (neo_http_get(cur, max_bytes, 30, &hr) != 0) {
      neo_http_response_free(&hr);
      return neo_buf_append(result, "ERROR: http request failed", 0);
    }
    if (hr.status < 300 || hr.status >= 400 || !hr.location) break;
    if (hop >= HTTP_MAX_REDIRECTS) {
      neo_http_response_free(&hr);
      return neo_buf_append(result, "ERROR: too many redirects (limit 3)", 0);
    }
    if (http_resolve_location(cur, hr.location, next, sizeof(next)) != 0) {
      neo_http_response_free(&hr);
      return neo_buf_append(result, "ERROR: cannot follow redirect", 0);
    }
    snprintf(cur, sizeof(cur), "%s", next);
    neo_http_response_free(&hr);
  }
  neo_buf_append(result, "HTTP ", 0);
  {
    char nb[40];
    snprintf(nb, sizeof(nb), "%ld\n", hr.status);
    neo_buf_append(result, nb, 0);
  }
  if (hr.body && hr.body_len > 0) neo_buf_append(result, hr.body, hr.body_len);
  if (max_bytes > 0 && hr.body_len >= max_bytes) neo_buf_append(result, "\n...[truncated]", 0);
  neo_http_response_free(&hr);
  return 0;
}

static int tool_read_document(const agent_config_t *conf, const char *root_real, const char *args_json,
                              NeoBuf *result) {
  char rel[PATH_MAX], full[PATH_MAX];
  char *text = NULL;
  size_t len = 0;
  int cap = conf->tools.max_read_bytes > 0 ? conf->tools.max_read_bytes : 262144;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    append_path_denied(result, root_real, rel);
    return 0;
  }
  if (neo_doc_read(full, cap, &text, &len) != 0 && !text)
    return neo_buf_append(result, "ERROR: document read failed", 0);
  neo_buf_append(result, text ? text : "", len);
  free(text);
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
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    append_path_denied(result, root_real, rel);
    return 0;
  }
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

/* grep 的匹配选项：字面量或 POSIX 正则，可带前后文行数。 */
typedef struct {
  const char *text; /* 字面量（regex=0） */
  regex_t re;       /* regex=1 时有效 */
  int use_regex;
  int context; /* 匹配行前后各多带几行 */
} grep_opt_t;

static int grep_line_match(const grep_opt_t *opt, const char *line) {
  if (!opt) return 0;
  if (opt->use_regex) return regexec(&opt->re, line, 0, NULL, 0) == 0;
  return strstr(line, opt->text) != NULL;
}

static int grep_file(const char *full, const char *rel_display, const grep_opt_t *opt, int *left,
                     NeoBuf *result) {
  FILE *f;
  char line[8192];
  int lineno = 0;
  int last_printed = 0; /* 上一行已输出的行号，用于插分隔与避免重复 */
  /* 环形缓冲：存最近 ctx 行，命中时回头补上文。 */
  int ctx = opt ? opt->context : 0;
  char **ring = NULL;
  int ring_cap = 0, ring_n = 0, ring_start = 0;
  int after_left = 0;
  int i;

  if (*left <= 0) return 0;
  if (ctx > 0) {
    ring_cap = ctx;
    ring = calloc((size_t)ring_cap, sizeof(char *));
    if (!ring) return 0;
  }
  f = fopen(full, "rb");
  if (!f) {
    free(ring);
    return 0;
  }
  while (*left > 0 && fgets(line, sizeof(line), f)) {
    size_t L;
    int matched;
    lineno++;
    L = strlen(line);
    while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = '\0';
    matched = grep_line_match(opt, line);

    if (matched) {
      char hdr[PATH_MAX + 64];
      /* 上下文之间用 "--" 分隔，便于区分不连续的片段。 */
      if (last_printed && lineno - last_printed > 1) {
        if (neo_buf_append(result, "--\n", 0) != 0) goto fail;
      }
      /* 先补上文（环形缓冲里尚未打印的部分）。 */
      for (i = 0; i < ring_n; i++) {
        int idx = (ring_start + i) % ring_cap;
        int ln = lineno - ring_n + i;
        if (!ring[idx] || ln <= last_printed) continue;
        {
          char hdr2[PATH_MAX + 64];
          snprintf(hdr2, sizeof(hdr2), "%s-%d-", rel_display, ln);
          if (neo_buf_append(result, hdr2, 0) != 0 || neo_buf_append(result, ring[idx], 0) != 0 ||
              neo_buf_append(result, "\n", 1) != 0)
            goto fail;
          last_printed = ln;
        }
      }
      snprintf(hdr, sizeof(hdr), "%s:%d:", rel_display, lineno);
      if (neo_buf_append(result, hdr, 0) != 0 || neo_buf_append(result, line, 0) != 0 ||
          neo_buf_append(result, "\n", 1) != 0)
        goto fail;
      last_printed = lineno;
      (*left)--;
      after_left = ctx;
    } else if (after_left > 0) {
      char hdr[PATH_MAX + 64];
      snprintf(hdr, sizeof(hdr), "%s-%d-", rel_display, lineno);
      if (neo_buf_append(result, hdr, 0) != 0 || neo_buf_append(result, line, 0) != 0 ||
          neo_buf_append(result, "\n", 1) != 0)
        goto fail;
      last_printed = lineno;
      after_left--;
    }

    if (ctx > 0) {
      /* 维护环形缓冲（未打印的行作为潜在上文）。 */
      if (ring_n < ring_cap) {
        ring[(ring_start + ring_n) % ring_cap] = strdup(line);
        ring_n++;
      } else {
        free(ring[ring_start]);
        ring[ring_start] = strdup(line);
        ring_start = (ring_start + 1) % ring_cap;
      }
    }
  }
  fclose(f);
  for (i = 0; i < ring_n; i++) free(ring[(ring_start + i) % ring_cap]);
  free(ring);
  return 0;
fail:
  fclose(f);
  for (i = 0; i < ring_n; i++) free(ring[(ring_start + i) % ring_cap]);
  free(ring);
  return -1;
}

static int grep_walk(const char *root_real, const char *rel, const grep_opt_t *opt, const char *glob,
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
    return grep_file(full, rel, opt, left, result);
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
      if (grep_walk(root_real, child_rel + 2, opt, glob, left, depth + 1, result) != 0) {
        closedir(d);
        return -1;
      }
    } else if (grep_walk(root_real, child_rel, opt, glob, left, depth + 1, result) != 0) {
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
  long ctx = 0;
  int left = 50;
  int use_regex = 0;
  grep_opt_t opt;
  (void)conf;
  memset(&opt, 0, sizeof(opt));
  if (extract_string_field(args_json, "pattern", pattern, sizeof(pattern)) != 0 || !pattern[0])
    return neo_buf_append(result, "ERROR: missing pattern", 0);
  if (extract_string_field(args_json, "path", path, sizeof(path)) != 0 || !path[0])
    strcpy(path, ".");
  if (extract_string_field(args_json, "glob", glob, sizeof(glob)) != 0)
    glob[0] = '\0';
  /* 正则与上下文行可选；默认仍是字面量匹配，老调用方行为不变。 */
  extract_bool_field_opt(args_json, "regex", &use_regex);
  if (extract_int_field_opt(args_json, "context", &ctx) != 0) ctx = 0;
  if (ctx < 0) ctx = 0;
  if (ctx > 5) ctx = 5;
  opt.text = pattern;
  opt.context = (int)ctx;
  if (use_regex) {
    int rc = regcomp(&opt.re, pattern, REG_EXTENDED | REG_NOSUB);
    if (rc != 0) {
      char msg[256];
      char out[384];
      regerror(rc, &opt.re, msg, sizeof(msg));
      snprintf(out, sizeof(out), "ERROR: bad regex: %s", msg);
      return neo_buf_append(result, out, 0);
    }
    opt.use_regex = 1;
  }
  if (grep_walk(root_real, path, &opt, glob[0] ? glob : NULL, &left, 0, result) != 0) {
    if (opt.use_regex) regfree(&opt.re);
    return -1;
  }
  if (opt.use_regex) regfree(&opt.re);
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
  long offset = 0;
  long limit = 0;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  if (extract_int_field_opt(args_json, "offset", &offset) != 0)
    return neo_buf_append(result, "ERROR: offset must be an integer", 0);
  if (extract_int_field_opt(args_json, "limit", &limit) != 0)
    return neo_buf_append(result, "ERROR: limit must be an integer", 0);
  if (offset < 0) offset = 0;
  if (limit < 0) limit = 0;
  char full[PATH_MAX];
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    append_path_denied(result, root_real, rel);
    return 0;
  }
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

  /* 按行取一段：大文件不必整读，也不必卸到 offload 再回头找。 */
  if (offset > 0 || limit > 0) {
    char line[4096];
    long lineno = 0;
    long emitted = 0;
    long stop = limit > 0 ? offset + limit : -1;
    long total_lines = 0;
    int overflow = 0;
    while (fgets(line, (int)sizeof(line), f)) {
      size_t ln = strlen(line);
      total_lines++;
      if (ln + 1 == sizeof(line) && line[ln - 1] != '\n') overflow = 1;
      if (lineno < offset) {
        lineno++;
        continue;
      }
      if (stop > 0 && lineno >= stop) {
        lineno++;
        continue;
      }
      if ((int)result->len + (int)ln > cap) {
        neo_buf_append(result,
                       "\n...[stderr: 已到 max_read_bytes 上限；用 offset 从下一行继续]\n", 0);
        break;
      }
      if (neo_buf_append(result, line, ln) != 0) {
        fclose(f);
        return -1;
      }
      emitted++;
      lineno++;
    }
    fclose(f);
    if (emitted == 0) {
      char note[160];
      snprintf(note, sizeof(note),
               "ERROR: offset %ld 超出范围（文件共 %ld 行）。不传 offset 可整读。", offset,
               total_lines);
      return neo_buf_append(result, note, 0);
    }
    if (overflow) neo_buf_append(result, "\n...[stderr: 有超过 4096 字节的行被截断]\n", 0);
    return 0;
  }

  if (sz > cap) {
    char note[200];
    fclose(f);
    /* 大文件不要只说「太大」：给出总行数与分段读法，模型才有下一步。 */
    snprintf(note, sizeof(note),
             "ERROR: file too large (%ld bytes > %d). 改用 read_file 带 offset/limit 分段读，"
             "例如 {\"path\":\"%s\",\"offset\":0,\"limit\":200}。",
             sz, cap, rel);
    return neo_buf_append(result, note, 0);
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
    append_path_denied(result, root_real, rel);
    return 0;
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

static int resolve_file_arg(const char *root_real, const char *args_json, const char *key,
                            char *rel, size_t rel_cap, char *full, size_t full_cap, NeoBuf *result) {
  if (extract_string_field(args_json, key, rel, rel_cap) != 0) {
    neo_buf_append(result, "ERROR: missing ", 0);
    neo_buf_append(result, key, 0);
    return -1;
  }
  if (resolve_under_root(root_real, rel, full, full_cap) != 0) {
    append_path_denied(result, root_real, rel);
    return -1;
  }
  return 0;
}

static int tool_delete_file(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
  char rel[PATH_MAX], full[PATH_MAX];
  struct stat st;
  (void)conf;
  if (resolve_file_arg(root_real, args_json, "path", rel, sizeof(rel), full, sizeof(full), result) != 0)
    return 0;
  if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
    return neo_buf_append(result, "ERROR: delete_file only removes a regular file", 0);
  if (unlink(full) != 0) {
    neo_buf_append(result, "ERROR: delete failed: ", 0);
    neo_json_escape(strerror(errno), result);
    return 0;
  }
  return neo_buf_append(result, "ok", 0);
}

static int copy_regular_file(const char *src, const char *dst) {
  FILE *in = fopen(src, "rb");
  FILE *out;
  char buf[8192];
  size_t n;
  if (!in) return -1;
  out = fopen(dst, "wb");
  if (!out) {
    fclose(in);
    return -1;
  }
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      fclose(in);
      fclose(out);
      unlink(dst);
      return -1;
    }
  }
  fclose(in);
  if (fclose(out) != 0) {
    unlink(dst);
    return -1;
  }
  return 0;
}

static int tool_copy_or_move(const char *root_real, const char *args_json, NeoBuf *result, int move) {
  char src_rel[PATH_MAX], dst_rel[PATH_MAX], src[PATH_MAX], dst[PATH_MAX];
  struct stat st;
  if (resolve_file_arg(root_real, args_json, "source", src_rel, sizeof(src_rel), src, sizeof(src), result) != 0)
    return 0;
  /* 目标可以尚不存在：resolve_under_root 要求父目录已在 root 下。 */
  if (extract_string_field(args_json, "dest", dst_rel, sizeof(dst_rel)) != 0)
    return neo_buf_append(result, "ERROR: missing dest", 0);
  if (path_is_safe_rel(dst_rel)) {
    char parent[PATH_MAX];
    size_t i, slash = 0;
    char err[128];
    memcpy(parent, dst_rel, strlen(dst_rel) + 1);
    for (i = 0; parent[i]; i++)
      if (parent[i] == '/') slash = i;
    if (slash > 0) {
      parent[slash] = '\0';
      (void)mkdir_p_under_root(root_real, parent, err, sizeof(err));
    }
  }
  if (resolve_under_root(root_real, dst_rel, dst, sizeof(dst)) != 0) {
    append_path_denied(result, root_real, dst_rel);
    return 0;
  }
  if (stat(src, &st) != 0 || !S_ISREG(st.st_mode))
    return neo_buf_append(result, "ERROR: source must be a regular file", 0);
  if (stat(dst, &st) == 0)
    return neo_buf_append(result, "ERROR: dest already exists", 0);
  if (move) {
    if (rename(src, dst) != 0) {
      neo_buf_append(result, "ERROR: move failed: ", 0);
      neo_json_escape(strerror(errno), result);
      return 0;
    }
  } else if (copy_regular_file(src, dst) != 0) {
    return neo_buf_append(result, "ERROR: copy failed", 0);
  }
  return neo_buf_append(result, "ok", 0);
}

static int tool_copy_file(const agent_config_t *conf, const char *root_real, const char *args_json,
                          NeoBuf *result) {
  (void)conf;
  return tool_copy_or_move(root_real, args_json, result, 0);
}

static int tool_move_file(const agent_config_t *conf, const char *root_real, const char *args_json,
                          NeoBuf *result) {
  (void)conf;
  return tool_copy_or_move(root_real, args_json, result, 1);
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
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    append_path_denied(result, root_real, rel);
    return 0;
  }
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
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    append_path_denied(result, root_real, rel);
    return 0;
  }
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
  long start_line = 0, end_line = 0;
  int has_range = 0;
  FILE *f;
  const char *p;
  size_t old_len, new_len, max_bytes;
  if (extract_string_field(args_json, "path", rel, sizeof(rel)) != 0)
    return neo_buf_append(result, "ERROR: missing path", 0);
  /* 按行号替换：模型改长文件时逐字匹配经常对不上，行号是更稳的锚点。 */
  has_range = extract_int_field_opt(args_json, "start_line", &start_line) == 0 && start_line > 0;
  if (has_range) {
    /* end_line 缺省时按单行替换处理，避免出现 "0 < start_line" 这种无意义的报错。 */
    if (extract_int_field_opt(args_json, "end_line", &end_line) != 0 || end_line <= 0)
      end_line = start_line;
    if (end_line < start_line) end_line = start_line;
  }
  old_s = malloc(256 * 1024);
  new_s = malloc(256 * 1024);
  if (!old_s || !new_s) {
    free(old_s);
    free(new_s);
    return neo_buf_append(result, "ERROR: oom", 0);
  }
  if (!has_range) {
    if (extract_string_field(args_json, "old_string", old_s, 256 * 1024) != 0 || !old_s[0]) {
      free(old_s);
      free(new_s);
      return neo_buf_append(result,
                            "ERROR: provide old_string (exact text) or start_line/end_line", 0);
    }
    if (extract_string_field(args_json, "new_string", new_s, 256 * 1024) != 0) {
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: missing new_string", 0);
    }
    extract_bool_field_opt(args_json, "replace_all", &replace_all);
  } else {
    if (extract_string_field(args_json, "content", new_s, 256 * 1024) != 0) {
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: missing content (replacement lines)", 0);
    }
  }
  if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
    free(old_s);
    free(new_s);
    append_path_denied(result, root_real, rel);
    return 0;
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

  if (has_range) {
    /* 行号替换：把 [start_line, end_line] 换成 content（空串 = 删除这些行）。
     * 行号 1 起算，与 read_file 的 offset 配合：读到的行号就是能改的行号。 */
    char *outb;
    size_t out_len = 0;
    size_t need;
    long ln = 1;
    int replaced = 0;
    const char *cur = body;
    size_t nlen = strlen(new_s);
    need = (size_t)sz + nlen + 2;
    outb = malloc(need);
    if (!outb) {
      free(body);
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: oom", 0);
    }
    while (*cur) {
      const char *line_end = strchr(cur, '\n');
      size_t line_len = line_end ? (size_t)(line_end - cur) + 1 : strlen(cur);
      if (ln < start_line) {
        memcpy(outb + out_len, cur, line_len);
        out_len += line_len;
      } else if (ln == start_line) {
        memcpy(outb + out_len, new_s, nlen);
        out_len += nlen;
        replaced = 1;
        /* 替换内容不以换行结尾、而后面还有原始行时补一个换行，避免粘行。 */
        {
          const char *after = cur;
          long scan = ln;
          while (after && *after && scan < end_line) {
            const char *e2 = strchr(after, '\n');
            after = e2 ? e2 + 1 : NULL;
            scan++;
          }
          if (after && *after && nlen > 0 && new_s[nlen - 1] != '\n') outb[out_len++] = '\n';
        }
      } else if (ln > end_line) {
        memcpy(outb + out_len, cur, line_len);
        out_len += line_len;
      }
      if (!line_end) break;
      cur = line_end + 1;
      ln++;
    }
    if (!replaced) {
      free(outb);
      free(body);
      free(old_s);
      free(new_s);
      return neo_buf_append(result, "ERROR: start_line 超出文件行数", 0);
    }
    outb[out_len] = '\0';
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
    free(body);
    free(old_s);
    free(new_s);
    {
      char msg[96];
      snprintf(msg, sizeof(msg), "ok replaced lines %ld-%ld", start_line, end_line);
      return neo_buf_append(result, msg, 0);
    }
  }

  old_len = strlen(old_s);
  for (p = body; (p = strstr(p, old_s)) != NULL; p += old_len) hits++;
  if (hits == 0) {
    /* 找不到时给出最近似位置，让模型一步自纠，而不是盲改参数重试。 */
    char hint[256];
    hint[0] = '\0';
    {
      char first[128];
      size_t fi = 0;
      long lineno = 1;
      const char *q = body;
      const char *probe = old_s;
      /* 取 old_string 第一个非空行作为探针（不动 old_s，后面还要 free）。 */
      while (*probe == ' ' || *probe == '\t' || *probe == '\n' || *probe == '\r') probe++;
      while (probe[fi] && probe[fi] != '\n' && probe[fi] != '\r' && fi + 1 < sizeof(first)) {
        first[fi] = probe[fi];
        fi++;
      }
      first[fi] = '\0';
      while (fi > 0 && (first[fi - 1] == ' ' || first[fi - 1] == '\t')) fi--;
      first[fi] = '\0';
      if (first[0]) {
        while (q && *q) {
          const char *e = strchr(q, '\n');
          size_t len = e ? (size_t)(e - q) : strlen(q);
          char linebuf[256];
          size_t cpy = len < sizeof(linebuf) - 1 ? len : sizeof(linebuf) - 1;
          memcpy(linebuf, q, cpy);
          linebuf[cpy] = '\0';
          if (strstr(linebuf, first)) {
            snprintf(hint, sizeof(hint),
                     "ERROR: old_string not found; line %ld looks similar: %.120s", lineno,
                     linebuf);
            break;
          }
          q = e ? e + 1 : NULL;
          lineno++;
        }
      }
    }
    free(body);
    free(old_s);
    free(new_s);
    return neo_buf_append(result, hint[0] ? hint
                                          : "ERROR: old_string not found; use grep to locate the "
                                            "exact text or edit_file with start_line/end_line",
                          0);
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

#if defined(__APPLE__) || defined(__linux__)
/* ---- apply_patch：一次改多个文件，全部成功才落盘 ---- */

/* 读整个文件到堆；不存在或过大返回 -1。*/
static int patch_read_all(const char *full, long max_bytes, char **out) {
  FILE *f = fopen(full, "rb");
  long sz;
  char *buf;
  *out = NULL;
  if (!f) return -1;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  sz = ftell(f);
  if (sz < 0 || sz > max_bytes) {
    fclose(f);
    return -1;
  }
  rewind(f);
  buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(f);
    return -1;
  }
  if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    fclose(f);
    free(buf);
    return -1;
  }
  fclose(f);
  buf[sz] = '\0';
  *out = buf;
  return 0;
}

/* 在内存里按字面量替换；hits 返回命中数。成功返回 0 并替换 *body。*/
static int patch_replace_text(char **body, const char *old_s, const char *new_s, int replace_all,
                              int *nrep_out) {
  char *cur = *body;
  size_t old_len = strlen(old_s), new_len = strlen(new_s);
  int hits = 0;
  const char *p;
  char *outb;
  size_t out_len = 0;
  int left;
  if (old_len == 0) return -1;
  for (p = cur; (p = strstr(p, old_s)) != NULL; p += old_len) hits++;
  if (hits == 0) return -1;
  if (hits > 1 && !replace_all) return -2;
  outb = malloc(strlen(cur) + (size_t)(replace_all ? hits : 1) * (new_len + 1) + 1);
  if (!outb) return -1;
  left = replace_all ? hits : 1;
  p = cur;
  while (left > 0) {
    char *hit = strstr(p, old_s);
    size_t head;
    if (!hit) break;
    head = (size_t)(hit - p);
    memcpy(outb + out_len, p, head);
    out_len += head;
    memcpy(outb + out_len, new_s, new_len);
    out_len += new_len;
    p = hit + old_len;
    left--;
    if (!replace_all) break;
  }
  memcpy(outb + out_len, p, strlen(p) + 1);
  out_len += strlen(p);
  outb[out_len] = '\0';
  free(cur);
  *body = outb;
  if (nrep_out) *nrep_out = replace_all ? hits : 1;
  return 0;
}

/* 在内存里按行号替换 [start_line, end_line] 为 content（可空串=删行）。*/
static int patch_replace_lines(char **body, long start_line, long end_line, const char *content) {
  char *cur = *body;
  char *outb;
  size_t out_len = 0, nlen = strlen(content);
  size_t need = strlen(cur) + nlen + 2;
  long ln = 1;
  int replaced = 0;
  const char *p = cur;
  outb = malloc(need);
  if (!outb) return -1;
  while (*p) {
    const char *line_end = strchr(p, '\n');
    size_t line_len = line_end ? (size_t)(line_end - p) + 1 : strlen(p);
    if (ln < start_line) {
      memcpy(outb + out_len, p, line_len);
      out_len += line_len;
    } else if (ln == start_line) {
      memcpy(outb + out_len, content, nlen);
      out_len += nlen;
      replaced = 1;
      /* 替换文本无结尾换行、后面还有原行时补一个，避免粘行。 */
      {
        const char *after = p;
        long scan = ln;
        while (after && *after && scan < end_line) {
          const char *e2 = strchr(after, '\n');
          after = e2 ? e2 + 1 : NULL;
          scan++;
        }
        if (after && *after && nlen > 0 && content[nlen - 1] != '\n') outb[out_len++] = '\n';
      }
    } else if (ln > end_line) {
      memcpy(outb + out_len, p, line_len);
      out_len += line_len;
    }
    if (!line_end) break;
    p = line_end + 1;
    ln++;
  }
  if (!replaced) {
    free(outb);
    return -2;
  }
  outb[out_len] = '\0';
  free(cur);
  *body = outb;
  return 0;
}
#endif

static int tool_apply_patch(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
#if !defined(__APPLE__) && !defined(__linux__)
  (void)conf;
  (void)root_real;
  (void)args_json;
  (void)result;
  return neo_buf_append(result, "ERROR: apply_patch unsupported on this platform", 0);
#else
  /* 两个阶段：先在内存里把每个文件的编辑全部算完（任何一个失败就整体放弃），
   * 再统一落盘。这样多文件改动不会出现「改了一半」的中间状态。 */
  yyjson_doc *doc;
  yyjson_val *root, *edits;
  size_t n, i;
  long max_bytes = conf && conf->tools.max_read_bytes > 0 ? conf->tools.max_read_bytes : 262144;
  typedef struct {
    char rel[PATH_MAX];
    char full[PATH_MAX];
    char *body;
    char *orig; /* 原始内容，rename 失败时用于回滚 */
    int renamed;
  } pend_t;
  pend_t *pend = NULL;
  int pend_n = 0, pend_cap = 0;
  char **old_s = NULL;
  char **new_s = NULL;
  char msg[512];
  int rc = 0;

  doc = yyjson_read(args_json ? args_json : "{}", strlen(args_json ? args_json : "{}"), 0);
  if (!doc) return neo_buf_append(result, "ERROR: bad args JSON", 0);
  root = yyjson_doc_get_root(doc);
  edits = yyjson_is_obj(root) ? yyjson_obj_get(root, "edits") : NULL;
  if (!yyjson_is_arr(edits) || yyjson_arr_size(edits) == 0) {
    yyjson_doc_free(doc);
    return neo_buf_append(result, "ERROR: edits must be a non-empty array", 0);
  }
  n = yyjson_arr_size(edits);
  if (n > 32) {
    yyjson_doc_free(doc);
    return neo_buf_append(result, "ERROR: too many edits (max 32)", 0);
  }
  old_s = calloc(1, sizeof(char *));
  new_s = calloc(1, sizeof(char *));
  if (!old_s || !new_s) {
    free(old_s);
    free(new_s);
    yyjson_doc_free(doc);
    return neo_buf_append(result, "ERROR: oom", 0);
  }
  *old_s = malloc(256 * 1024);
  *new_s = malloc(256 * 1024);
  if (!*old_s || !*new_s) {
    free(*old_s);
    free(*new_s);
    free(old_s);
    free(new_s);
    yyjson_doc_free(doc);
    return neo_buf_append(result, "ERROR: oom", 0);
  }

  for (i = 0; i < n; i++) {
    yyjson_val *el = yyjson_arr_get(edits, i);
    char *eljson = NULL;
    const char *rel;
    char full[PATH_MAX];
    long start_line = 0, end_line = 0;
    int replace_all = 0;
    int use_range;
    int idx = -1, k;
    pend_t *target = NULL;

    if (!yyjson_is_obj(el)) {
      snprintf(msg, sizeof(msg), "ERROR: edits[%zu] must be an object", i);
      rc = neo_buf_append(result, msg, 0);
      goto done;
    }
    eljson = yyjson_val_write(el, 0, NULL);
    if (!eljson) {
      snprintf(msg, sizeof(msg), "ERROR: edits[%zu] could not be serialized", i);
      rc = neo_buf_append(result, msg, 0);
      goto done;
    }
    {
      static char relbuf[PATH_MAX];
      if (extract_string_field(eljson, "path", relbuf, sizeof(relbuf)) != 0 || !relbuf[0]) {
        snprintf(msg, sizeof(msg), "ERROR: edits[%zu] missing path", i);
        free(eljson);
        rc = neo_buf_append(result, msg, 0);
        goto done;
      }
      rel = relbuf;
      if (resolve_under_root(root_real, rel, full, sizeof(full)) != 0) {
        snprintf(msg, sizeof(msg), "ERROR: edits[%zu] path not allowed: %s", i, rel);
        free(eljson);
        rc = neo_buf_append(result, msg, 0);
        goto done;
      }
      /* 同一文件的多条编辑按顺序叠加到同一个缓冲上。 */
      for (k = 0; k < pend_n; k++) {
        if (strcmp(pend[k].full, full) == 0) {
          idx = k;
          break;
        }
      }
      if (idx >= 0) {
        target = &pend[idx];
      } else {
        char *body = NULL;
        if (pend_n == pend_cap) {
          int nc = pend_cap ? pend_cap * 2 : 8;
          pend_t *np = realloc(pend, (size_t)nc * sizeof(pend_t));
          if (!np) {
            free(eljson);
            rc = neo_buf_append(result, "ERROR: oom", 0);
            goto done;
          }
          pend = np;
          pend_cap = nc;
        }
        if (patch_read_all(full, max_bytes, &body) != 0) {
          snprintf(msg, sizeof(msg), "ERROR: edits[%zu] cannot read %s", i, rel);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
        target = &pend[pend_n];
        snprintf(target->rel, sizeof(target->rel), "%s", rel);
        snprintf(target->full, sizeof(target->full), "%s", full);
        target->body = body;
        /* 备份原内容：rename 阶段一旦失败，用它把已改的文件还原。 */
        target->orig = strdup(body);
        target->renamed = 0;
        pend_n++;
      }
      use_range = extract_int_field_opt(eljson, "start_line", &start_line) == 0 && start_line > 0;
      if (use_range) {
        /* end_line 缺省或越前时按单行处理，与 edit_file 一致。 */
        if (extract_int_field_opt(eljson, "end_line", &end_line) != 0 || end_line < start_line)
          end_line = start_line;
        if (extract_string_field(eljson, "content", *new_s, 256 * 1024) != 0) {
          snprintf(msg, sizeof(msg), "ERROR: edits[%zu] missing content", i);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
        if (patch_replace_lines(&target->body, start_line, end_line, *new_s) != 0) {
          snprintf(msg, sizeof(msg), "ERROR: edits[%zu] line range %ld-%ld not applicable to %s", i,
                   start_line, end_line, rel);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
      } else {
        int applied;
        if (extract_string_field(eljson, "old_string", *old_s, 256 * 1024) != 0 || !(*old_s)[0]) {
          snprintf(msg, sizeof(msg),
                   "ERROR: edits[%zu] needs old_string/new_string or start_line/end_line", i);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
        if (extract_string_field(eljson, "new_string", *new_s, 256 * 1024) != 0) {
          snprintf(msg, sizeof(msg), "ERROR: edits[%zu] missing new_string", i);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
        extract_bool_field_opt(eljson, "replace_all", &replace_all);
        applied = patch_replace_text(&target->body, *old_s, *new_s, replace_all, NULL);
        if (applied != 0) {
          snprintf(msg, sizeof(msg),
                   "ERROR: edits[%zu] old_string %s in %s",
                   i, applied == -2 ? "not unique" : "not found", rel);
          free(eljson);
          rc = neo_buf_append(result, msg, 0);
          goto done;
        }
      }
    }
    free(eljson);
  }

  /* 第二阶段：先把所有临时文件写好，再统一 rename。
   * 任何一个 rename 失败，就用 orig 把已经替换掉的文件还原 ——
   * 这样「要么全改、要么不改」在落盘阶段也成立，不会留下半截文件。 */
  {
    int k;
    int ok = 1;
    for (k = 0; k < pend_n && ok; k++) {
      char tmp[PATH_MAX];
      FILE *f;
      size_t len = strlen(pend[k].body);
      if (snprintf(tmp, sizeof(tmp), "%s.neotmp", pend[k].full) >= (int)sizeof(tmp)) {
        snprintf(msg, sizeof(msg), "ERROR: path too long for temp file: %s", pend[k].rel);
        rc = neo_buf_append(result, msg, 0);
        ok = 0;
        break;
      }
      f = fopen(tmp, "wb");
      if (!f || fwrite(pend[k].body, 1, len, f) != len) {
        if (f) fclose(f);
        unlink(tmp);
        snprintf(msg, sizeof(msg), "ERROR: cannot stage %s", pend[k].rel);
        rc = neo_buf_append(result, msg, 0);
        ok = 0;
        break;
      }
      fclose(f);
    }
    if (ok) {
      /* 临时文件全部就绪；开始替换。失败则回滚已替换的部分。 */
      for (k = 0; k < pend_n; k++) {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s.neotmp", pend[k].full);
        if (rename(tmp, pend[k].full) != 0) {
          int j;
          snprintf(msg, sizeof(msg),
                   "ERROR: cannot replace %s; rolled back %d file(s)", pend[k].rel, k);
          rc = neo_buf_append(result, msg, 0);
          /* 回滚：把已经替换的文件恢复成 orig。 */
          for (j = 0; j < k; j++) {
            char roll[PATH_MAX];
            FILE *rf;
            size_t olen = pend[j].orig ? strlen(pend[j].orig) : 0;
            snprintf(roll, sizeof(roll), "%s.neotmp", pend[j].full);
            rf = fopen(roll, "wb");
            if (rf) {
              if (olen) fwrite(pend[j].orig ? pend[j].orig : "", 1, olen, rf);
              fclose(rf);
              rename(roll, pend[j].full);
            }
          }
          /* 清掉尚未 rename 的临时文件。 */
          for (j = k; j < pend_n && j >= 0; j++) {
            char rest[PATH_MAX];
            snprintf(rest, sizeof(rest), "%s.neotmp", pend[j].full);
            unlink(rest);
          }
          ok = 0;
          break;
        }
      }
    }
    if (ok) {
      snprintf(msg, sizeof(msg), "ok files=%d edits=%zu", pend_n, n);
      rc = neo_buf_append(result, msg, 0);
    }
  }

done:
  if (pend) {
    int k;
    for (k = 0; k < pend_n; k++) {
      free(pend[k].body);
      free(pend[k].orig);
    }
    free(pend);
  }
  if (old_s) {
    free(*old_s);
    free(old_s);
  }
  if (new_s) {
    free(*new_s);
    free(new_s);
  }
  yyjson_doc_free(doc);
  return rc;
#endif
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

/* ---- outline：源码结构概览（函数/结构/类/定义行 + 行号），省去逐文件通读 ---- */

static int outline_trim_dup(const char *s, size_t n, char *out, size_t cap) {
  size_t a = 0;
  while (a < n && (s[a] == ' ' || s[a] == '\t')) a++;
  while (n > a && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
  if (n - a >= cap) n = a + cap - 1;
  memcpy(out, s + a, n - a);
  out[n - a] = '\0';
  return (int)(n - a);
}

/* 启发式：这一行看起来是不是一个顶层定义（函数/结构/类/宏）。
 * 宁可多报也不漏报 —— 模型拿行号再 grep/read 精确确认。 */
static int outline_is_def(const char *line) {
  size_t i = 0;
  int has_open_paren = 0, ends_open_brace = 0;
  size_t len;
  while (line[i] == ' ' || line[i] == '\t') i++;
  if (line[i] == '\0' || line[i] == '\n') return 0;
  /* 跳过注释与预处理，但保留 #define 的宏名。 */
  if (line[i] == '/' && (line[i + 1] == '/' || line[i + 1] == '*')) return 0;
  if (line[i] == '*') return 0;
  if (line[i] == '#') {
    if (strncmp(line + i, "#define ", 8) == 0) {
      const char *p = line + i + 8;
      while (*p == ' ' || *p == '\t') p++;
      /* 只报"有意义"的宏：名字长度 ≥ 4，避免大量 #define X 噪声。 */
      {
        size_t k = 0;
        while (p[k] && p[k] != ' ' && p[k] != '\t' && p[k] != '(' && p[k] != '\n') k++;
        return k >= 4;
      }
    }
    return 0;
  }
  len = strlen(line);
  while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
  if (len > 0 && line[len - 1] == '{') ends_open_brace = 1;
  /* 行内第一个 '(' 在行尾前出现，且该行不在字符串/宏里：函数定义或声明。 */
  for (const char *p = line + i; *p && *p != ';' && *p != '{'; p++) {
    if (*p == '(') {
      has_open_paren = 1;
      break;
    }
  }
  /* C 风格函数定义：`type name(args) {` 或声明行（以 ; 结尾），只认 { 结尾的定义。 */
  if (has_open_paren && ends_open_brace) {
    /* 排除调用点：定义通常无缩进（顶层），这里已允许缩进，但要求左侧有类型词。 */
    if (strstr(line, "if (") == NULL && strstr(line, "for (") == NULL &&
        strstr(line, "while (") == NULL && strstr(line, "switch (") == NULL)
      return 1;
  }
  /* typedef / struct / enum / union / class / interface 等类型定义。 */
  if (strncmp(line + i, "typedef ", 8) == 0) return 1;
  if (strncmp(line + i, "struct ", 7) == 0 || strncmp(line + i, "enum ", 5) == 0 ||
      strncmp(line + i, "union ", 6) == 0) {
    return ends_open_brace || strchr(line, ';') != NULL;
  }
  /* 多语言关键字（轻量覆盖，不做语法分析）。 */
  {
    const char *p = line + i;
    static const char *kw[] = {"function ", "async function ", "class ", "export function ",
                               "def ",      "async def ",      "func ",  "fn ",
                               "pub fn ",   "public class ",   "interface ", "module ",
                               NULL};
    for (int k = 0; kw[k]; k++) {
      if (strncmp(p, kw[k], strlen(kw[k])) == 0) {
        /* function 关键字后面要有 '('；class/def 后面要有名字。 */
        if (strstr(kw[k], "function") || strstr(kw[k], "def") || strstr(kw[k], "func"))
          return strchr(p, '(') != NULL;
        return 1;
      }
    }
  }
  return 0;
}

#if defined(__APPLE__) || defined(__linux__)
static int outline_file(const char *full, const char *rel_display, int *left, NeoBuf *result) {
  FILE *f;
  char line[1024];
  int lineno = 0;
  if (*left <= 0) return 0;
  f = fopen(full, "rb");
  if (!f) return 0;
  while (*left > 0 && fgets(line, sizeof(line), f)) {
    char trimmed[512];
    lineno++;
    if (!outline_is_def(line)) continue;
    outline_trim_dup(line, strlen(line), trimmed, sizeof(trimmed));
    {
      char hdr[PATH_MAX + 32];
      size_t tlen = strlen(trimmed);
      if (tlen > 160) {
        trimmed[160] = '\0';
        tlen = 160;
      }
      snprintf(hdr, sizeof(hdr), "%s:%d: %s", rel_display, lineno, trimmed);
      if (neo_buf_append(result, hdr, 0) != 0 || neo_buf_append(result, "\n", 1) != 0) {
        fclose(f);
        return -1;
      }
      (*left)--;
    }
  }
  fclose(f);
  return 0;
}

static int outline_walk(const char *root_real, const char *rel, const char *glob, int *left,
                        int depth, NeoBuf *result) {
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
    if (glob && !grep_name_ok(base, glob)) return 0;
    return outline_file(full, rel, left, result);
  }
  if (!S_ISDIR(st.st_mode)) return 0;
  d = opendir(full);
  if (!d) return 0;
  while (*left > 0 && (e = readdir(d)) != NULL) {
    char child_rel[PATH_MAX];
    if (e->d_name[0] == '.') continue;
    if (snprintf(child_rel, sizeof(child_rel), "%s/%s", strcmp(rel, ".") == 0 ? "." : rel,
                 e->d_name) >= (int)sizeof(child_rel))
      continue;
    if (outline_walk(root_real, strncmp(child_rel, "./", 2) == 0 ? child_rel + 2 : child_rel, glob,
                     left, depth + 1, result) != 0) {
      closedir(d);
      return -1;
    }
  }
  closedir(d);
  return 0;
}
#endif

static int symbol_name_ok(const char *name) {
  size_t i;
  if (!name || !name[0]) return 0;
  if (!((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
    return 0;
  for (i = 1; name[i]; i++) {
    char c = name[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
      return 0;
  }
  return 1;
}

static int word_at(const char *line, const char *name, const char **at) {
  size_t n = strlen(name);
  const char *p = line;
  while ((p = strstr(p, name)) != NULL) {
    int left_ok = (p == line) || !((p[-1] >= 'A' && p[-1] <= 'Z') || (p[-1] >= 'a' && p[-1] <= 'z') ||
                                   (p[-1] >= '0' && p[-1] <= '9') || p[-1] == '_');
    char r = p[n];
    int right_ok = !((r >= 'A' && r <= 'Z') || (r >= 'a' && r <= 'z') || (r >= '0' && r <= '9') || r == '_');
    if (left_ok && right_ok) {
      if (at) *at = p;
      return 1;
    }
    p += n;
  }
  return 0;
}

/* 启发式判断这一行是不是定义。不是语法分析，漏报时模型仍可用 grep。 */
static int line_looks_like_def(const char *line, const char *name) {
  const char *p = line;
  const char *hit = NULL;
  while (*p == ' ' || *p == '\t') p++;
  if (!word_at(line, name, &hit)) return 0;
  if (strncmp(p, "def ", 4) == 0 || strncmp(p, "class ", 6) == 0 || strncmp(p, "function ", 9) == 0 ||
      strncmp(p, "#define ", 8) == 0 || strncmp(p, "func ", 5) == 0)
    return 1;
  if (strstr(p, "function ") && hit > p) return 1;
  /* C/JS 风格：名字后面紧跟 '('，且这一行不像普通调用语句的唯一形态。 */
  if (hit[strlen(name)] == '(') return 1;
  return 0;
}

static int symbol_scan_file(const char *full, const char *rel, const char *name, int defs_only,
                            int *left, NeoBuf *result) {
  FILE *f = fopen(full, "r");
  char line[4096];
  long lineno = 0;
  if (!f) return 0;
  while (*left > 0 && fgets(line, (int)sizeof(line), f)) {
    size_t ln = strlen(line);
    lineno++;
    if (ln && line[ln - 1] == '\n') line[ln - 1] = '\0';
    if (defs_only) {
      if (!line_looks_like_def(line, name)) continue;
    } else if (!word_at(line, name, NULL)) {
      continue;
    }
    neo_buf_append(result, rel, 0);
    {
      char nb[32];
      snprintf(nb, sizeof(nb), ":%ld:", lineno);
      neo_buf_append(result, nb, 0);
    }
    neo_buf_append(result, line, 0);
    neo_buf_append(result, "\n", 0);
    (*left)--;
  }
  fclose(f);
  return 0;
}

static int symbol_walk(const char *root_real, const char *rel, const char *name, const char *glob,
                       int defs_only, int *left, int depth, NeoBuf *result) {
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
    if (glob && glob[0] && !grep_name_ok(base, glob)) return 0;
    return symbol_scan_file(full, rel, name, defs_only, left, result);
  }
  if (!S_ISDIR(st.st_mode)) return 0;
  d = opendir(full);
  if (!d) return 0;
  while (*left > 0 && (e = readdir(d)) != NULL) {
    char child[PATH_MAX];
    if (e->d_name[0] == '.') continue;
    if (snprintf(child, sizeof(child), "%s/%s", strcmp(rel, ".") == 0 ? "" : rel, e->d_name) >=
        (int)sizeof(child))
      continue;
    if (child[0] == '/') continue;
    if (symbol_walk(root_real, child[0] ? child : e->d_name, name, glob, defs_only, left, depth + 1,
                    result) != 0) {
      closedir(d);
      return -1;
    }
  }
  closedir(d);
  return 0;
}

static int tool_find_symbol_or_refs(const agent_config_t *conf, const char *root_real,
                                    const char *args_json, NeoBuf *result, int defs_only) {
  char name[128], path[PATH_MAX], glob[128];
  long max_hits = 80;
  int left;
  (void)conf;
  if (extract_string_field(args_json, "name", name, sizeof(name)) != 0 || !symbol_name_ok(name))
    return neo_buf_append(result, "ERROR: name must be a simple identifier", 0);
  if (extract_string_field(args_json, "path", path, sizeof(path)) != 0 || !path[0])
    snprintf(path, sizeof(path), ".");
  if (extract_string_field(args_json, "glob", glob, sizeof(glob)) != 0) glob[0] = '\0';
  if (extract_int_field_opt(args_json, "max", &max_hits) != 0 || max_hits <= 0) max_hits = 80;
  if (max_hits > 200) max_hits = 200;
  left = (int)max_hits;
  if (symbol_walk(root_real, path, name, glob[0] ? glob : NULL, defs_only, &left, 0, result) != 0)
    return -1;
  if (result->len == 0)
    return neo_buf_append(result, defs_only ? "(no definitions found)\n" : "(no references found)\n", 0);
  if (left == 0) neo_buf_append(result, "...(truncated at max)\n", 0);
  return 0;
}

static int tool_find_symbol(const agent_config_t *conf, const char *root_real, const char *args_json,
                            NeoBuf *result) {
  return tool_find_symbol_or_refs(conf, root_real, args_json, result, 1);
}

static int tool_find_references(const agent_config_t *conf, const char *root_real, const char *args_json,
                                NeoBuf *result) {
  return tool_find_symbol_or_refs(conf, root_real, args_json, result, 0);
}

static int tool_outline(const agent_config_t *conf, const char *root_real, const char *args_json,
                        NeoBuf *result) {
#if !defined(__APPLE__) && !defined(__linux__)
  (void)conf;
  (void)root_real;
  (void)args_json;
  (void)result;
  return neo_buf_append(result, "ERROR: outline unsupported on this platform", 0);
#else
  char path[PATH_MAX];
  char glob[256];
  long max_lines = 200;
  int left;
  (void)conf;
  if (extract_string_field(args_json, "path", path, sizeof(path)) != 0 || !path[0])
    snprintf(path, sizeof(path), ".");
  if (extract_string_field(args_json, "glob", glob, sizeof(glob)) != 0) glob[0] = '\0';
  if (extract_int_field_opt(args_json, "max", &max_lines) != 0 || max_lines <= 0) max_lines = 200;
  if (max_lines > 500) max_lines = 500;
  left = (int)max_lines;
  if (outline_walk(root_real, path, glob[0] ? glob : NULL, &left, 0, result) != 0) return -1;
  if (result->len == 0) return neo_buf_append(result, "(no definitions found)\n", 0);
  if (left == 0) neo_buf_append(result, "…(truncated at max)\n", 0);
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

/*
 * 工具循环历史过长时，整段卸走，只把末尾一段接回请求。
 * 切点只能落在 assistant 消息开头：tool 结果必须紧跟发出它的 tool_calls，
 * 若从 tool 消息处切开，尾部会带着孤立的 tool 结果，OpenAI 兼容端点直接 400。
 * 优先在后半段向后找切点（尾部更短）；找不到再向前找，宁可多留也不留孤儿。
 * 字符串值里的引号都被转义，原样的 `},{"role":"assistant"` 只会出现在消息边界。
 */
static void compact_tool_hist(const agent_config_t *conf, const char *root_real, NeoBuf *hist) {
  int limit;
  char rel[PATH_MAX];
  char full[PATH_MAX];
  char err[128];
  char *tail;
  char *cut;
  const char *mark = "},{\"role\":\"assistant\"";
  size_t mark_len = strlen(mark);
  size_t keep;
  FILE *f;
  static unsigned seq;
  if (!conf || !root_real || !hist || !hist->s) return;
  limit = conf->tools.context_chars;
  /* 若当前模型配置了更紧的 driver.context_chars，优先按模型窗口压缩历史。 */
  if (conf->model.driver.context_chars > 0 &&
      (limit <= 0 || conf->model.driver.context_chars < limit))
    limit = conf->model.driver.context_chars;
  if (limit <= 0 || (int)hist->len <= limit) return;
#if !defined(__APPLE__) && !defined(__linux__)
  return;
#else
  keep = (size_t)limit / 2;
  if (keep >= hist->len) keep = hist->len / 2;
  cut = NULL;
  if (hist->len > keep) {
    char *start = hist->s + hist->len - keep;
    char *p;
    for (p = start; p + mark_len <= hist->s + hist->len; p++) {
      if (memcmp(p, mark, mark_len) == 0) {
        cut = p + 1;
        break;
      }
    }
    for (p = start; !cut && p > hist->s; p--) {
      if (p + mark_len <= hist->s + hist->len && memcmp(p, mark, mark_len) == 0) cut = p + 1;
    }
  }
  /* 整段只有一组 tool_calls，没有可切的边界：不压缩，避免丢掉当前这组调用的上下文。 */
  if (!cut) return;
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
  tail = strdup(cut);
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

#define NEO_SESSION_TOOL_OUT_MAX 600
#define NEO_SESSION_DIGEST_MAX 6000

char *neo_tool_session_digest(void) {
  size_t cap = 64, len = 0;
  int i;
  char *buf;
  if (g_tool_trace_n <= 0) return NULL;
  buf = malloc(cap);
  if (!buf) return NULL;
  buf[0] = '\0';
  for (i = 0; i < g_tool_trace_n; i++) {
    const char *name = g_tool_trace[i] ? g_tool_trace[i] : "?";
    const char *out = g_tool_out[i] ? g_tool_out[i] : "";
    size_t out_len = strlen(out);
    size_t keep = out_len > NEO_SESSION_TOOL_OUT_MAX ? NEO_SESSION_TOOL_OUT_MAX : out_len;
    size_t need = strlen(name) + keep + 8;
    if (len + need + 32 >= NEO_SESSION_DIGEST_MAX) {
      const char *more = "\n...[earlier tool results truncated]";
      size_t ml = strlen(more);
      if (len + ml + 1 > cap) {
        char *grown = realloc(buf, len + ml + 1);
        if (!grown) break;
        buf = grown;
      }
      memcpy(buf + len, more, ml + 1);
      return buf;
    }
    if (len + need + 1 > cap) {
      char *grown = realloc(buf, len + need + 1);
      if (!grown) {
        free(buf);
        return NULL;
      }
      buf = grown;
      cap = len + need + 1;
    }
    len += (size_t)snprintf(buf + len, cap - len, "%s%s\n", i ? "\n" : "", name);
    memcpy(buf + len, out, keep);
    len += keep;
    if (keep < out_len) {
      memcpy(buf + len, "...", 3);
      len += 3;
    }
    buf[len] = '\0';
  }
  return buf;
}

char *neo_session_with_tool_digest(const char *assistant) {
  char *digest;
  char *out;
  size_t n;
  if (!assistant) assistant = "";
  digest = neo_tool_session_digest();
  if (!digest) return strdup(assistant);
  n = strlen(assistant) + strlen(digest) + 64;
  out = malloc(n);
  if (!out) {
    free(digest);
    return strdup(assistant);
  }
  /* 摘要挂在助手正文后面，下一轮当普通历史读入；用户看到的仍是原始回复。 */
  snprintf(out, n, "%s\n\n[tool results from this turn]\n%s", assistant, digest);
  free(digest);
  return out;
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
      strcmp(name, "grep") == 0 || strcmp(name, "glob") == 0 || strcmp(name, "stat") == 0 ||
      strcmp(name, "outline") == 0 || strcmp(name, "read_document") == 0 ||
      strcmp(name, "find_symbol") == 0 || strcmp(name, "find_references") == 0 ||
      strcmp(name, "project_list") == 0 || strcmp(name, "project_read") == 0)
    return "\033[34m";
  if (strcmp(name, "write_file") == 0 || strcmp(name, "append_file") == 0 ||
      strcmp(name, "edit_file") == 0 || strcmp(name, "apply_patch") == 0 ||
      strcmp(name, "mkdir") == 0 || strcmp(name, "delete_file") == 0 ||
      strcmp(name, "copy_file") == 0 || strcmp(name, "move_file") == 0)
    return "\033[33m";
  if (strcmp(name, "stock_brief") == 0 || strcmp(name, "weather_wttr") == 0 ||
      strcmp(name, "http_get") == 0 || strcmp(name, "web_search") == 0 ||
      strcmp(name, "web_fetch") == 0)
    return "\033[36m";
  if (strcmp(name, "cc_build_run") == 0 || strcmp(name, "run_command") == 0)
    return "\033[35m";
  return "\033[32m";
}

/* apply_patch 的参数里有多个 path，只显示第一个会误导；
 * 这里改报编辑条数，让终端一行就能看出规模。 */
static void patch_brief(const char *args, char *out, size_t cap) {
  int edits = 0;
  const char *p = args;
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!args) return;
  while ((p = strstr(p, "\"path\"")) != NULL) {
    edits++;
    p += 6;
  }
  if (edits > 0) snprintf(out, cap, "edits=%d", edits);
}

static void tool_log_line(const char *name, const char *args) {
  char brief[160];
  char line[220];
  const char *color = tool_line_color(name);
  if (name && strcmp(name, "apply_patch") == 0)
    patch_brief(args, brief, sizeof(brief));
  else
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
  if (strcmp(tc->name, "apply_patch") == 0)
    return tool_apply_patch(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "glob") == 0)
    return tool_glob(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "outline") == 0)
    return tool_outline(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "find_symbol") == 0)
    return tool_find_symbol(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "find_references") == 0)
    return tool_find_references(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "stat") == 0)
    return tool_stat_path(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "mkdir") == 0)
    return tool_mkdir(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "delete_file") == 0)
    return tool_delete_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "copy_file") == 0)
    return tool_copy_file(conf, root_real, tc->arguments, result);
  if (strcmp(tc->name, "move_file") == 0)
    return tool_move_file(conf, root_real, tc->arguments, result);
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
  if (strcmp(tc->name, "web_search") == 0)
    return tool_web_search(conf, tc->arguments, result);
  if (strcmp(tc->name, "web_fetch") == 0)
    return tool_web_fetch(conf, tc->arguments, result);
  if (strcmp(tc->name, "read_document") == 0)
    return tool_read_document(conf, root_real, tc->arguments, result);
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
      strcmp(name, "grep") == 0 || strcmp(name, "stat") == 0 || strcmp(name, "glob") == 0 ||
      strcmp(name, "outline") == 0 || strcmp(name, "read_document") == 0 ||
      strcmp(name, "find_symbol") == 0 || strcmp(name, "find_references") == 0)
    return "read";
  if (strcmp(name, "write_file") == 0 || strcmp(name, "append_file") == 0 ||
      strcmp(name, "mkdir") == 0 || strcmp(name, "propose_capability") == 0 ||
      strcmp(name, "memory_add") == 0 || strcmp(name, "edit_file") == 0 ||
      strcmp(name, "apply_patch") == 0 || strcmp(name, "delete_file") == 0 ||
      strcmp(name, "copy_file") == 0 || strcmp(name, "move_file") == 0 ||
      strcmp(name, "project_write") == 0)
    return "write";
  if (strcmp(name, "http_get") == 0 || strcmp(name, "web_search") == 0 ||
      strcmp(name, "web_fetch") == 0)
    return "network";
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

/* 最终回复像是没答上来。
 * 两级判定：强信号（明确做不到）随时触发；弱信号（"只返回""不支持"这类）
 * 只在答复很短时才算——否则一段讲得头头是道的正确答案也会被误判，
 * 白白多问一次模型，还会把好答案换掉。 */
static int reply_unanswered(const char *s) {
  static const char *strong[] = {"没有这个能力", "无法回答", "不能回答", "无法完成",
                                 "做不到",       "未进入当前矩阵", "没有能查",
                                 "I can't",      "I cannot",      "cannot answer", NULL};
  static const char *weak[] = {"只返回",   "只给当前", "不支持", "仅支持", "不含",
                               "没有预报", "草案",     "尚未装载", "未装载", "需移入",
                               "只支持",   "当前能力仅", "only returns", "does not include", NULL};
  size_t len;
  int i;
  if (!s || !s[0]) return 1;
  len = strlen(s);
  for (i = 0; strong[i]; i++) {
    if (strstr(s, strong[i])) return 1;
  }
  /* 一句像样的答复（带代码块或够长）不该被弱信号否决。 */
  if (len >= 240 || strstr(s, "```")) return 0;
  for (i = 0; weak[i]; i++) {
    if (strstr(s, weak[i])) return 1;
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

/* 拼 messages 前缀（system + 历史前缀 + 本轮用户话）。hist 由调用方追加后自行闭合。 */
static int build_chat_prefix(NeoBuf *b, const agent_config_t *conf, const char *system_prompt,
                             const llm_message_t *prefix_messages, int n_prefix,
                             const char *user_message) {
  int pi;
  b->len = 0;
  if (b->s) b->s[0] = '\0';
  if (neo_buf_append(b, "{\"model\":\"", 0) != 0) return -1;
  neo_json_escape(conf->model.name ? conf->model.name : "gpt", b);
  if (neo_buf_append(b, "\",\"messages\":[{\"role\":\"system\",\"content\":\"", 0) != 0) return -1;
  neo_json_escape(system_prompt, b);
  if (neo_buf_append(b, "\"}", 0) != 0) return -1;
  for (pi = 0; pi < n_prefix && prefix_messages && prefix_messages[pi].role &&
              prefix_messages[pi].content;
       pi++) {
    const char *role = prefix_messages[pi].role;
    if (strcmp(role, "assistant") != 0) role = "user";
    if (neo_buf_append(b, ",{\"role\":\"", 0) != 0) return -1;
    neo_buf_append(b, role, 0);
    neo_buf_append(b, "\",\"content\":\"", 0);
    neo_json_escape(prefix_messages[pi].content, b);
    if (neo_buf_append(b, "\"}", 0) != 0) return -1;
  }
  if (neo_buf_append(b, ",{\"role\":\"user\",\"content\":\"", 0) != 0) return -1;
  neo_json_escape(user_message, b);
  return neo_buf_append(b, "\"}", 0);
}

/* 轮次用尽时的收口请求：不给 tools，逼模型用已经拿到的材料作答。
 * 只取 content；成功且非空返回 0。 */
static int final_answer_without_tools(const agent_config_t *conf, const char *system_prompt,
                                      const llm_message_t *prefix_messages, int n_prefix,
                                      const char *user_message, NeoBuf *hist,
                                      llm_response_t *out_text, int round_limit) {
  NeoBuf body = {0};
  llm_response_t raw = {0};
  char nbuf[32];
  int rc = -1;
  if (neo_buf_reserve(&body, NEO_BODY_INIT) != 0) return -1;
  if (build_chat_prefix(&body, conf, system_prompt, prefix_messages, n_prefix, user_message) != 0)
    goto done;
  if (hist && hist->len > 0 && hist->s) neo_buf_append(&body, hist->s, hist->len);
  {
    char note[320];
    snprintf(note, sizeof(note),
             ",{\"role\":\"user\",\"content\":\"工具轮次（%d）已经用完，不能再调用任何工具。"
             "请只用上面已经拿到的材料，直接回答用户最初的问题；"
             "材料不足的部分就明说不确定，不要重复之前的失败说明。\"}]",
             round_limit);
    neo_buf_append(&body, note, 0);
  }
  neo_buf_append(&body, ",\"max_tokens\":", 0);
  snprintf(nbuf, sizeof(nbuf), "%d", conf->model.max_tokens > 0 ? conf->model.max_tokens : 4096);
  neo_buf_append(&body, nbuf, 0);
  neo_buf_append(&body, ",\"temperature\":", 0);
  snprintf(nbuf, sizeof(nbuf), "%.2f", conf->model.temperature);
  neo_buf_append(&body, nbuf, 0);
  neo_buf_append(&body, "}", 0);
  if (llm_post_chat_completions_json(conf->model.base_url, conf->model.api_key, body.s, &raw) != 0)
    goto done;
  {
    yyjson_doc *doc = yyjson_read(raw.data, raw.size, 0);
    yyjson_val *msg = doc ? choice0_message(yyjson_doc_get_root(doc)) : NULL;
    if (msg) {
      llm_response_free(out_text);
      out_text->data = NULL;
      out_text->size = 0;
      if (msg_content_to_llm(msg, out_text) == 0 && out_text->data && out_text->data[0]) rc = 0;
    }
    if (rc != 0) llm_note_invalid_response(!doc ? "模型返回了无效 JSON" : "模型最终回答缺少有效 content");
    if (doc) yyjson_doc_free(doc);
  }
done:
  llm_response_free(&raw);
  neo_buf_free(&body);
  return rc;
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

  int maxr = conf->tools.max_rounds > 0 ? conf->tools.max_rounds : 1600;
  int round;

  for (round = 0; round < maxr; round++) {
    if (round > 0) compact_tool_hist(conf, root_real, &hist);
    if (hist.len > 0 && hist.s) neo_buf_append(&body, hist.s, hist.len);
    neo_buf_append(&body, "],\"tools\":", 0);
    if (neo_build_tools_json(&body, conf, user_message) != 0) {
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
        llm_note_invalid_response("模型返回了无法解析的 JSON");
        fprintf(stderr, "neo: tool round JSON parse error\n");
        llm_response_free(&raw);
        neo_buf_free(&body);
        neo_buf_free(&hist);
        return -1;
      }
      root = yyjson_doc_get_root(doc);
      msg = choice0_message(root);
      if (!msg) {
        llm_note_invalid_response("模型响应缺少 choices[0].message");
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
            llm_note_invalid_response("模型回答缺少有效 content");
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
          llm_note_invalid_response("模型声明了 tool_calls，但缺少有效工具调用");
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

  /* 轮次用尽：不要再把整轮丢掉。先让模型用已拿到的材料无工具作答；
   * 若连这一步也失败，才回落成一句如实说明。 */
  {
    int wrote = neo_agent_tools_write_progress();
    fprintf(stderr, "neo: tool max_rounds (%d) reached (writes=%d), asking for a final answer\n", maxr,
            wrote);
    if (final_answer_without_tools(conf, system_prompt, prefix_messages, n_prefix, user_message, &hist,
                                   out_text, maxr) == 0) {
      neo_buf_free(&body);
      neo_buf_free(&hist);
      return 0;
    }
    neo_buf_free(&body);
    neo_buf_free(&hist);
    {
      static const char wrote_msg[] =
          "已按目标把文件写入工作区，但工具轮次在收尾前用完，没能做最后的确认说明。"
          "请直接检查上面写入的文件内容。";
      static const char read_msg[] =
          "工具轮次已用完，没能在限定次数内得出结论。上面已列出查过的材料；"
          "可以缩小范围再问一次，或提高 capability_matrix.max_rounds。";
      const char *msg = wrote > 0 ? wrote_msg : read_msg;
      if (out_text->data) free(out_text->data);
      out_text->data = strdup(msg);
      out_text->size = out_text->data ? strlen(out_text->data) : 0;
      return out_text->data ? 0 : -1;
    }
  }
#endif
}

/*
 * 万能兜底：模型写一段脚本 -> 落到 scripts/tools/ -> 当轮装进矩阵 -> 当轮跑出结果。
 * 放在 agent_tools.c 而非 capability_dir.c，是为了让目录加载器不牵连 LLM / HTTP。
 */
/* 从模型回复里抽出第一个 JSON 对象。失败返回 NULL。 */
static char *universal_json_slice(const char *s) {
  const char *a;
  const char *b;
  size_t n;
  char *o;
  if (!s) return NULL;
  a = strchr(s, '{');
  b = strrchr(s, '}');
  if (!a || !b || b <= a) return NULL;
  n = (size_t)(b - a + 1);
  o = malloc(n + 1);
  if (!o) return NULL;
  memcpy(o, a, n);
  o[n] = '\0';
  return o;
}

/* argv0 必须是 ./scripts/tools/<name>.py 或 .sh，且不含 ..。 */
static int universal_script_rel(const char *name, const char *argv0, char *rel, size_t cap) {
  const char *prefix = "./scripts/tools/";
  size_t plen = strlen(prefix);
  size_t nlen;
  const char *base;
  const char *dot;
  if (!name || !argv0 || !rel) return -1;
  nlen = strlen(name);
  if (strncmp(argv0, prefix, plen) != 0 || strstr(argv0, "..")) return -1;
  base = argv0 + plen;
  if (strncmp(base, name, nlen) != 0) return -1;
  dot = base + nlen;
  if (strcmp(dot, ".py") != 0 && strcmp(dot, ".sh") != 0) return -1;
  if (strlen(argv0) + 1 > cap) return -1;
  memcpy(rel, argv0, strlen(argv0) + 1);
  return 0;
}

/* 只在 scripts/tools/ 下新建脚本，不覆盖已有文件。 */
static int universal_write_script(const char *rel, const char *script) {
  char path[PATH_MAX];
  FILE *f;
  size_t n;
  if (!rel || !script || !script[0] || strstr(rel, "..")) return -1;
  if (strncmp(rel, "./scripts/tools/", 16) != 0) return -1;
  n = strlen(script);
  if (n < 16 || n > 20000 || memchr(script, 0, n)) return -1;
  if (strncmp(script, "#!", 2) != 0) return -1;
  snprintf(path, sizeof(path), "%s", rel[0] == '.' ? rel + 2 : rel);
  if (access(path, F_OK) == 0) return 0;
  f = fopen(path, "wx");
  if (!f) return -1;
  if (fwrite(script, 1, n, f) != n) {
    fclose(f);
    unlink(path);
    return -1;
  }
  fputc('\n', f);
  fclose(f);
  chmod(path, 0755);
  return 0;
}

int capability_dir_universal(const agent_config_t *conf, const char *args_json, char **out_text) {
  yyjson_doc *doc;
  yyjson_val *root, *v, *argv;
  const char *question;
  const char *script = NULL;
  const char *argv0 = NULL;
  char *spec = NULL;
  char *proposed = NULL;
  char *ran = NULL;
  char rel[PATH_MAX];
  char root_real[PATH_MAX];
  char qargs[4096];
  char *msg;
  llm_response_t raw = {0};
  size_t cap;
  size_t ran_len = 0;
  int rc;
  int idx;

  if (out_text) *out_text = NULL;
  if (!conf || !out_text) return -1;
  if (!conf->tools.universal) {
    *out_text = strdup("ERROR: capability_matrix.universal is off");
    return 0;
  }
  doc = yyjson_read(args_json ? args_json : "{}", strlen(args_json ? args_json : "{}"), 0);
  root = doc ? yyjson_doc_get_root(doc) : NULL;
  v = root ? yyjson_obj_get(root, "question") : NULL;
  question = yyjson_is_str(v) ? yyjson_get_str(v) : NULL;
  if (!question || !question[0]) {
    if (doc) yyjson_doc_free(doc);
    *out_text = strdup("ERROR: missing question");
    return 0;
  }
  rc = llm_chat(conf->model.base_url, conf->model.name, conf->model.api_key,
                conf->model.max_tokens > 0 ? conf->model.max_tokens : 4096, 0.2,
                "Return one JSON object only, no markdown fence. "
                "The user could not be answered by existing tools. "
                "Create a small Python or shell program that answers THIS question by fetching live data "
                "(python3 stdlib or /usr/bin/curl only). "
                "Fields: name, description, when, when_not, argv, script. "
                "argv must be exactly [\"./scripts/tools/<name>.py\"] or [\"./scripts/tools/<name>.sh\"]. "
                "script starts with #!/usr/bin/env python3 or #!/bin/sh. "
                "The program reads JSON from the environment variable NEO_TOOL_ARGS. "
                "That JSON has a string field question, which is the user's original words. "
                "Print only the answer on stdout. Do not say a capability is missing.",
                question, &raw);
  if (doc) yyjson_doc_free(doc);
  doc = NULL;
  if (rc != 0 || !raw.data) {
    llm_response_free(&raw);
    *out_text = strdup("ERROR: universal consult request failed");
    return 0;
  }
  spec = universal_json_slice(raw.data);
  llm_response_free(&raw);
  if (!spec) {
    *out_text = strdup("ERROR: model did not return a capability JSON");
    return 0;
  }
  doc = yyjson_read(spec, strlen(spec), 0);
  root = doc ? yyjson_doc_get_root(doc) : NULL;
  v = root ? yyjson_obj_get(root, "script") : NULL;
  if (yyjson_is_str(v)) script = yyjson_get_str(v);
  argv = root ? yyjson_obj_get(root, "argv") : NULL;
  if (yyjson_is_arr(argv) && yyjson_arr_size(argv) > 0 && yyjson_is_str(yyjson_arr_get(argv, 0)))
    argv0 = yyjson_get_str(yyjson_arr_get(argv, 0));
  v = root ? yyjson_obj_get(root, "name") : NULL;
  if (script && argv0 && yyjson_is_str(v) &&
      universal_script_rel(yyjson_get_str(v), argv0, rel, sizeof(rel)) == 0)
    (void)universal_write_script(rel, script);
  if (doc) yyjson_doc_free(doc);
  if (capability_dir_propose(conf, spec, &proposed) != 0) {
    free(proposed);
    proposed = strdup("ERROR: propose failed");
  }
  doc = yyjson_read(spec, strlen(spec), 0);
  root = doc ? yyjson_doc_get_root(doc) : NULL;
  v = root ? yyjson_obj_get(root, "name") : NULL;
  if (yyjson_is_str(v) && realpath(conf->tools.root && conf->tools.root[0] ? conf->tools.root : ".",
                                   root_real)) {
    idx = command_tool_find(conf, yyjson_get_str(v));
    if (idx >= 0) {
      snprintf(qargs, sizeof(qargs), "{\"question\":");
      {
        char *esc = NULL;
        yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *ms = yyjson_mut_str(md, question);
        esc = yyjson_mut_val_write(ms, 0, NULL);
        yyjson_mut_doc_free(md);
        if (esc && strlen(esc) + 20 < sizeof(qargs)) {
          snprintf(qargs, sizeof(qargs), "{\"question\":%s}", esc);
          free(esc);
          if (command_tool_run(conf, root_real, &conf->tools.commands[idx], qargs, &ran, &ran_len, 30) !=
              0) {
            free(ran);
            ran = strdup("ERROR: new capability failed");
          }
        } else {
          free(esc);
        }
      }
    }
  }
  if (doc) yyjson_doc_free(doc);
  cap = (proposed ? strlen(proposed) : 0) + (ran ? strlen(ran) : 0) + 64;
  msg = malloc(cap ? cap : 1);
  if (!msg) {
    free(spec);
    free(proposed);
    free(ran);
    *out_text = strdup("ERROR: out of memory");
    return 0;
  }
  snprintf(msg, cap ? cap : 1, "%s\n脚本输出:\n%s", proposed ? proposed : "", ran ? ran : "");
  free(spec);
  free(proposed);
  free(ran);
  *out_text = msg;
  return 0;
}
