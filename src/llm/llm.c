#include "llm.h"
#include "neo_events.h"
#include "neo_http.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Copy in → heap string with only valid UTF-8; drop ASCII controls except \n\t;
 * replace broken sequences with '?'. Caller frees.
 */
static char *utf8_sanitize_dup(const char *in) {
  size_t n, i, j;
  char *out;
  if (!in) in = "";
  n = strlen(in);
  out = malloc(n + 1);
  if (!out) return NULL;
  j = 0;
  for (i = 0; i < n;) {
    unsigned char c = (unsigned char)in[i];
    if (c == '\n' || c == '\t') {
      out[j++] = (char)c;
      i++;
    } else if (c < 0x20 || c == 0x7F) {
      i++;
    } else if (c < 0x80) {
      out[j++] = (char)c;
      i++;
    } else {
      size_t need = 0;
      size_t k;
      int ok = 1;
      if ((c & 0xE0) == 0xC0) need = 2;
      else if ((c & 0xF0) == 0xE0) need = 3;
      else if ((c & 0xF8) == 0xF0) need = 4;
      else {
        out[j++] = '?';
        i++;
        continue;
      }
      if (i + need > n) {
        out[j++] = '?';
        break;
      }
      for (k = 1; k < need; k++) {
        if (((unsigned char)in[i + k] & 0xC0) != 0x80) {
          ok = 0;
          break;
        }
      }
      if (!ok) {
        out[j++] = '?';
        i++;
        continue;
      }
      for (k = 0; k < need; k++) out[j++] = in[i + k];
      i += need;
    }
  }
  out[j] = '\0';
  return out;
}

static yyjson_mut_val *mut_msg(yyjson_mut_doc *doc, const char *role, const char *content) {
  yyjson_mut_val *o;
  char *clean;
  if (!doc || !role) return NULL;
  clean = utf8_sanitize_dup(content ? content : "");
  if (!clean) return NULL;
  o = yyjson_mut_obj(doc);
  if (!o || !yyjson_mut_obj_add_strcpy(doc, o, "role", role) ||
      !yyjson_mut_obj_add_strcpy(doc, o, "content", clean)) {
    free(clean);
    return NULL;
  }
  free(clean);
  return o;
}

/* Build chat/completions body; caller frees *out_json via free(). */
static char *build_chat_body(const char *model, int max_tokens, double temperature,
                             const char *system_prompt, const llm_message_t *messages,
                             int n_messages) {
  yyjson_mut_doc *doc;
  yyjson_mut_val *root, *msgs, *m;
  char *json;
  int i;

  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  root = yyjson_mut_obj(doc);
  if (!root) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  yyjson_mut_doc_set_root(doc, root);
  if (!yyjson_mut_obj_add_strcpy(doc, root, "model", model && model[0] ? model : "deepseek-chat")) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  msgs = yyjson_mut_arr(doc);
  if (!msgs || !yyjson_mut_obj_add_val(doc, root, "messages", msgs)) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  m = mut_msg(doc, "system", system_prompt);
  if (!m || !yyjson_mut_arr_add_val(msgs, m)) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  for (i = 0; i < n_messages; i++) {
    const char *role;
    if (!messages[i].role || !messages[i].content) continue;
    role = (strcmp(messages[i].role, "assistant") == 0) ? "assistant" : "user";
    m = mut_msg(doc, role, messages[i].content);
    if (!m || !yyjson_mut_arr_add_val(msgs, m)) {
      yyjson_mut_doc_free(doc);
      return NULL;
    }
  }
  if (!yyjson_mut_obj_add_int(doc, root, "max_tokens", max_tokens) ||
      !yyjson_mut_obj_add_real(doc, root, "temperature", temperature)) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  json = yyjson_mut_write(doc, 0, NULL);
  yyjson_mut_doc_free(doc);
  return json;
}

void llm_response_free(llm_response_t *r) {
  if (!r) return;
  free(r->data);
  r->data = NULL;
  r->size = 0;
}

int llm_extract_content_json(const char *json, llm_response_t *out) {
  yyjson_doc *doc;
  yyjson_val *root, *choices, *first, *message, *content;
  const char *s;
  size_t len;

  if (out) {
    out->data = NULL;
    out->size = 0;
  }
  if (!json || !out) return -1;
  doc = yyjson_read(json, strlen(json), 0);
  if (!doc) return -1;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return -1;
  }
  choices = yyjson_obj_get(root, "choices");
  if (!yyjson_is_arr(choices) || yyjson_arr_size(choices) < 1) {
    yyjson_doc_free(doc);
    return -1;
  }
  first = yyjson_arr_get(choices, 0);
  message = yyjson_obj_get(first, "message");
  if (!yyjson_is_obj(message)) {
    yyjson_doc_free(doc);
    return -1;
  }
  content = yyjson_obj_get(message, "content");
  if (yyjson_is_null(content) || !content) {
    out->data = malloc(1);
    if (!out->data) {
      yyjson_doc_free(doc);
      return -1;
    }
    out->data[0] = '\0';
    out->size = 0;
    yyjson_doc_free(doc);
    return 0;
  }
  if (!yyjson_is_str(content)) {
    yyjson_doc_free(doc);
    return -1;
  }
  s = yyjson_get_str(content);
  len = yyjson_get_len(content);
  out->data = malloc(len + 1);
  if (!out->data) {
    yyjson_doc_free(doc);
    return -1;
  }
  memcpy(out->data, s ? s : "", len);
  out->data[len] = '\0';
  out->size = len;
  yyjson_doc_free(doc);
  return 0;
}

static llm_error_t g_llm_error;

const llm_error_t *llm_last_error(void) { return &g_llm_error; }

void llm_error_clear(void) {
  memset(&g_llm_error, 0, sizeof(g_llm_error));
}

static void copy_clean(char *dst, size_t cap, const char *src) {
  size_t i = 0;
  int space = 0;
  if (!dst || cap == 0) return;
  if (!src) src = "";
  while (*src && i + 1 < cap) {
    unsigned char c = (unsigned char)*src++;
    if (c == '\r' || c == '\n' || c == '\t') {
      space = 1;
      continue;
    }
    if (c < 0x20 || c == 0x7f) continue;
    if (space && i > 0 && i + 1 < cap) dst[i++] = ' ';
    space = 0;
    dst[i++] = (char)c;
  }
  while (i > 0 && dst[i - 1] == ' ') i--;
  dst[i] = '\0';
}

static int contains_ci(const char *hay, const char *needle) {
  size_t n;
  if (!hay || !needle || !needle[0]) return 0;
  n = strlen(needle);
  for (; *hay; hay++) {
    size_t i;
    for (i = 0; i < n; i++) {
      unsigned char a = (unsigned char)hay[i];
      unsigned char b = (unsigned char)needle[i];
      if (!a) return 0;
      if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
      if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
      if (a != b) break;
    }
    if (i == n) return 1;
  }
  return 0;
}

static void set_llm_error(const char *code, long http_status, int retryable, int attempts,
                          const char *provider_code, const char *request_id,
                          const char *message, const char *hint) {
  llm_error_clear();
  copy_clean(g_llm_error.code, sizeof(g_llm_error.code), code);
  copy_clean(g_llm_error.message, sizeof(g_llm_error.message), message);
  copy_clean(g_llm_error.hint, sizeof(g_llm_error.hint), hint);
  copy_clean(g_llm_error.provider_code, sizeof(g_llm_error.provider_code), provider_code);
  copy_clean(g_llm_error.request_id, sizeof(g_llm_error.request_id), request_id);
  g_llm_error.http_status = http_status;
  g_llm_error.retryable = retryable;
  g_llm_error.attempts = attempts;
}

void llm_note_invalid_response(const char *message) {
  set_llm_error("llm_response_invalid", 200, 0, g_llm_error.attempts,
                g_llm_error.provider_code, g_llm_error.request_id,
                message && message[0] ? message : "模型返回了无法解析的响应",
                "检查模型是否兼容 OpenAI chat/completions；可切换模型后重试。");
}

static void extract_provider_error(const char *body, size_t size, char *message,
                                   size_t message_sz, char *provider_code,
                                   size_t code_sz, char *request_id, size_t rid_sz) {
  yyjson_doc *doc;
  yyjson_val *root, *err, *v;
  size_t len = size;
  if (message && message_sz) message[0] = '\0';
  if (provider_code && code_sz) provider_code[0] = '\0';
  if (!body || !len) return;
  if (len > 1048576) len = 1048576;
  doc = yyjson_read(body, len, 0);
  if (!doc) return;
  root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return;
  }
  err = yyjson_obj_get(root, "error");
  if (yyjson_is_obj(err)) {
    v = yyjson_obj_get(err, "message");
    if (yyjson_is_str(v)) copy_clean(message, message_sz, yyjson_get_str(v));
    v = yyjson_obj_get(err, "code");
    if (!yyjson_is_str(v)) v = yyjson_obj_get(err, "type");
    if (yyjson_is_str(v)) copy_clean(provider_code, code_sz, yyjson_get_str(v));
  } else {
    v = yyjson_obj_get(root, "message");
    if (yyjson_is_str(v)) copy_clean(message, message_sz, yyjson_get_str(v));
    v = yyjson_obj_get(root, "code");
    if (yyjson_is_str(v)) copy_clean(provider_code, code_sz, yyjson_get_str(v));
  }
  v = yyjson_obj_get(root, "request_id");
  if (!yyjson_is_str(v)) v = yyjson_obj_get(root, "id");
  if (yyjson_is_str(v) && request_id && rid_sz && !request_id[0])
    copy_clean(request_id, rid_sz, yyjson_get_str(v));
  yyjson_doc_free(doc);
}

static long retry_base_ms(void) {
  const char *raw = getenv("NEO_LLM_RETRY_BASE_MS");
  long value = raw && raw[0] ? strtol(raw, NULL, 10) : 500;
  if (value < 0) value = 0;
  if (value > 10000) value = 10000;
  return value;
}

static void sleep_retry_ms(long ms) {
  struct timespec ts;
  if (ms <= 0) return;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  while (nanosleep(&ts, &ts) != 0) { /* 被信号打断时按剩余时间继续 */ }
}

static int do_request(const char *url, const char *api_key, const char *body, llm_response_t *out,
                      long *http_code, char *transport_error, size_t error_sz,
                      char *request_id, size_t rid_sz, long *retry_after_sec) {
  neo_http_response_t hr;
  int err;

  out->data = NULL;
  out->size = 0;
  memset(&hr, 0, sizeof(hr));
  err = neo_http_post_json(url, api_key, body, 120, &hr);
  if (err != 0) {
    copy_clean(transport_error, error_sz, hr.error[0] ? hr.error : "HTTPS transport failed");
    if (request_id && rid_sz) copy_clean(request_id, rid_sz, hr.request_id);
    neo_http_response_free(&hr);
    return -1;
  }
  *http_code = hr.status;
  if (request_id && rid_sz) copy_clean(request_id, rid_sz, hr.request_id);
  if (retry_after_sec) *retry_after_sec = hr.retry_after_sec;
  out->data = hr.body;
  out->size = hr.body_len;
  hr.body = NULL; /* 所有权交给 out */
  neo_http_response_free(&hr);
  return 0;
}

static int llm_post_body(const char *base_url, const char *api_key, const char *body,
                         llm_response_t *out) {
  char url[1024];
  char transport_error[256] = {0};
  char request_id[128] = {0};
  char provider_message[320] = {0};
  char provider_code[96] = {0};
  long code = 0;
  long retry_after = 0;
  long t0;
  int attempt;
  int max_attempts = 3;
  int err;

  llm_error_clear();
  if (!base_url || !body || !out) {
    set_llm_error("llm_internal", 0, 0, 0, "", "", "无法构造模型请求", "检查配置后重试。");
    return -1;
  }
  out->data = NULL;
  out->size = 0;
  snprintf(url, sizeof(url), "%s/chat/completions", base_url);

  t0 = neo_events_now_ms();
  for (attempt = 1; attempt <= max_attempts; attempt++) {
    long delay = 0;
    int retryable;
    err = do_request(url, api_key, body, out, &code, transport_error, sizeof(transport_error),
                     request_id, sizeof(request_id), &retry_after);
    retryable = err != 0 || code == 408 || code == 409 || code == 429 || code >= 500;
    if (!retryable || attempt == max_attempts) break;
    if (retry_after > 0 && retry_after <= 30) delay = retry_after * 1000L;
    else {
      delay = retry_base_ms() * (attempt == 1 ? 1L : 3L);
      delay += neo_events_now_ms() % 250;
    }
    neo_events_emit("llm_retry", 1, delay, attempt == 1 ? "retry_1" : "retry_2");
    llm_response_free(out);
    out->data = NULL;
    out->size = 0;
    code = 0;
    transport_error[0] = '\0';
    request_id[0] = '\0';
    retry_after = 0;
    sleep_retry_ms(delay);
  }

  if (err != 0) {
    char message[512];
    const char *code_name = "llm_transport";
    const char *hint = "检查本机网络、DNS 或代理后重试；已自动重试失败请求。";
    if (contains_ci(transport_error, "timed out") || contains_ci(transport_error, "timeout")) {
      code_name = "llm_timeout";
      message[0] = '\0';
      snprintf(message, sizeof(message), "模型服务请求超时：%s", transport_error[0] ? transport_error : "timeout");
      hint = "检查网络稳定性后重试；复杂任务可拆小。";
    } else if (contains_ci(transport_error, "DNS")) {
      code_name = "llm_dns";
      snprintf(message, sizeof(message), "模型服务域名解析失败：%s", transport_error);
      hint = "检查 DNS、代理和 model.base_url。";
    } else snprintf(message, sizeof(message), "无法连接模型服务：%s", transport_error[0] ? transport_error : "未知网络错误");
    set_llm_error(code_name, 0, 1, attempt, "", request_id, message, hint);
    neo_events_emit("llm_done", 0, neo_events_now_ms() - t0, code_name);
    neo_events_emit("error", 0, 0, code_name);
    llm_response_free(out);
    fprintf(stderr, "neo: LLM 错误 [%s] %s（已尝试 %d 次）\nneo: 建议: %s\n",
            g_llm_error.code, g_llm_error.message, attempt, g_llm_error.hint);
    return -1;
  }
  if (code != 200) {
    const char *code_name;
    const char *hint;
    char message[512];
    int retryable = code == 408 || code == 409 || code == 429 || code >= 500;
    extract_provider_error(out->data, out->size, provider_message, sizeof(provider_message),
                           provider_code, sizeof(provider_code), request_id, sizeof(request_id));
    if (code == 401 || code == 403) {
      code_name = "llm_auth";
      hint = "检查 config/config.json5 的 model.api_key，或使用 NEO_API_KEY 覆盖。";
      snprintf(message, sizeof(message), "模型服务鉴权失败（HTTP %ld）%s%s", code,
               provider_message[0] ? "：" : "", provider_message);
    } else if (code == 402) {
      code_name = "llm_billing";
      hint = "检查模型服务账户余额、配额或计费状态。";
      snprintf(message, sizeof(message), "模型服务账户余额或配额不可用（HTTP 402）%s%s",
               provider_message[0] ? "：" : "", provider_message);
    } else if (code == 404) {
      code_name = "llm_model_not_found";
      hint = "检查 model.name；model.base_url 应到 /v1，不带 /chat/completions。";
      snprintf(message, sizeof(message), "模型或端点不存在（HTTP 404）%s%s",
               provider_message[0] ? "：" : "", provider_message);
    } else if (code == 429) {
      code_name = "llm_rate_limited";
      hint = "模型服务限流；稍后重试、降低并发，或检查账户额度。";
      snprintf(message, sizeof(message), "模型服务限流（HTTP 429）%s%s",
               provider_message[0] ? "：" : "", provider_message);
    } else if (code == 413 || contains_ci(provider_message, "context") ||
               contains_ci(provider_message, "too long") || contains_ci(provider_message, "maximum tokens")) {
      code_name = "llm_context_limit";
      hint = "缩小上下文或拆分任务，并减少会话历史与工具输出。";
      snprintf(message, sizeof(message), "请求超出模型上下文限制（HTTP %ld）%s%s", code,
               provider_message[0] ? "：" : "", provider_message);
    } else if (code >= 500) {
      code_name = "llm_upstream";
      hint = "模型服务暂时不可用；稍后重试。";
      snprintf(message, sizeof(message), "模型服务暂时不可用（HTTP %ld）%s%s", code,
               provider_message[0] ? "：" : "", provider_message);
    } else if (code == 408) {
      code_name = "llm_timeout";
      hint = "稍后重试，或缩小任务范围。";
      snprintf(message, sizeof(message), "模型服务请求超时（HTTP 408）");
    } else {
      code_name = "llm_invalid_request";
      hint = "检查模型参数与消息格式，或切换模型后重试。";
      snprintf(message, sizeof(message), "模型拒绝了请求（HTTP %ld）%s%s", code,
               provider_message[0] ? "：" : "", provider_message);
    }
    set_llm_error(code_name, code, retryable, attempt, provider_code, request_id, message, hint);
    neo_events_emit("llm_done", 0, neo_events_now_ms() - t0, code_name);
    neo_events_emit("error", 0, 0, code_name);
    fprintf(stderr, "neo: LLM 错误 [%s] %s（HTTP %ld，已尝试 %d 次）\nneo: 建议: %s\n",
            g_llm_error.code, g_llm_error.message, code, attempt, g_llm_error.hint);
    if (g_llm_error.provider_code[0]) fprintf(stderr, "neo: 上游错误码: %s\n", g_llm_error.provider_code);
    if (g_llm_error.request_id[0]) fprintf(stderr, "neo: 请求 ID: %s\n", g_llm_error.request_id);
    llm_response_free(out);
    return -1;
  }
  neo_events_emit("llm_done", 1, neo_events_now_ms() - t0, "ok");
  return 0;
}

int llm_chat(const char *base_url, const char *model, const char *api_key, int max_tokens,
             double temperature, const char *system_prompt, const char *user_message,
             llm_response_t *out) {
  llm_message_t msgs[1];
  char *body;
  llm_response_t extracted = {0};

  if (!out) return -1;
  llm_error_clear();
  out->data = NULL;
  out->size = 0;
  if (max_tokens <= 0) max_tokens = 4096;
  if (max_tokens > 16384) max_tokens = 16384;
  if (temperature < 0.0 || temperature > 2.0) temperature = 0.7;

  msgs[0].role = "user";
  msgs[0].content = user_message ? user_message : "";
  body = build_chat_body(model, max_tokens, temperature, system_prompt, msgs, 1);
  if (!body) {
    set_llm_error("llm_internal", 0, 0, 0, "", "", "无法构造模型请求", "检查配置后重试。");
    return -1;
  }
  if (llm_post_body(base_url, api_key, body, out) != 0) {
    free(body);
    return -1;
  }
  free(body);
  if (!out->data) {
    llm_note_invalid_response("模型返回了空响应");
    llm_response_free(out);
    return -1;
  }
  if (llm_extract_content_json(out->data, &extracted) != 0) {
    llm_note_invalid_response("模型响应缺少 choices[0].message.content");
    llm_response_free(out);
    return -1;
  }
  llm_response_free(out);
  *out = extracted;
  return 0;
}

int llm_post_chat_completions_json(const char *base_url, const char *api_key,
                                   const char *json_body, llm_response_t *out) {
  return llm_post_body(base_url, api_key, json_body, out);
}

int llm_chat_messages(const char *base_url, const char *model, const char *api_key,
                      int max_tokens, double temperature, const char *system_prompt,
                      const llm_message_t *messages, int n_messages, llm_response_t *out) {
  char *body;
  llm_response_t extracted = {0};

  if (!out) return -1;
  llm_error_clear();
  out->data = NULL;
  out->size = 0;
  if (max_tokens <= 0) max_tokens = 4096;
  if (max_tokens > 16384) max_tokens = 16384;
  if (temperature < 0.0 || temperature > 2.0) temperature = 0.7;

  body = build_chat_body(model, max_tokens, temperature, system_prompt, messages, n_messages);
  if (!body) {
    set_llm_error("llm_internal", 0, 0, 0, "", "", "无法构造模型请求", "检查配置后重试。");
    return -1;
  }
  if (llm_post_body(base_url, api_key, body, out) != 0) {
    free(body);
    return -1;
  }
  free(body);
  if (!out->data) {
    llm_note_invalid_response("模型返回了空响应");
    llm_response_free(out);
    return -1;
  }
  if (llm_extract_content_json(out->data, &extracted) != 0) {
    llm_note_invalid_response("模型响应缺少 choices[0].message.content");
    llm_response_free(out);
    return -1;
  }
  llm_response_free(out);
  *out = extracted;
  return 0;
}
