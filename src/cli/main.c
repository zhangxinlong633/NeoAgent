/*
 * Neo CLI 入口：单次查询、daemon、dag run、plan/run。
 * 用法：neo [OPTIONS] "user message" | neo daemon | neo dag run NAME | neo plan|run ...
 * 环境：NEO_CONFIG / NEO_MODEL / NEO_API_KEY；助手回复走 stdout，诊断走 stderr。
 */
#include "agent_tools.h"
#include "capability_matrix.h"
#include "config.h"
#include "daemon.h"
#include "llm.h"
#include "neo_bench.h"
#include "neo_events.h"
#include "neo_govern.h"
#include "neo_md_term.h"
#include "neo_memory.h"
#include "neo_prompt.h"
#include "neo_session.h"
#include "neo_telemetry.h"
#include "plan.h"
#include "dag.h"
#include "yyjson.h"
#include <limits.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef NEO_DISABLE_TOOLS_GETENV
#define NEO_DISABLE_TOOLS_GETENV "NEO_DISABLE_TOOLS"
#endif

#define SYSTEM_MAX (256 * 1024)
#define USER_MAX   (64 * 1024)

static size_t read_file_into(char *buf, size_t cap, const char *path, size_t max_chars) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  size_t n = 0;
  if (max_chars <= 0 || max_chars > cap - 1) max_chars = cap - 1;
  while (n < max_chars && fgets(buf + n, (int)(cap - n), f))
    n = strlen(buf);
  if (n >= cap - 1) n = cap - 2;
  buf[n] = '\0';
  fclose(f);
  return n;
}

static void append_section(char *dest, size_t cap, const char *title, const char *path, const char *content) {
  if (!content || !content[0]) return;
  size_t used = strlen(dest);
  if (used + strlen(title) + strlen(path) + strlen(content) + 64 > cap) return;
  strncat(dest, title, cap - used - 1);
  strncat(dest, path, cap - used - 1);
  strncat(dest, "\n\n", cap - used - 1);
  strncat(dest, content, cap - used - 1);
  strncat(dest, "\n\n", cap - used - 1);
}

static void build_user_message(char *buf, size_t cap, char **argv, int start, int argc) {
  buf[0] = '\0';
  for (int i = start; i < argc; i++) {
    if (i > start) strncat(buf, " ", cap - strlen(buf) - 1);
    strncat(buf, argv[i], cap - strlen(buf) - 1);
  }
}

static void print_usage(const char *prog) {
  fprintf(stderr, "Usage: %s [OPTIONS] \"your message\"\n", prog);
  fprintf(stderr, "       %s [OPTIONS] shell\n", prog);
  fprintf(stderr, "       %s [OPTIONS] daemon|-D|--daemon [--socket PATH]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] dag run NAME\n", prog);
  fprintf(stderr, "       %s [OPTIONS] plan [--steps N] [-o FILE] \"task\"\n", prog);
  fprintf(stderr, "       %s [OPTIONS] run NAME|\"task\" [--steps N] [-o FILE]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] memory recall \"query\"\n", prog);
  fprintf(stderr, "       %s [OPTIONS] memory store \"note\"\n", prog);
  fprintf(stderr, "       %s [OPTIONS] bench [--runs N] [--all] [--tune-driver] [--no-cache] [--ref-only] [-j]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] telemetry [-j|--prom]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] release [--tag TAG] [-o FILE]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] verify-proposal FILE [-j]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] promote FILE [--target-dir DIR] [--reason TEXT] [--force]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] rollback [--name NAME] [-j]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] shadow DAG --candidate ALIAS [--baseline ALIAS] [-j] [-o FILE]\n", prog);
  fprintf(stderr, "       %s [OPTIONS] doctor [-j]\n", prog);
  fprintf(stderr, "Options:\n");
  fprintf(stderr, "  -c, --config PATH   Config file (default: config/config.json5)\n");
  fprintf(stderr, "  -C, --chdir DIR     Run as if started in DIR (sandbox root; config still found)\n");
  fprintf(stderr, "  -p, --profile NAME  Use config/profiles/NAME/ (fallback: profiles/NAME/)\n");
  fprintf(stderr, "  -m, --model NAME    Override model name\n");
  fprintf(stderr, "  -d, --debug         Print system prompt, user message and request params to stderr\n");
  fprintf(stderr, "  -v, --verbose       Step / capability / memory summaries on stderr\n");
  fprintf(stderr, "  -R, --render        Render assistant Markdown (default: on)\n");
  fprintf(stderr, "  --no-render         Print raw Markdown / plain text (disable render)\n");
  fprintf(stderr, "  -S, --session ID[,ID...]  Chat: session id(s), default \"%s\"; "
          "daemon (-D): optional mount (load many, write first; no default)\n",
          NEO_SESSION_DEFAULT_ID);
  fprintf(stderr, "  -N, --session-new   Archive default session to YYYYMMDD-HHMMSS, then chat fresh\n");
  fprintf(stderr, "  --session-list      List saved sessions under .neo/sessions/ and exit\n");
  fprintf(stderr, "  --session-clear ID  Delete a saved session file and exit\n");
  fprintf(stderr, "  --role NAME         Use config roles.NAME prompt for this turn\n");
  fprintf(stderr, "  -j, --json          Chat: OpenAI chat.completion JSON on stdout\n");
  fprintf(stderr, "  -o, --output FILE   Chat: write reply/JSON to FILE; plan/run: save dags JSON\n");
  fprintf(stderr, "  --steps N           (with plan/run) Soft target step count (default 10, max 32)\n");
  fprintf(stderr, "  -h, --help          Show this help\n");
  fprintf(stderr, "  shell               Login shell after boot (also: no args on a terminal)\n");
  fprintf(stderr, "  -D, --daemon        Same as subcommand daemon (stdin multi-turn)\n");
  fprintf(stderr, "  daemon              Run as daemon: read from stdin, reply to stdout\n");
  fprintf(stderr, "  --socket PATH       (with daemon) Listen on Unix socket instead of stdin\n");
  fprintf(stderr, "  dag run NAME        Run a declarative DAG from config/catalog\n");
  fprintf(stderr, "  plan \"task\"         LLM emits a DAG (validate only; JSON on stdout)\n");
  fprintf(stderr, "  run NAME|\"task\"     Run named DAG, or plan+execute a task\n");
  fprintf(stderr, "  memory recall Q     Dry-run local memory recall (no LLM); text on stdout\n");
  fprintf(stderr, "  memory store TEXT   Append note into local vector DB (not MEMORY.md)\n");
  fprintf(stderr, "  bench               Run 4-dim baseline (--all pool, --tune-driver, --ref-only)\n");
  fprintf(stderr, "  telemetry           Show live cognitive telemetry (-j JSON, --prom Prometheus)\n");
  fprintf(stderr, "  release             Emit sanitized release.manifest snapshot (no api_key)\n");
  fprintf(stderr, "  verify-proposal F   Validate proposed capability/DAG and emit Evidence Card\n");
  fprintf(stderr, "  promote F           Verify and promote proposal with audit trail & rollback\n");
  fprintf(stderr, "  rollback            Roll back the latest (or --name) promoted asset\n");
  fprintf(stderr, "  shadow DAG          Run baseline vs candidate model on DAG and diff outputs\n");
  fprintf(stderr, "  doctor              Zero-token system health check (models/matrix/DAGs/telemetry)\n");
}

/* 助手正文输出：结果/总结分段上色；Markdown 走 md4c；失败则回退原文。 */
static void neo_print_assistant(const char *data, size_t size, int render) {
  int use_color;
  if (!data || !size) return;
  if (render) {
    use_color = isatty(STDOUT_FILENO) ? 1 : 0;
    if (neo_term_print_reply(data, size, stdout, use_color) == 0) {
      if (data[size - 1] != '\n') putchar('\n');
      return;
    }
    fprintf(stderr, "neo: markdown render failed; printing raw text\n");
  }
  fwrite(data, 1, size, stdout);
  if (data[size - 1] != '\n') putchar('\n');
}

/* 将助手原文写入文件；成功 0。 */
static int neo_write_reply_file(const char *path, const char *data, size_t size) {
  FILE *f;
  if (!path || !path[0]) return -1;
  f = fopen(path, "w");
  if (!f) return -1;
  if (data && size) {
    if (fwrite(data, 1, size, f) != size) {
      fclose(f);
      return -1;
    }
    if (data[size - 1] != '\n' && fputc('\n', f) == EOF) {
      fclose(f);
      return -1;
    }
  }
  if (fclose(f) != 0) return -1;
  return 0;
}

/*
 * 聊天机读输出：OpenAI chat.completion 兼容 JSON（便于现有 SDK/脚本对接）。
 * 成功：id/object/created/model/choices[0].message.content/finish_reason/usage；
 * 另附 neo.session / neo.role（扩展字段，标准客户端可忽略）。
 * 失败：OpenAI error 形状，并附 retryable/http_status/attempts/hint/request_id。
 */
static int neo_emit_chat_json(FILE *fp, int ok, const char *text, size_t text_len,
                              const char *session_id, const char *role,
                              const char *model, const char *error) {
  yyjson_mut_doc *doc;
  yyjson_mut_val *root;
  char *json;
  int rc = -1;
  time_t created;

  if (!fp) return -1;
  created = time(NULL);
  doc = yyjson_mut_doc_new(NULL);
  if (!doc) return -1;
  root = yyjson_mut_obj(doc);
  if (!root) {
    yyjson_mut_doc_free(doc);
    return -1;
  }
  yyjson_mut_doc_set_root(doc, root);

  if (!ok) {
    yyjson_mut_val *err = yyjson_mut_obj(doc);
    const llm_error_t *le = llm_last_error();
    int detailed = le && le->code[0] && le->message[0];
    if (!err) {
      yyjson_mut_doc_free(doc);
      return -1;
    }
    yyjson_mut_obj_add_str(doc, err, "message", detailed ? le->message :
                           (error && error[0] ? error : "failed"));
    yyjson_mut_obj_add_str(doc, err, "type", detailed ? "neo_llm_error" : "neo_error");
    yyjson_mut_obj_add_str(doc, err, "code", detailed ? le->code : "llm_request_failed");
    yyjson_mut_obj_add_null(doc, err, "param");
    if (detailed) {
      yyjson_mut_obj_add_bool(doc, err, "retryable", le->retryable != 0);
      yyjson_mut_obj_add_int(doc, err, "http_status", le->http_status);
      yyjson_mut_obj_add_int(doc, err, "attempts", le->attempts);
      if (le->hint[0]) yyjson_mut_obj_add_strcpy(doc, err, "hint", le->hint);
      if (le->provider_code[0])
        yyjson_mut_obj_add_strcpy(doc, err, "provider_code", le->provider_code);
      if (le->request_id[0])
        yyjson_mut_obj_add_strcpy(doc, err, "request_id", le->request_id);
    }
    yyjson_mut_obj_add_val(doc, root, "error", err);
  } else {
    yyjson_mut_val *choices, *choice, *message, *usage, *neo;
    char idbuf[64];

    snprintf(idbuf, sizeof(idbuf), "chatcmpl-neo-%ld", (long)created);
    yyjson_mut_obj_add_strcpy(doc, root, "id", idbuf);
    yyjson_mut_obj_add_str(doc, root, "object", "chat.completion");
    yyjson_mut_obj_add_int(doc, root, "created", (int64_t)created);
    yyjson_mut_obj_add_strcpy(doc, root, "model",
                             model && model[0] ? model : "unknown");

    message = yyjson_mut_obj(doc);
    choice = yyjson_mut_obj(doc);
    choices = yyjson_mut_arr(doc);
    if (!message || !choice || !choices) {
      yyjson_mut_doc_free(doc);
      return -1;
    }
    yyjson_mut_obj_add_str(doc, message, "role", "assistant");
    if (text && text_len)
      yyjson_mut_obj_add_strn(doc, message, "content", text, text_len);
    else
      yyjson_mut_obj_add_str(doc, message, "content", "");

    yyjson_mut_obj_add_int(doc, choice, "index", 0);
    yyjson_mut_obj_add_val(doc, choice, "message", message);
    yyjson_mut_obj_add_null(doc, choice, "logprobs");
    yyjson_mut_obj_add_str(doc, choice, "finish_reason", "stop");
    yyjson_mut_arr_add_val(choices, choice);
    yyjson_mut_obj_add_val(doc, root, "choices", choices);

    usage = yyjson_mut_obj(doc);
    if (!usage) {
      yyjson_mut_doc_free(doc);
      return -1;
    }
    /* 本地封装不拆 usage；填 0 保持字段形状兼容 */
    yyjson_mut_obj_add_int(doc, usage, "prompt_tokens", 0);
    yyjson_mut_obj_add_int(doc, usage, "completion_tokens", 0);
    yyjson_mut_obj_add_int(doc, usage, "total_tokens", 0);
    yyjson_mut_obj_add_val(doc, root, "usage", usage);

    neo = yyjson_mut_obj(doc);
    if (!neo) {
      yyjson_mut_doc_free(doc);
      return -1;
    }
    if (session_id && session_id[0])
      yyjson_mut_obj_add_strcpy(doc, neo, "session", session_id);
    else
      yyjson_mut_obj_add_null(doc, neo, "session");
    if (role && role[0])
      yyjson_mut_obj_add_strcpy(doc, neo, "role", role);
    else
      yyjson_mut_obj_add_null(doc, neo, "role");
    {
      yyjson_mut_val *tools = yyjson_mut_arr(doc);
      int ti, tn = neo_tool_trace_count();
      if (tools) {
        for (ti = 0; ti < tn; ti++) {
          const char *step = neo_tool_trace_at(ti);
          if (step) yyjson_mut_arr_add_strcpy(doc, tools, step);
        }
        yyjson_mut_obj_add_val(doc, neo, "tools", tools);
      }
    }
    yyjson_mut_obj_add_val(doc, root, "neo", neo);
  }

  json = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, NULL);
  yyjson_mut_doc_free(doc);
  if (!json) return -1;
  if (fputs(json, fp) >= 0 && fputc('\n', fp) != EOF) rc = 0;
  free(json);
  return rc;
}

/* stderr 一行说明本轮 Memory 注入方式（-v / -d / memory 子命令）。 */
static void neo_memory_log(const agent_config_t *conf, const char *recalled) {
  size_t n;
  if (!conf) return;
  n = recalled ? strlen(recalled) : 0;
  if (conf->memory.vector_enabled) {
    fprintf(stderr, "neo memory: vector store=%s chars=%zu top_k=%d dims=%d\n",
            conf->memory.vector_store && conf->memory.vector_store[0]
                ? conf->memory.vector_store
                : ".neo/memory.vdb",
            n,
            conf->memory.vector_top_k > 0 ? conf->memory.vector_top_k : 5,
            conf->memory.vector_dims > 0 ? conf->memory.vector_dims : 64);
  } else {
    fprintf(stderr, "neo memory: truncate path=%s chars=%zu max_chars=%d\n",
            conf->memory.path ? conf->memory.path : "(null)", n,
            conf->memory.max_chars > 0 ? conf->memory.max_chars : 4000);
  }
}

static int cmd_memory_recall(agent_config_t *conf, const char *query) {
  neo_memory_t *mem;
  char *out = NULL;
  if (!conf || !query) return 1;
  if (!conf->memory.vector_enabled && (!conf->memory.path || !conf->memory.path[0])) {
    fprintf(stderr, "neo: memory.path not set (and vector disabled)\n");
    return 1;
  }
  mem = neo_memory_open(conf);
  if (!mem) {
    fprintf(stderr, "neo: memory open failed\n");
    return 1;
  }
  if (neo_memory_recall(mem, query, &out) != 0 || !out) {
    fprintf(stderr, "neo: memory recall empty or failed\n");
    neo_memory_close(mem);
    return 1;
  }
  neo_memory_log(conf, out);
  fputs(out, stdout);
  if (out[0] && out[strlen(out) - 1] != '\n') fputc('\n', stdout);
  free(out);
  neo_memory_close(mem);
  return 0;
}

static int cmd_memory_store(agent_config_t *conf, const char *text) {
  neo_memory_t *mem;
  if (!conf || !text || !text[0]) {
    fprintf(stderr, "neo: memory store requires non-empty text\n");
    return 1;
  }
  if (!conf->memory.vector_enabled) {
    fprintf(stderr, "neo: memory store requires memory.vector.enabled=true\n");
    return 1;
  }
  mem = neo_memory_open(conf);
  if (!mem) {
    fprintf(stderr, "neo: memory open failed\n");
    return 1;
  }
  if (neo_memory_store(mem, text) != 0) {
    fprintf(stderr, "neo: memory store failed\n");
    neo_memory_close(mem);
    return 1;
  }
  fprintf(stderr, "neo memory: store ok chunks=%d store=%s\n", neo_memory_count(mem),
          conf->memory.vector_store && conf->memory.vector_store[0]
              ? conf->memory.vector_store
              : ".neo/memory.vdb");
  neo_memory_close(mem);
  return 0;
}

/* Prefer config/ layout; keep repo-root paths as fallback.
 * NEO_HOME 指向安装目录（make install 的 share 目录）时优先用它的配置，
 * 这样装好的 neo 在任意项目目录里都能找到配置与资产。 */
const char *neo_home(void) {
  const char *h = getenv("NEO_HOME");
  return (h && h[0]) ? h : NULL;
}

static const char *neo_default_config_path(void) {
  static char home_cfg[PATH_MAX];
  const char *home = neo_home();
  if (home) {
    snprintf(home_cfg, sizeof(home_cfg), "%s/config/config.json5", home);
    if (access(home_cfg, R_OK) == 0) return home_cfg;
  }
  if (access("config/config.json5", R_OK) == 0) return "config/config.json5";
  if (access("config.json5", R_OK) == 0) return "config.json5";
  if (home) {
    snprintf(home_cfg, sizeof(home_cfg), "%s/config/config.json5", home);
    return home_cfg;
  }
  return "config/config.json5";
}

static int neo_resolve_profile_dir(const char *name, char *out, size_t out_sz) {
  char cand[PATH_MAX];
  if (!name || !name[0] || !out) return -1;
  if (snprintf(cand, sizeof(cand), "config/profiles/%s", name) >= (int)sizeof(cand))
    return -1;
  if (access(cand, F_OK) == 0) {
    if (strlen(cand) + 1 > out_sz) return -1;
    memcpy(out, cand, strlen(cand) + 1);
    return 0;
  }
  if (snprintf(cand, sizeof(cand), "profiles/%s", name) >= (int)sizeof(cand))
    return -1;
  if (access(cand, F_OK) == 0) {
    if (strlen(cand) + 1 > out_sz) return -1;
    memcpy(out, cand, strlen(cand) + 1);
    return 0;
  }
  /* Prefer new layout in error message path */
  if (snprintf(out, out_sz, "config/profiles/%s", name) >= (int)out_sz)
    return -1;
  return -1;
}

/* ANSI colors for debug (no-op if stderr not a tty; call debug_color_ok() to decide) */
static int debug_color_ok(void) {
  const char *t = getenv("TERM");
  return t && t[0] && strcmp(t, "dumb") != 0;
}
#define D_RESET   "\033[0m"
#define D_CYAN    "\033[36m"
#define D_YELLOW  "\033[33m"
#define D_GREEN   "\033[32m"
#define D_BOLD    "\033[1m"

static void debug_print_request(agent_config_t *conf,
                                const char *base_url, const char *model, int max_tokens, double temperature,
                                const char *system_prompt, const char *user_message) {
  int use_color = debug_color_ok();
  const char *cy = use_color ? D_CYAN : "";
  const char *yl = use_color ? D_YELLOW : "";
  const char *gr = use_color ? D_GREEN : "";
  const char *bd = use_color ? D_BOLD : "";
  const char *re = use_color ? D_RESET : "";

  fprintf(stderr, "\n%s%s=== NEO DEBUG: request params ===%s\n", bd, cy, re);
  fprintf(stderr, "%sbase_url: %s\nmodel: %s\nmax_tokens: %d\ntemperature: %.2f\n%s",
          cy, base_url ? base_url : "(null)", model ? model : "(null)", max_tokens, temperature, re);
  if (conf && conf->rules.path_count > 0) {
    fprintf(stderr, "%srules: ", cy);
    for (int i = 0; i < conf->rules.path_count; i++)
      fprintf(stderr, "%s%s", i ? ", " : "", conf->rules.paths[i] ? conf->rules.paths[i] : "(null)");
    fprintf(stderr, "%s\n", re);
  }
  fprintf(stderr, "\n%s%s=== NEO DEBUG: system prompt (%zu chars) ===%s\n%s%s%s\n%s%s=== END system prompt ===%s\n",
          bd, yl, system_prompt ? strlen(system_prompt) : 0u, re, yl, system_prompt ? system_prompt : "", re, bd, yl, re);
  fprintf(stderr, "\n%s%s=== NEO DEBUG: user message (%zu chars) ===%s\n%s%s%s\n%s%s=== END user message ===%s\n\n",
          bd, gr, user_message ? strlen(user_message) : 0u, re, gr, user_message ? user_message : "", re, bd, gr, re);
}

int main(int argc, char **argv) {
  const char *config_path = getenv("NEO_CONFIG");
  const char *profile = getenv("NEO_PROFILE");
  int config_set = 0;
  char profile_dir[PATH_MAX];
  int used_profile = 0;
  const char *chdir_to = NULL;
  char config_abs[PATH_MAX];

  /* 先扫 -C/--chdir、-c/--config、-p/--profile。
   * 顺序很重要：配置与 profile 都按「运行 neo 时的当前目录」解析，
   * 所以要在真正 chdir 之前把它们定成绝对路径，否则 -C 之后就读不到了。 */
  {
    const char *cfg_arg = NULL;
    const char *prof_arg = NULL;
    int i;
    for (i = 1; i + 1 < argc; i++) {
      if (strcmp(argv[i], "--chdir") == 0 || strcmp(argv[i], "-C") == 0) {
        if (!chdir_to) chdir_to = argv[i + 1];
        i++;
        continue;
      }
      if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
        if (!cfg_arg) cfg_arg = argv[i + 1];
        i++;
        continue;
      }
      if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) {
        if (!prof_arg) prof_arg = argv[i + 1];
        i++;
        continue;
      }
      /* 跳过其它需要值的选项，避免把它们的值当成上面三个 */
      if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--model") == 0 ||
          strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0 ||
          strcmp(argv[i], "-S") == 0 || strcmp(argv[i], "--session") == 0 ||
          strcmp(argv[i], "--role") == 0 || strcmp(argv[i], "--steps") == 0 ||
          strcmp(argv[i], "--socket") == 0) {
        i++;
      }
    }
    if (prof_arg) {
      profile = prof_arg;
      /* 注意：不要在这里置 config_set。profile 目录里的 neo.json5 才是它的配置，
       * 置了标记反而会挡住下面 `config_path = "neo.json5"` 的默认行为。 */
    }
    if (cfg_arg) {
      config_path = cfg_arg;
      config_set = 1;
    }
  }

  /* 把配置与 profile 目录钉成绝对路径（存在的前提下），再 chdir。
   * 这样 `neo -C /别的仓库 "…"` 仍用你原来的配置（含 api_key）。 */
  if (!config_path || !config_path[0]) {
    const char *def = neo_default_config_path();
    if (def && realpath(def, config_abs)) config_path = config_abs;
    else config_path = def;
  }
  if (config_path && config_path[0] != '/' && config_path[0]) {
    /* 还不存在（首次运行）时也按原目录拼绝对路径，保证 -C 后仍指向同一处 */
    char cwd0[PATH_MAX];
    if (getcwd(cwd0, sizeof(cwd0)) &&
        snprintf(config_abs, sizeof(config_abs), "%s/%s", cwd0, config_path) <
            (int)sizeof(config_abs))
      config_path = config_abs;
  }

  if (chdir_to) {
    if (chdir(chdir_to) != 0) {
      fprintf(stderr, "neo: cannot chdir to %s: %s\n", chdir_to, strerror(errno));
      return 1;
    }
  }

  if (!config_path || !config_path[0]) config_path = neo_default_config_path();
  const char *model_override = NULL;
  int arg_start = 1;

  const char *socket_path = NULL;
  int daemon_mode = 0;
  int shell_mode = 0;
  int debug = 0;
  int verbose = 0;
  int render = 1; /* 默认终端 Markdown 渲染；--no-render 关闭 */

  const char *session_spec = NULL;
  int session_clear = 0;
  int session_list = 0;
  int session_new = 0;
  const char *role_name = NULL;
  int dag_mode = 0;
  const char *dag_name = NULL;
  int memory_mode = 0; /* 1=recall 2=store */
  const char *memory_arg = NULL;
  int plan_mode = 0;
  int run_mode = 0;
  int bench_mode = 0;
  int bench_runs = 1;
  int bench_use_cache = 1;
  int bench_ref_only = 0;
  int bench_all = 0;
  int bench_tune_driver = 0;
  int telemetry_mode = 0;
  int telemetry_prom = 0;
  int release_mode = 0;
  const char *release_tag = NULL;
  int verify_prop_mode = 0;
  int promote_mode = 0;
  int rollback_mode = 0;
  const char *rollback_name = NULL;
  const char *proposal_path = NULL;
  const char *promote_target_dir = NULL;
  const char *promote_reason = NULL;
  int promote_force = 0;
  int shadow_mode = 0;
  const char *shadow_dag = NULL;
  const char *shadow_baseline = NULL;
  const char *shadow_candidate = NULL;
  int doctor_mode = 0;
  int legacy_plan_run = 0;
  const char *plan_out = NULL; /* -o：plan/run 存 DAG；chat 写回复 */
  int out_json = 0;
  int cli_steps = 0; /* 0 = unset; resolved later */

  while (arg_start < argc) {
    if (strcmp(argv[arg_start], "--help") == 0 || strcmp(argv[arg_start], "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    }
    if (strcmp(argv[arg_start], "--config") == 0 || strcmp(argv[arg_start], "-c") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --config requires PATH\n"); return 1; }
      config_path = argv[arg_start + 1];
      config_set = 1;
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--profile") == 0 || strcmp(argv[arg_start], "-p") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --profile requires NAME\n"); return 1; }
      profile = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--model") == 0 || strcmp(argv[arg_start], "-m") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --model requires NAME\n"); return 1; }
      model_override = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    /* 先切到目标目录再读配置：沙箱 root 与 .neo/ 都跟着走，
     * 这样 `neo -C /别的仓库 "分析一下"` 不必先手动 cd。 */
    if (strcmp(argv[arg_start], "--chdir") == 0 || strcmp(argv[arg_start], "-C") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --chdir requires DIR\n"); return 1; }
      chdir_to = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--output") == 0 || strcmp(argv[arg_start], "-o") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --output requires FILE\n"); return 1; }
      plan_out = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--json") == 0 || strcmp(argv[arg_start], "-j") == 0) {
      out_json = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--steps") == 0) {
      char *end = NULL;
      long v;
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --steps requires N\n"); return 1; }
      v = strtol(argv[arg_start + 1], &end, 10);
      if (!end || *end || v < 1 || v > PLAN_MAX_TARGET_STEPS) {
        fprintf(stderr, "neo: --steps must be an integer 1..%d\n", PLAN_MAX_TARGET_STEPS);
        return 1;
      }
      cli_steps = (int)v;
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--run") == 0) {
      legacy_plan_run = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "shell") == 0) {
      shell_mode = 1;
      daemon_mode = 1;
      arg_start++;
      continue;
    }
    /* daemon 子命令；-D/--daemon 别名（-d 仍是 --debug） */
    if (strcmp(argv[arg_start], "daemon") == 0 ||
        strcmp(argv[arg_start], "--daemon") == 0 ||
        strcmp(argv[arg_start], "-D") == 0) {
      daemon_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "plan") == 0) {
      plan_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "run") == 0) {
      run_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "dag") == 0) {
      if (arg_start + 2 >= argc || strcmp(argv[arg_start + 1], "run") != 0) {
        fprintf(stderr, "neo: usage: dag run NAME\n");
        return 1;
      }
      dag_mode = 1;
      dag_name = argv[arg_start + 2];
      arg_start += 3;
      continue;
    }
    if (strcmp(argv[arg_start], "memory") == 0) {
      if (arg_start + 2 >= argc) {
        fprintf(stderr, "neo: usage: memory recall|store \"text\"\n");
        return 1;
      }
      if (strcmp(argv[arg_start + 1], "recall") == 0) {
        memory_mode = 1;
      } else if (strcmp(argv[arg_start + 1], "store") == 0) {
        memory_mode = 2;
      } else {
        fprintf(stderr, "neo: usage: memory recall|store \"text\"\n");
        return 1;
      }
      memory_arg = argv[arg_start + 2];
      arg_start += 3;
      continue;
    }
    if (strcmp(argv[arg_start], "workflow") == 0) {
      fprintf(stderr, "neo: 'workflow' was removed; use 'dag run NAME' or 'run NAME'\n");
      return 1;
    }
    if (strcmp(argv[arg_start], "bench") == 0) {
      bench_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "telemetry") == 0) {
      telemetry_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--prom") == 0) {
      telemetry_prom = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "release") == 0) {
      release_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--tag") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --tag requires TAG\n"); return 1; }
      release_tag = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "verify-proposal") == 0) {
      if (arg_start + 1 >= argc) {
        fprintf(stderr, "neo: verify-proposal requires FILE\n");
        return 1;
      }
      verify_prop_mode = 1;
      proposal_path = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "promote") == 0) {
      if (arg_start + 1 >= argc) {
        fprintf(stderr, "neo: promote requires FILE\n");
        return 1;
      }
      promote_mode = 1;
      proposal_path = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--target-dir") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --target-dir requires DIR\n"); return 1; }
      promote_target_dir = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--reason") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --reason requires TEXT\n"); return 1; }
      promote_reason = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--force") == 0) {
      promote_force = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "shadow") == 0) {
      if (arg_start + 1 >= argc) {
        fprintf(stderr, "neo: shadow requires DAG_NAME\n");
        return 1;
      }
      shadow_mode = 1;
      shadow_dag = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--baseline") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --baseline requires MODEL_ALIAS\n"); return 1; }
      shadow_baseline = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--candidate") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --candidate requires MODEL_ALIAS\n"); return 1; }
      shadow_candidate = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "doctor") == 0) {
      doctor_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--runs") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --runs requires N (1..5)\n"); return 1; }
      bench_runs = atoi(argv[arg_start + 1]);
      if (bench_runs < 1 || bench_runs > 5) {
        fprintf(stderr, "neo: --runs must be 1..5\n");
        return 1;
      }
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--no-cache") == 0) {
      bench_use_cache = 0;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--ref-only") == 0) {
      bench_ref_only = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--all") == 0) {
      bench_all = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--tune-driver") == 0) {
      bench_tune_driver = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "rollback") == 0) {
      rollback_mode = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--name") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --name requires NAME\n"); return 1; }
      rollback_name = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--socket") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --socket requires PATH\n"); return 1; }
      socket_path = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--debug") == 0 || strcmp(argv[arg_start], "-d") == 0) {
      debug = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--verbose") == 0 || strcmp(argv[arg_start], "-v") == 0) {
      verbose = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--render") == 0 || strcmp(argv[arg_start], "-R") == 0) {
      render = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--no-render") == 0) {
      render = 0;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--session") == 0 || strcmp(argv[arg_start], "-S") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --session requires ID[,ID...]\n"); return 1; }
      session_spec = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--session-new") == 0 || strcmp(argv[arg_start], "-N") == 0) {
      session_new = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--session-list") == 0) {
      session_list = 1;
      arg_start++;
      continue;
    }
    if (strcmp(argv[arg_start], "--session-clear") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --session-clear requires ID\n"); return 1; }
      session_spec = argv[arg_start + 1];
      session_clear = 1;
      arg_start += 2;
      continue;
    }
    if (strcmp(argv[arg_start], "--role") == 0) {
      if (arg_start + 1 >= argc) { fprintf(stderr, "neo: --role requires NAME\n"); return 1; }
      role_name = argv[arg_start + 1];
      arg_start += 2;
      continue;
    }
    /* 未知 -* 不当作聊天正文，避免 ./neo -D 之类误打进 default session */
    if (argv[arg_start][0] == '-' && argv[arg_start][1] != '\0') {
      fprintf(stderr, "neo: unknown option '%s'\n", argv[arg_start]);
      print_usage(argv[0]);
      return 1;
    }
    break;
  }

  if (profile && profile[0]) {
#if defined(__linux__) || defined(__APPLE__)
    if (neo_resolve_profile_dir(profile, profile_dir, sizeof(profile_dir)) != 0) {
      fprintf(stderr, "neo: profile not found (tried config/profiles/%s and profiles/%s)\n",
              profile, profile);
      return 1;
    }
    if (chdir(profile_dir) != 0) {
      fprintf(stderr, "neo: cannot chdir to profile '%s'\n", profile_dir);
      return 1;
    }
    used_profile = 1;
    if (!config_set) {
      config_path = "neo.json5";
    }
#else
    fprintf(stderr, "neo: profiles require Linux/macOS\n");
    return 1;
#endif
    (void)used_profile;
  }

  /* 无参数且站在终端上：这就是开机后的默认壳，不是缺了子命令。登录壳的 argv[0] 以 - 开头。 */
  if (!daemon_mode && !plan_mode && !run_mode && !memory_mode && !dag_mode &&
      !bench_mode && !telemetry_mode && !release_mode && !verify_prop_mode && !promote_mode &&
      !rollback_mode && !shadow_mode && !doctor_mode &&
      arg_start >= argc &&
      (isatty(STDIN_FILENO) || (argv[0] && argv[0][0] == '-'))) {
    shell_mode = 1;
    daemon_mode = 1;
  }
  if (shell_mode) setenv("NEO_SHELL", "1", 1);
  if (shell_mode && !session_spec) session_spec = "shell";

  if (daemon_mode) {
    agent_config_t conf;
    char **d_ids = NULL;
    int d_n = 0;
    int r;
    if (session_new) {
      fprintf(stderr, "neo: -N/--session-new cannot combine with daemon\n");
      return 1;
    }
    if (session_list || session_clear) {
      fprintf(stderr, "neo: --session-list/--session-clear cannot combine with daemon\n");
      return 1;
    }
    if (session_spec) {
      if (neo_session_parse_ids(session_spec, &d_ids, &d_n) != 0) {
        fprintf(stderr, "neo: invalid -S/--session for daemon "
                "(ids: [A-Za-z0-9_-], comma-separated, max 8, no duplicates)\n");
        return 1;
      }
    }
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      neo_session_free_ids(d_ids, d_n);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    if (model_override) config_apply_model_override(&conf, model_override);
    {
      char rel_id[32];
      neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
      neo_events_set_release_id(rel_id);
    }
    neo_events_emit("session_start", 1, 0, d_n > 0 && d_ids ? d_ids[0] : "daemon");
    r = socket_path ? run_daemon_socket(&conf, socket_path, debug, verbose, d_ids, d_n)
                    : run_daemon_stdin(&conf, debug, verbose, render, d_ids, d_n);
    neo_session_free_ids(d_ids, d_n);
    config_free(&conf);
    return r != 0;
  }

  if (bench_mode) {
    agent_config_t conf;
    char rel_id[32];
    int r;
    if (bench_ref_only) {
      config_set_config_dir(config_path);
      return neo_bench_print_reference(stdout, out_json) != 0;
    }
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    if (model_override) config_apply_model_override(&conf, model_override);
    neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
    neo_events_set_release_id(rel_id);
    if (bench_tune_driver)
      r = neo_bench_tune_driver(&conf, bench_runs, out_json, stdout);
    else if (bench_all)
      r = neo_bench_run_all(&conf, bench_runs, bench_use_cache, out_json, stdout);
    else
      r = neo_bench_run(&conf, bench_runs, bench_use_cache, out_json, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (telemetry_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = telemetry_prom ? neo_telemetry_print_prometheus(&conf, stdout)
                       : neo_telemetry_print_summary(&conf, stdout, out_json);
    config_free(&conf);
    return r != 0;
  }

  if (release_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = neo_govern_emit_release_manifest(&conf, release_tag, plan_out, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (verify_prop_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = neo_govern_verify_proposal(&conf, proposal_path, out_json, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (promote_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = neo_govern_promote_proposal(&conf, proposal_path, promote_target_dir,
                                    promote_reason, promote_force, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (rollback_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = neo_govern_rollback_promotion(&conf, rollback_name, out_json, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (doctor_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    r = neo_govern_doctor(&conf, out_json, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (shadow_mode) {
    agent_config_t conf;
    char rel_id[32];
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
    neo_events_set_release_id(rel_id);
    r = neo_govern_shadow_run(&conf, shadow_dag, shadow_baseline, shadow_candidate,
                              verbose, out_json, plan_out, stdout);
    config_free(&conf);
    return r != 0;
  }

  if (memory_mode) {
    agent_config_t conf;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    if (memory_mode == 2)
      r = cmd_memory_store(&conf, memory_arg);
    else
      r = cmd_memory_recall(&conf, memory_arg);
    config_free(&conf);
    return r != 0;
  }

  if (dag_mode) {
    agent_config_t conf;
    char *out = NULL;
    int r;
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    if (model_override) config_apply_model_override(&conf, model_override);
    {
      char rel_id[32];
      neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
      neo_events_set_release_id(rel_id);
    }
    r = dag_run(&conf, dag_name, &out, verbose);
    if (r == 0 && out) fputs(out, stdout);
    if (out && out[0] && out[strlen(out) - 1] != '\n') fputc('\n', stdout);
    free(out);
    config_free(&conf);
    return r != 0;
  }

  if (legacy_plan_run && !plan_mode && !run_mode) {
    fprintf(stderr, "neo: use 'neo run' instead of '--run'\n");
    return 1;
  }

  if (plan_mode || run_mode) {
    agent_config_t conf;
    int r;
    if (legacy_plan_run) {
      fprintf(stderr, "neo: use 'neo run' instead of 'plan --run'\n");
      return 1;
    }
    if (arg_start >= argc) {
      fprintf(stderr, "neo: %s requires a task string\n", run_mode ? "run" : "plan");
      return 1;
    }
    config_init(&conf);
    if (config_load_file(&conf, config_path) != 0) {
      fprintf(stderr, "neo: failed to load config from %s\n", config_path);
      config_free(&conf);
      return 1;
    }
    config_apply_env(&conf);
    if (model_override) config_apply_model_override(&conf, model_override);
    {
      char rel_id[32];
      neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
      neo_events_set_release_id(rel_id);
    }
    /* run：若首参精确匹配已加载图名 → 直接跑 DAG，不经 planner */
    if (run_mode && config_find_dag(&conf, argv[arg_start])) {
      char *out = NULL;
      int wr;
      if (arg_start + 1 < argc) {
        fprintf(stderr, "neo: run: unexpected arguments after DAG name '%s'\n",
                argv[arg_start]);
        config_free(&conf);
        return 1;
      }
      if (cli_steps || plan_out)
        fprintf(stderr, "neo: run: --steps/-o ignored when running named DAG\n");
      wr = dag_run(&conf, argv[arg_start], &out, verbose);
      if (wr == 0 && out) fputs(out, stdout);
      if (out && out[0] && out[strlen(out) - 1] != '\n') fputc('\n', stdout);
      free(out);
      config_free(&conf);
      return wr != 0;
    }
    /* plan：JSON on stdout；run 未命中图名：plan then execute */
    r = plan_run(&conf, argv[arg_start], run_mode ? 1 : 0, run_mode ? 1 : 0, cli_steps, plan_out,
                 debug, verbose);
    config_free(&conf);
    return r != 0;
  }

  if (session_list) {
    neo_session_info_t *slist = NULL;
    int sn = 0, si;
    if (neo_session_list(&slist, &sn) != 0) {
      fprintf(stderr, "neo: failed to list sessions\n");
      return 1;
    }
    if (sn == 0) {
      printf("(no sessions under .neo/sessions/)\n");
    } else {
      printf("%-20s %6s  %s\n", "ID", "TURNS", "MTIME");
      for (si = 0; si < sn; si++) {
        char tbuf[64];
        struct tm *tm = localtime(&slist[si].mtime);
        if (!tm || strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", tm) == 0)
          snprintf(tbuf, sizeof(tbuf), "%ld", (long)slist[si].mtime);
        printf("%-20s %6d  %s\n", slist[si].id, slist[si].n_messages / 2, tbuf);
      }
    }
    neo_session_list_free(slist, sn);
    return 0;
  }

  if (session_clear) {
    if (!session_spec || !neo_session_id_ok(session_spec)) {
      fprintf(stderr, "neo: --session-clear needs a single id ([A-Za-z0-9_-], max 64)\n");
      return 1;
    }
    if (neo_session_clear(session_spec) != 0) {
      fprintf(stderr, "neo: failed to clear session '%s'\n", session_spec);
      return 1;
    }
    if (verbose) fprintf(stderr, "neo session: cleared id=%s\n", session_spec);
    return 0;
  }

  /* -N：把 default 挪到时间戳 id，再在空的 default 上聊（可与消息同用；不可与 -S 同用）。 */
  if (session_new) {
    char archived[65];
    if (session_spec) {
      fprintf(stderr, "neo: --session-new cannot combine with -S/--session\n");
      return 1;
    }
    if (neo_session_archive_default(archived, sizeof(archived)) != 0) {
      fprintf(stderr, "neo: failed to archive default session\n");
      return 1;
    }
    if (archived[0])
      fprintf(stderr, "neo session: archived default -> %s\n", archived);
    else if (verbose)
      fprintf(stderr, "neo session: default was empty (nothing archived)\n");
  }

  if (arg_start >= argc) {
    if (session_new) return 0;
    fprintf(stderr, "Usage: neo [OPTIONS] \"your message\" or neo run \"task\" or neo daemon\n");
    return 1;
  }

  /* 单次聊天默认落盘到 default（显式 -S 仍可覆盖）。 */
  if (!session_spec) session_spec = NEO_SESSION_DEFAULT_ID;

  agent_config_t conf;
  config_init(&conf);
  if (config_load_file(&conf, config_path) != 0) {
    fprintf(stderr, "neo: failed to load config from %s\n", config_path);
    config_free(&conf);
    return 1;
  }
  config_apply_env(&conf);
  if (model_override) config_apply_model_override(&conf, model_override);
  {
    char rel_id[32];
    neo_govern_compute_release_id(&conf, rel_id, sizeof(rel_id));
    neo_events_set_release_id(rel_id);
  }

  char *system_prompt = malloc(SYSTEM_MAX);
  char *user_message  = malloc(USER_MAX);
  char *tmp           = malloc(65536);
  if (!system_prompt || !user_message) {
    free(system_prompt);
    free(user_message);
    free(tmp);
    config_free(&conf);
    return 1;
  }
  system_prompt[0] = '\0';
  user_message[0]  = '\0';
  if (!tmp) tmp = malloc(1024);

  strncat(system_prompt,
          "You are a helpful assistant. Follow any soul, rules, and bootstrap instructions below.\n\n",
          SYSTEM_MAX - 1);

  {
    time_t now = time(NULL);
    struct tm *utc = gmtime(&now);
    char datebuf[80];
    char line[96];
    if (utc && strftime(datebuf, sizeof(datebuf), "%Y-%m-%d %H:%M UTC", utc) > 0)
      snprintf(line, sizeof(line), "Current date and time: %s\n\n", datebuf);
    else
      strcpy(line, "Current date and time: (unknown)\n\n");
    strncat(system_prompt, line, SYSTEM_MAX - 1);
  }

#if defined(__linux__) || defined(__APPLE__)
  if (conf.workspace.prompt_cwd) {
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) {
      strncat(system_prompt, "## Workspace\n\nNeo process working directory: ", SYSTEM_MAX - strlen(system_prompt) - 1);
      strncat(system_prompt, cwd, SYSTEM_MAX - strlen(system_prompt) - 1);
      strncat(system_prompt, "\n\n", SYSTEM_MAX - strlen(system_prompt) - 1);
    }
  }
#endif

  build_user_message(user_message, USER_MAX, argv, arg_start, argc);
  /* 启发式先写入，再 recall，使本轮 system 可能已含新记忆 */
  (void)neo_memory_auto_store(&conf, user_message, verbose || debug);
  if (tmp && conf.soul.path && conf.soul.path[0]) {
    size_t max_soul = (conf.soul.max_chars > 0) ? (size_t)conf.soul.max_chars : 8000;
    if (read_file_into(tmp, 65536, conf.soul.path, max_soul) > 0)
      append_section(system_prompt, SYSTEM_MAX, "## Soul\n\n", conf.soul.path, tmp);
  }
  if (tmp) {
    for (int i = 0; i < conf.bootstrap.path_count; i++) {
      const char *path = conf.bootstrap.paths[i];
      size_t max_c = (conf.bootstrap.max_chars_per_file > 0) ? (size_t)conf.bootstrap.max_chars_per_file : 8000;
      if (read_file_into(tmp, 65536, path, max_c) > 0)
        append_section(system_prompt, SYSTEM_MAX, "## Bootstrap: ", path, tmp);
    }
  }
  if (tmp) {
    for (int i = 0; i < conf.rules.path_count; i++) {
      const char *path = conf.rules.paths[i];
      size_t max_c = (conf.rules.max_chars_per_file > 0) ? (size_t)conf.rules.max_chars_per_file : 8000;
      if (read_file_into(tmp, 65536, path, max_c) > 0)
        append_section(system_prompt, SYSTEM_MAX, "## Rules: ", path, tmp);
    }
  }

  if (conf.memory.path) {
    neo_memory_t *mem = neo_memory_open(&conf);
    char *recalled = NULL;
    if (mem && neo_memory_recall(mem, user_message, &recalled) == 0 && recalled && recalled[0]) {
      if (verbose || debug) neo_memory_log(&conf, recalled);
      append_section(system_prompt, SYSTEM_MAX, "## Memory (context)\n\n", "", recalled);
    }
    free(recalled);
    neo_memory_close(mem);
  }

  if (conf.tools.enabled && getenv(NEO_DISABLE_TOOLS_GETENV) == NULL) {
    capability_matrix_t mx;
    char *listing;
    strncat(system_prompt,
            "\n\n## Tools (executed by host)\n"
            "Capabilities below are executed by Neo (Capability Matrix). "
            "Prefer tool calls / existing DAGs over inventing shell. "
            NEO_PROMPT_PATH_RULE
            "Command argv[0] may be relative under root or an absolute allowlisted path. "
            "http_get (when listed) is HTTPS-only with host allowlist and follows up to 3 same-allowlist redirects.\n"
            NEO_PROMPT_TOOL_ARG_RULE
            "After tools, reply with only what the user asked for. "
            "Do not add a 总结 section, a recap of what you did, or an offer of the next query. "
            "Do not restate the tool list, the matrix, or setup instructions.\n"
            "Never end a turn by asking the user whether to continue or offering to try something else. "
            "If a fetch fails or a page is blocked, try the concrete alternatives yourself first "
            "(another allowlisted host, a different URL shape, a search endpoint, unix_curl when listed), "
            "then report what you actually got.\n"
            "Capability tensor axes are domain × effect × place. "
            "Pick the lowest-cost local cell that already does the job before browsing. "
            "If that cell fails or the task is still unfinished, do not stop and do not explain the matrix. "
            "Call the next capability named in the tensor expansion and continue until the task is done. "
            "If you still cannot answer, call universal_consult with the user's question. "
            "It records one new capability and gives a direct answer; then answer the user from that. "
            "Skip universal_consult when capability_matrix.universal is off.\n"
            "Questions about 股票, 行情, 大盘, 纳斯达克, Nasdaq, 美股, or a 6-digit A-share code must call stock_brief before answering. "
            "Never claim that capability is missing until stock_brief has been called. "
            "If stock_brief returns ERROR, propose_capability for a script already under scripts/tools, then call that new name in this same turn. "
            "code × exec × local is cc_build_run.\n"
            "### Capability Matrix\n",
            SYSTEM_MAX - strlen(system_prompt) - 1);
    capability_matrix_init(&mx);
    if (capability_matrix_build_from_config(&mx, &conf) == 0) {
      listing = capability_matrix_prompt_listing(&mx);
      if (listing) {
        strncat(system_prompt, listing, SYSTEM_MAX - strlen(system_prompt) - 1);
        free(listing);
      }
    }
    capability_matrix_free(&mx);
  }

  /* 多角色同会话：本轮注入 ## Role；历史仍共享 -S 落盘。 */
  if (role_name) {
    const neo_role_t *role = config_find_role(&conf, role_name);
    if (conf.role_count <= 0) {
      fprintf(stderr, "neo: --role requires config roles{} (none configured)\n");
      config_free(&conf);
      free(system_prompt);
      free(user_message);
      free(tmp);
      return 1;
    }
    if (!role || !role->prompt) {
      fprintf(stderr, "neo: unknown --role '%s'\n", role_name);
      config_free(&conf);
      free(system_prompt);
      free(user_message);
      free(tmp);
      return 1;
    }
    strncat(system_prompt, "\n\n## Role: ", SYSTEM_MAX - strlen(system_prompt) - 1);
    strncat(system_prompt, role->name, SYSTEM_MAX - strlen(system_prompt) - 1);
    strncat(system_prompt, "\n\n", SYSTEM_MAX - strlen(system_prompt) - 1);
    strncat(system_prompt, role->prompt, SYSTEM_MAX - strlen(system_prompt) - 1);
    strncat(system_prompt, "\n", SYSTEM_MAX - strlen(system_prompt) - 1);
    /* 若角色绑定了模型别名且命令行未显式指定 -m，则本轮切换至角色绑定的模型与驱动。 */
    if (!model_override && role->model && role->model[0])
      config_apply_model_override(&conf, role->model);
    if (verbose || debug)
      fprintf(stderr, "neo role: %s\n", role->name);
  }
  config_append_driver_hint(system_prompt, SYSTEM_MAX, &conf.model.driver);

  if (debug)
    debug_print_request(&conf, conf.model.base_url, conf.model.name, conf.model.max_tokens, conf.model.temperature,
                       system_prompt, user_message);

  llm_response_t resp = {0};
  llm_message_t *prefix = NULL;
  int n_prefix = 0;
  char **session_ids = NULL;
  int n_session_ids = 0;
  const char *session_write_id = NULL;
  int err;

  if (session_spec) {
    int si;
    if (neo_session_parse_ids(session_spec, &session_ids, &n_session_ids) != 0) {
      fprintf(stderr,
              "neo: invalid --session (comma-separated [A-Za-z0-9_-], max %d, no duplicates)\n",
              NEO_SESSION_MAX_IDS);
      config_free(&conf);
      free(system_prompt);
      free(user_message);
      free(tmp);
      return 1;
    }
    session_write_id = session_ids[0];
    if (neo_session_load_many(session_ids, n_session_ids, &prefix, &n_prefix) != 0) {
      fprintf(stderr, "neo: failed to load session(s) '%s'\n", session_spec);
      neo_session_free_ids(session_ids, n_session_ids);
      config_free(&conf);
      free(system_prompt);
      free(user_message);
      free(tmp);
      return 1;
    }
    if (verbose || debug) {
      fprintf(stderr, "neo session: load");
      for (si = 0; si < n_session_ids; si++)
        fprintf(stderr, "%s%s", si ? "," : "=", session_ids[si]);
      fprintf(stderr, " msgs=%d write=%s\n", n_prefix, session_write_id);
    }
  }

  neo_events_emit("session_start", 1, 0, session_write_id ? session_write_id : "chat");

  if (conf.tools.enabled && getenv(NEO_DISABLE_TOOLS_GETENV) == NULL)
    err = agent_run_with_tools(&conf, system_prompt, prefix, n_prefix, user_message, &resp);
  else if (n_prefix > 0) {
    llm_message_t *msgs = malloc((size_t)(n_prefix + 1) * sizeof(llm_message_t));
    int ni = 0;
    if (!msgs) {
      err = -1;
    } else {
      for (ni = 0; ni < n_prefix; ni++)
        msgs[ni] = prefix[ni];
      msgs[n_prefix] = (llm_message_t){ "user", user_message };
      err = llm_chat_messages(
        conf.model.base_url, conf.model.name, conf.model.api_key,
        conf.model.max_tokens, conf.model.temperature,
        system_prompt, msgs, n_prefix + 1, &resp);
      free(msgs);
    }
  } else
    err = llm_chat(
      conf.model.base_url,
      conf.model.name,
      conf.model.api_key,
      conf.model.max_tokens,
      conf.model.temperature,
      system_prompt,
      user_message,
      &resp
    );
  neo_session_free(prefix, n_prefix);
  {
    int max_turns = conf.session_max_turns > 0 ? conf.session_max_turns : 10;
    if (err == 0 && session_write_id && resp.data && resp.size) {
      const char *to_save = resp.data;
      char *prefixed = NULL;
      if (role_name) {
        size_t rn = strlen(role_name);
        size_t need = rn + 3 + resp.size + 1; /* [NAME] + space + body */
        prefixed = malloc(need);
        if (prefixed) {
          snprintf(prefixed, need, "[%s] %s", role_name, resp.data);
          to_save = prefixed;
        }
      }
      {
        char *saved = neo_session_with_tool_digest(to_save);
        if (neo_session_append_turn(session_write_id, user_message, saved ? saved : to_save, max_turns) != 0)
          fprintf(stderr, "neo: warning: failed to save session '%s'\n", session_write_id);
        else if (verbose || debug)
          fprintf(stderr, "neo session: saved id=%s%s%s\n", session_write_id,
                  role_name ? " role=" : "", role_name ? role_name : "");
        free(saved);
      }
      free(prefixed);
    }
  }

  /* 机读 / 文件输出须在释放 config 与 session 前完成（要用 model/session 名）。 */
  {
    int emit_rc = 0;
    const char *model_name = conf.model.name;
    FILE *out_fp = NULL;

    if (err != 0) {
      if (out_json) {
        if (plan_out && plan_out[0]) {
          out_fp = fopen(plan_out, "w");
          if (!out_fp) {
            fprintf(stderr, "neo: cannot write %s\n", plan_out);
            emit_rc = -1;
          } else {
            emit_rc = neo_emit_chat_json(out_fp, 0, NULL, 0, session_write_id, role_name,
                                         model_name, "LLM request failed");
            fclose(out_fp);
          }
        } else {
          emit_rc = neo_emit_chat_json(stdout, 0, NULL, 0, session_write_id, role_name,
                                       model_name, "LLM request failed");
        }
      } else {
        const llm_error_t *le = llm_last_error();
        if (le && le->message[0]) {
          fprintf(stderr, "neo: LLM 错误 [%s] %s\n", le->code, le->message);
          if (le->hint[0]) fprintf(stderr, "neo: 建议: %s\n", le->hint);
        } else {
          fprintf(stderr, "neo: LLM request failed\n");
        }
      }
      neo_session_free_ids(session_ids, n_session_ids);
      config_free(&conf);
      free(system_prompt);
      free(user_message);
      free(tmp);
      llm_response_free(&resp);
      return 1;
    }

    if (out_json) {
      /* content 必须是模型的最终回答；工具原文另放 neo.tool_outputs。
       * 早先这里把工具原文拼进 content，导致调用过工具时客户端拿到的是
       * 「排查字段表」而不是结论——聊天界面与 SDK 都会当成回答读走。 */
      char *joined = neo_tool_outputs_joined();
      const char *text = resp.data ? resp.data : (joined ? joined : "");
      size_t text_len = resp.data ? resp.size : (joined ? strlen(joined) : 0);
      if (plan_out && plan_out[0]) {
        out_fp = fopen(plan_out, "w");
        if (!out_fp) {
          fprintf(stderr, "neo: cannot write %s\n", plan_out);
          emit_rc = -1;
        } else {
          emit_rc = neo_emit_chat_json(out_fp, 1, text, text_len, session_write_id,
                                       role_name, model_name, NULL);
          fclose(out_fp);
        }
      } else {
        emit_rc = neo_emit_chat_json(stdout, 1, text, text_len, session_write_id,
                                     role_name, model_name, NULL);
      }
      free(joined);
    } else if (plan_out && plan_out[0]) {
      /* 聊天 -o：只写原文到文件，不刷终端（便于脚本对接） */
      if (neo_write_reply_file(plan_out, resp.data, resp.size) != 0) {
        fprintf(stderr, "neo: cannot write %s\n", plan_out);
        emit_rc = -1;
      } else if (verbose || debug) {
        fprintf(stderr, "neo: wrote reply to %s\n", plan_out);
      }
    } else if (resp.data && resp.size) {
      neo_print_assistant(resp.data, resp.size, render);
    }

    neo_session_free_ids(session_ids, n_session_ids);
    config_free(&conf);
    free(system_prompt);
    free(user_message);
    free(tmp);
    llm_response_free(&resp);
    return emit_rc != 0 ? 1 : 0;
  }
}
