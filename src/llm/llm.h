#ifndef NEO_LLM_H
#define NEO_LLM_H

#include <stddef.h>

typedef struct {
  char *data;
  size_t size;
} llm_response_t;

void llm_response_free(llm_response_t *r);

/* 最近一次 LLM 失败的结构化信息。CLI JSON、daemon 与桌面端共用同一语义。 */
typedef struct {
  char code[40];          /* llm_transport / llm_auth / llm_rate_limited ... */
  char message[512];      /* 面向用户的脱敏摘要 */
  char hint[384];         /* 下一步操作建议 */
  char provider_code[96]; /* 上游 error.code/type，可空 */
  char request_id[128];   /* x-request-id，可空 */
  long http_status;       /* 传输失败时 0 */
  int retryable;
  int attempts;
} llm_error_t;

const llm_error_t *llm_last_error(void);
void llm_error_clear(void);

/* agent_tools 在 HTTP 200 后解析 messages/tool_calls 失败时，补记响应格式错误。 */
void llm_note_invalid_response(const char *message);

int llm_chat(const char *base_url, const char *model, const char *api_key,
             int max_tokens, double temperature,
             const char *system_prompt, const char *user_message,
             llm_response_t *out);

typedef struct {
  const char *role;
  const char *content;
} llm_message_t;

int llm_chat_messages(const char *base_url, const char *model, const char *api_key,
                      int max_tokens, double temperature,
                      const char *system_prompt,
                      const llm_message_t *messages, int n_messages,
                      llm_response_t *out);

/* POST raw JSON body to .../chat/completions; full HTTP body stored in out (not content-only). */
int llm_post_chat_completions_json(const char *base_url, const char *api_key,
                                   const char *json_body, llm_response_t *out);

/* Extract first assistant message string content from a chat/completions JSON response. */
int llm_extract_content_json(const char *json, llm_response_t *out);

#endif
