#ifndef NEO_AGENT_TOOLS_H
#define NEO_AGENT_TOOLS_H

#include "config.h"
#include "llm.h"

/*
 * 反应式 tool loop：把能力矩阵行作为 OpenAI tools 发给模型，并在本地沙箱执行。
 * 路径类能力限制在 capability_matrix.root（内部字段 conf->tools.root）下。
 */

/*
 * 多轮 chat/completions + tool_calls，直到模型不再调工具或达 max_rounds。
 * prefix_messages：daemon 历史；可为 NULL。成功时 out_text 为最终助手文本。
 */
int agent_run_with_tools(
  const agent_config_t *conf,
  const char *system_prompt,
  const llm_message_t *prefix_messages,
  int n_prefix,
  const char *user_message,
  llm_response_t *out_text);

/*
 * 按能力名分发一次调用（builtin / commands / mcp_*）。
 * timeout_override_sec>0 时覆盖 command 墙钟；0 表示用矩阵默认。builtin/MCP 不保证。
 * 即使工具返回 "ERROR: ..." 字符串也返回 0（表示已处理）；调用方 free *out_text。
 */
int neo_dispatch_tool(const agent_config_t *conf, const char *root_real,
                      const char *name, const char *args_json,
                      char **out_text, size_t *out_len,
                      int timeout_override_sec);

/* 上一次 neo_dispatch_tool 是否因副作用审批被拒绝。拒绝不重试。 */
int neo_approve_denied(void);

/* 本进程最近一轮工具轨迹，供 -j 把步骤写进 JSON。调用方在每轮对话开始时 reset。 */
void neo_tool_trace_reset(void);
int neo_tool_trace_count(void);
const char *neo_tool_trace_at(int index);
/* 各步工具原文按顺序拼接。没有工具调用时返回 NULL。调用方 free。 */
char *neo_tool_outputs_joined(void);
/*
 * 把本轮工具名和截断后的结果收成一段文本，供会话带到下一轮。
 * 没有工具调用时返回 NULL。调用方 free。
 * 会话只存 role+content，不能把原始 tool 消息直接写回去，否则下一轮会变成孤儿 tool 结果。
 */
char *neo_tool_session_digest(void);
/* 若本轮有工具结果，返回 assistant 正文加摘要；否则返回 assistant 的副本。调用方 free。 */
char *neo_session_with_tool_digest(const char *assistant);

#endif
