/*
 * neo_http：基于系统 libcurl 的轻量 HTTPS 门面。
 * llm / agent_tools / http_get 只通过 neo_http.h 调用，不直接暴露底层网络库细节。
 * 相比 BearHttpsClient：原生走系统 DNS、现代 TLS 1.3、代理环境变量及可靠的连接/总超时控制。
 */
#include "neo_http.h"
#include <curl/curl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void neo_http_response_free(neo_http_response_t *r) {
  if (!r) return;
  free(r->body);
  r->body = NULL;
  r->body_len = 0;
  r->status = 0;
  free(r->location);
  r->location = NULL;
  r->error[0] = '\0';
  r->request_id[0] = '\0';
  r->retry_after_sec = 0;
}

static void neo_http_response_clear(neo_http_response_t *out) {
  if (!out) return;
  out->body = NULL;
  out->body_len = 0;
  out->status = 0;
  out->location = NULL;
  out->error[0] = '\0';
  out->request_id[0] = '\0';
  out->retry_after_sec = 0;
}

static void neo_http_set_error(neo_http_response_t *out, const char *fmt, ...) {
  va_list ap;
  if (!out || !fmt) return;
  va_start(ap, fmt);
  vsnprintf(out->error, sizeof(out->error), fmt, ap);
  va_end(ap);
}

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  size_t max_body; /* 0 = 不限制 */
} neo_curl_buf_t;

static size_t neo_curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
  neo_curl_buf_t *b = (neo_curl_buf_t *)userdata;
  size_t chunk = size * nmemb;
  size_t take = chunk;
  if (!b || chunk == 0) return chunk;
  if (b->max_body > 0) {
    if (b->len >= b->max_body) return chunk; /* 超出截断上限后继续丢弃，不中断传输 */
    if (take > b->max_body - b->len) take = b->max_body - b->len;
  }
  if (b->len + take + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + take + 1) ncap *= 2;
    char *nb = realloc(b->buf, ncap);
    if (!nb) return 0; /* OOM 终止传输 */
    b->buf = nb;
    b->cap = ncap;
  }
  memcpy(b->buf + b->len, ptr, take);
  b->len += take;
  b->buf[b->len] = '\0';
  return chunk;
}

/* 解析响应头：提取 x-request-id / x-ds-trace-id / Retry-After / Location。 */
static size_t neo_curl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
  neo_http_response_t *out = (neo_http_response_t *)userdata;
  size_t total = size * nitems;
  const char *colon;
  size_t klen, vlen;
  const char *val;

  if (!out || !buffer || total == 0) return total;
  colon = memchr(buffer, ':', total);
  if (!colon) return total;
  klen = (size_t)(colon - buffer);
  val = colon + 1;
  vlen = total - klen - 1;
  while (vlen > 0 && (*val == ' ' || *val == '\t')) {
    val++;
    vlen--;
  }
  while (vlen > 0 && (val[vlen - 1] == '\r' || val[vlen - 1] == '\n' ||
                      val[vlen - 1] == ' ' || val[vlen - 1] == '\t'))
    vlen--;

  if ((klen == 12 && strncasecmp(buffer, "x-request-id", 12) == 0) ||
      (klen == 13 && strncasecmp(buffer, "x-ds-trace-id", 13) == 0)) {
    if (!out->request_id[0] && vlen > 0) {
      size_t copy = vlen < sizeof(out->request_id) - 1 ? vlen : sizeof(out->request_id) - 1;
      memcpy(out->request_id, val, copy);
      out->request_id[copy] = '\0';
    }
  } else if (klen == 11 && strncasecmp(buffer, "Retry-After", 11) == 0) {
    char num[32];
    char *end = NULL;
    long sec;
    size_t copy = vlen < sizeof(num) - 1 ? vlen : sizeof(num) - 1;
    memcpy(num, val, copy);
    num[copy] = '\0';
    sec = strtol(num, &end, 10);
    if (end && end != num && sec > 0) out->retry_after_sec = sec;
  } else if (klen == 8 && strncasecmp(buffer, "Location", 8) == 0) {
    if (vlen > 0) {
      char *loc = malloc(vlen + 1);
      if (loc) {
        memcpy(loc, val, vlen);
        loc[vlen] = '\0';
        free(out->location);
        out->location = loc;
      }
    }
  }
  return total;
}

static void neo_curl_ensure_init(void) {
  static int inited = 0;
  if (!inited) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    inited = 1;
  }
}

static int neo_curl_perform(const char *url, int is_post, const char *bearer_or_null,
                            const char *json_body, size_t max_body, int timeout_sec,
                            neo_http_response_t *out) {
  CURL *curl;
  CURLcode res;
  struct curl_slist *hdrs = NULL;
  neo_curl_buf_t b;
  long connect_to;
  char errbuf[CURL_ERROR_SIZE];

  if (!url || !out) return -1;
  neo_http_response_clear(out);
  neo_curl_ensure_init();

  if (timeout_sec < 1) timeout_sec = 30;
  if (timeout_sec > 600) timeout_sec = 600;
  connect_to = timeout_sec < 10 ? (long)timeout_sec : 10L;

  curl = curl_easy_init();
  if (!curl) {
    neo_http_set_error(out, "curl_easy_init failed");
    return -1;
  }

  memset(&b, 0, sizeof(b));
  b.max_body = max_body;
  errbuf[0] = '\0';

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_to);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)timeout_sec);
  /* 禁止自动跟随重定向：3xx 交给上层白名单逐跳校验。 */
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "neo-tools/1");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, neo_curl_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &b);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, neo_curl_header_cb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, out);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

  if (is_post) {
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    if (bearer_or_null && bearer_or_null[0]) {
      char auth[1100];
      snprintf(auth, sizeof(auth), "Authorization: Bearer %s", bearer_or_null);
      hdrs = curl_slist_append(hdrs, auth);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body ? json_body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)(json_body ? strlen(json_body) : 0));
  }

  res = curl_easy_perform(curl);
  if (res != CURLE_OK) {
    const char *msg = errbuf[0] ? errbuf : curl_easy_strerror(res);
    neo_http_set_error(out, "%s", msg ? msg : "curl request failed");
    fprintf(stderr, "neo http: %s\n", out->error);
    free(b.buf);
    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return -1;
  }

  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out->status);
  if (!b.buf) {
    b.buf = calloc(1, 1);
    b.len = 0;
  }
  out->body = b.buf;
  out->body_len = b.len;

  if (hdrs) curl_slist_free_all(hdrs);
  curl_easy_cleanup(curl);
  return 0;
}

int neo_http_get(const char *url, size_t max_body, int timeout_sec, neo_http_response_t *out) {
  return neo_curl_perform(url, 0, NULL, NULL, max_body, timeout_sec, out);
}

int neo_http_post_json(const char *url, const char *bearer_or_null, const char *json_body,
                       int timeout_sec, neo_http_response_t *out) {
  if (!json_body) return -1;
  return neo_curl_perform(url, 1, bearer_or_null, json_body, 0, timeout_sec, out);
}
