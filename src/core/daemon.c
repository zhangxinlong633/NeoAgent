/*
 * Daemon mode: stdin loop or Unix socket server, with session history.
 * 交互式 stdin（TTY）会加 User>/neo> 提示符，并对助手回复做 Markdown 渲染。
 */
/* glibc 默认不暴露 wcwidth（XSI）；macOS 自带声明。放在所有 include 之前。 */
#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "agent_tools.h"
#include "capability_matrix.h"
#include "config.h"
#include "llm.h"
#include "neo_bench.h"
#include "neo_govern.h"
#include "neo_md_term.h"
#include "neo_memory.h"
#include "neo_prompt.h"
#include "neo_session.h"
#include "neo_telemetry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <limits.h>

#define SYSTEM_MAX (256 * 1024)
#ifdef LINE_MAX
#undef LINE_MAX
#endif
#define LINE_MAX   (64 * 1024)
#define SHELL_PAGE_SIZE 10

#if defined(__linux__) || defined(__APPLE__)
#define HAVE_UNIX_SOCKET 1
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <math.h>
#include <sys/select.h>
#include <locale.h>
#include <termios.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <pwd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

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

static void build_system_prompt(agent_config_t *conf, const char *user_message, char *out, size_t cap,
                                int verbose) {
  char *tmp = malloc(65536);
  if (!tmp) { out[0] = '\0'; return; }
  out[0] = '\0';
  strncat(out,
          "You are a helpful assistant. Follow any soul, rules, and bootstrap instructions below.\n\n",
          cap - 1);
  {
    time_t now = time(NULL);
    struct tm *utc = gmtime(&now);
    char datebuf[80];
    char line[96];
    if (utc && strftime(datebuf, sizeof(datebuf), "%Y-%m-%d %H:%M UTC", utc) > 0)
      snprintf(line, sizeof(line), "Current date and time: %s\n\n", datebuf);
    else
      strcpy(line, "Current date and time: (unknown)\n\n");
    strncat(out, line, cap - 1);
  }
#if defined(__linux__) || defined(__APPLE__)
  if (conf->workspace.prompt_cwd) {
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) {
      strncat(out, "## Workspace\n\nNeo process working directory: ", cap - strlen(out) - 1);
      strncat(out, cwd, cap - strlen(out) - 1);
      strncat(out, "\n\n", cap - strlen(out) - 1);
    }
  }
#endif
  if (conf->soul.path && conf->soul.path[0]) {
    size_t max_soul = (conf->soul.max_chars > 0) ? (size_t)conf->soul.max_chars : 8000;
    if (read_file_into(tmp, 65536, conf->soul.path, max_soul) > 0)
      append_section(out, cap, "## Soul\n\n", conf->soul.path, tmp);
  }
  for (int i = 0; i < conf->bootstrap.path_count; i++) {
    size_t max_c = (conf->bootstrap.max_chars_per_file > 0) ? (size_t)conf->bootstrap.max_chars_per_file : 8000;
    if (read_file_into(tmp, 65536, conf->bootstrap.paths[i], max_c) > 0)
      append_section(out, cap, "## Bootstrap: ", conf->bootstrap.paths[i], tmp);
  }
  for (int i = 0; i < conf->rules.path_count; i++) {
    size_t max_c = (conf->rules.max_chars_per_file > 0) ? (size_t)conf->rules.max_chars_per_file : 8000;
    if (read_file_into(tmp, 65536, conf->rules.paths[i], max_c) > 0)
      append_section(out, cap, "## Rules: ", conf->rules.paths[i], tmp);
  }
  if (conf->memory.path) {
    neo_memory_t *mem = neo_memory_open(conf);
    char *recalled = NULL;
    if (mem && neo_memory_recall(mem, user_message, &recalled) == 0 && recalled && recalled[0]) {
      if (verbose) {
        if (conf->memory.vector_enabled)
          fprintf(stderr, "neo memory: vector store=%s chars=%zu top_k=%d dims=%d\n",
                  conf->memory.vector_store && conf->memory.vector_store[0]
                      ? conf->memory.vector_store
                      : ".neo/memory.vdb",
                  strlen(recalled),
                  conf->memory.vector_top_k > 0 ? conf->memory.vector_top_k : 5,
                  conf->memory.vector_dims > 0 ? conf->memory.vector_dims : 64);
        else
          fprintf(stderr, "neo memory: truncate path=%s chars=%zu max_chars=%d\n",
                  conf->memory.path, strlen(recalled),
                  conf->memory.max_chars > 0 ? conf->memory.max_chars : 4000);
      }
      append_section(out, cap, "## Memory (context)\n\n", "", recalled);
    }
    free(recalled);
    neo_memory_close(mem);
  }
  if (conf->tools.enabled && getenv("NEO_DISABLE_TOOLS") == NULL) {
    capability_matrix_t mx;
    char *listing;
    strncat(out,
            "\n\n## Tools (executed by host)\n"
            "Capabilities below are executed by Neo (Capability Matrix). "
            "Prefer tool calls / existing DAGs over inventing shell.\n"
            NEO_PROMPT_PATH_RULE
            NEO_PROMPT_TOOL_ARG_RULE
            "### Capability Matrix\n",
            cap - strlen(out) - 1);
    capability_matrix_init(&mx);
    if (capability_matrix_build_from_config(&mx, conf) == 0) {
      listing = capability_matrix_prompt_listing(&mx);
      if (listing) {
        strncat(out, listing, cap - strlen(out) - 1);
        free(listing);
      }
    }
    capability_matrix_free(&mx);
  }
  if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) {
    strncat(out,
            "\n\n## Shell\n"
            "You are the shell after boot. Every user line is work to implement.\n"
            "This turn, use tools to finish the next real slice. "
            "If a cell fails, follow the tensor expansion and keep going. "
            "Do not say a capability is missing before calling the closest existing one "
            "(stock_brief for markets, cc_build_run for C, edit_file/write_file for code).\n"
            "If the job is larger than this turn, land a working slice and name what is left. "
            "The next line continues the same work from this session.\n"
            "Reply with only what was produced. Do not add a 总结 line, a recap, or an offer of the next step.\n",
            cap - strlen(out) - 1);
  }
  free(tmp);
}

#define MAX_SESSION_MESSAGES 64
static struct {
  char *role;
  char *content;
} session_messages[MAX_SESSION_MESSAGES];
static int session_count = 0;

static void session_append(const char *role, const char *content) {
  if (!role || !content) return;
  if (session_count >= MAX_SESSION_MESSAGES) {
    free(session_messages[0].role);
    free(session_messages[0].content);
    memmove(&session_messages[0], &session_messages[1], (session_count - 1) * sizeof(session_messages[0]));
    session_count--;
  }
  session_messages[session_count].role = strdup(role);
  session_messages[session_count].content = strdup(content);
  if (session_messages[session_count].role && session_messages[session_count].content)
    session_count++;
  else {
    free(session_messages[session_count].role);
    free(session_messages[session_count].content);
  }
}

static void session_trim_to(int max_turns) {
  int max_msg = max_turns * 2;
  while (session_count > max_msg) {
    free(session_messages[0].role);
    free(session_messages[0].content);
    memmove(&session_messages[0], &session_messages[1], (session_count - 1) * sizeof(session_messages[0]));
    session_count--;
  }
}

static void session_clear_all(void) {
  int i;
  for (i = 0; i < session_count; i++) {
    free(session_messages[i].role);
    free(session_messages[i].content);
    session_messages[i].role = NULL;
    session_messages[i].content = NULL;
  }
  session_count = 0;
}

/*
 * 从落盘会话灌入内存缓冲。n_ids==0 则只清空。
 * 成功返回 0；失败 -1（已清空缓冲）。
 */
static int session_mount_disk(char *const *ids, int n_ids, int max_turns) {
  llm_message_t *msgs = NULL;
  int n = 0, i;
  session_clear_all();
  if (!ids || n_ids < 1) return 0;
  if (neo_session_load_many(ids, n_ids, &msgs, &n) != 0) return -1;
  for (i = 0; i < n; i++) {
    if (!msgs[i].role || !msgs[i].content) continue;
    session_append(msgs[i].role, msgs[i].content);
  }
  neo_session_free(msgs, n);
  session_trim_to(max_turns > 0 ? max_turns : 10);
  return 0;
}

/* 挂载时把本轮写回 ids[0]；无挂载则 no-op。 */
static void session_persist_turn(const char *write_id, const char *user, const char *assistant,
                                 int max_turns) {
  if (!write_id || !write_id[0] || !user || !assistant) return;
  if (neo_session_append_turn(write_id, user, assistant, max_turns > 0 ? max_turns : 10) != 0)
    fprintf(stderr, "neo daemon: failed to persist turn to session '%s'\n", write_id);
}

static void daemon_log_session_banner(char *const *ids, int n_ids) {
  int i;
  if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) return;
  if (!ids || n_ids < 1) return;
  fprintf(stderr, "neo daemon: session=%s", ids[0] ? ids[0] : "?");
  for (i = 1; i < n_ids; i++) fprintf(stderr, ",%s", ids[i] ? ids[i] : "?");
  if (n_ids > 1) fprintf(stderr, " (write=%s)", ids[0] ? ids[0] : "?");
  fprintf(stderr, "\n");
}

static int do_one_turn(agent_config_t *conf, char *system_prompt, const char *user_input, llm_response_t *out) {
  if (conf->tools.enabled && getenv("NEO_DISABLE_TOOLS") == NULL) {
    llm_message_t *pmsgs = NULL;
    int np = 0;
    if (session_count > 0) {
      pmsgs = malloc((size_t)session_count * sizeof(llm_message_t));
      if (!pmsgs) return -1;
      for (int i = 0; i < session_count; i++) {
        if (!session_messages[i].content) continue;
        pmsgs[np].role = session_messages[i].role;
        pmsgs[np].content = session_messages[i].content;
        np++;
      }
    }
    int err = agent_run_with_tools(conf, system_prompt, pmsgs, np, user_input, out);
    free(pmsgs);
    return err;
  }
  llm_message_t *msgs = malloc((session_count + 1) * sizeof(llm_message_t));
  if (!msgs) return -1;
  int n = 0;
  for (int i = 0; i < session_count && session_messages[i].content; i++)
    msgs[n++] = (llm_message_t){ session_messages[i].role, session_messages[i].content };
  msgs[n++] = (llm_message_t){ "user", user_input };
  int err = llm_chat_messages(
    conf->model.base_url, conf->model.name, conf->model.api_key,
    conf->model.max_tokens, conf->model.temperature,
    system_prompt, msgs, n, out);
  free(msgs);
  return err;
}

#define D_RESET   "\033[0m"
#define D_CYAN    "\033[36m"
#define D_YELLOW  "\033[33m"
#define D_GREEN   "\033[32m"
#define D_RED     "\033[31m"
#define D_BLUE    "\033[34m"
#define D_MAGENTA "\033[35m"
#define D_WHITE   "\033[37m"
#define D_BOLD    "\033[1m"
#define D_DIM     "\033[2m"
static void daemon_debug_print(agent_config_t *conf, const char *system_prompt, const char *user_message) {
  const char *t = getenv("TERM");
  int use_color = t && t[0] && strcmp(t, "dumb") != 0;
  const char *cy = use_color ? D_CYAN : "";
  const char *yl = use_color ? D_YELLOW : "";
  const char *gr = use_color ? D_GREEN : "";
  const char *bd = use_color ? D_BOLD : "";
  const char *re = use_color ? D_RESET : "";
  fprintf(stderr, "\n%s%s=== NEO DEBUG: request params ===%s\n", bd, cy, re);
  fprintf(stderr, "%sbase_url: %s\nmodel: %s\nmax_tokens: %d\ntemperature: %.2f\n%s", cy,
          conf->model.base_url ? conf->model.base_url : "(null)", conf->model.name ? conf->model.name : "(null)",
          conf->model.max_tokens, conf->model.temperature, re);
  if (conf->rules.path_count > 0) {
    fprintf(stderr, "%srules: ", cy);
    for (int i = 0; i < conf->rules.path_count; i++)
      fprintf(stderr, "%s%s", i ? ", " : "", conf->rules.paths[i] ? conf->rules.paths[i] : "(null)");
    fprintf(stderr, "%s\n", re);
  }
  fprintf(stderr, "\n%s%s=== NEO DEBUG: system prompt (%zu chars) ===%s\n%s%s%s\n%s%s=== END system prompt ===%s\n",
          bd, yl, strlen(system_prompt), re, yl, system_prompt, re, bd, yl, re);
  fprintf(stderr, "\n%s%s=== NEO DEBUG: user message (%zu chars) ===%s\n%s%s%s\n%s%s=== END user message ===%s\n\n",
          bd, gr, strlen(user_message), re, gr, user_message, re, bd, gr, re);
}

/* 交互式 REPL：TTY 下显示角色提示符；管道模式保持无前缀原文，方便脚本。 */
static int daemon_stdin_interactive(void) {
#if defined(__linux__) || defined(__APPLE__)
  return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
#else
  return 0;
#endif
}

static int daemon_term_color(void) {
  const char *t = getenv("TERM");
  return t && t[0] && strcmp(t, "dumb") != 0;
}

#if defined(__linux__) || defined(__APPLE__)
static struct termios daemon_stdin_tio_saved;
static int daemon_stdin_tio_saved_ok;
static void shell_cursor_blink(int on);

/* 退出交互前恢复 termios，避免把调用方终端设置永久改掉。 */
static void daemon_stdin_termios_restore(void) {
  shell_cursor_blink(1);
  if (daemon_stdin_tio_saved_ok) {
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &daemon_stdin_tio_saved);
    daemon_stdin_tio_saved_ok = 0;
  }
}

/*
 * 交互输入不用内核的行缓冲。macOS 上 IUTF8 仍按字节退格，汉字会被删成残字节。
 * 这里自己回显，退格删掉一个完整 UTF-8 字符，并让光标保持闪烁。
 */
/* 硬件光标关掉，竖条由我们画。退出时再打开。 */
static void shell_cursor_blink(int on) {
  fputs(on ? "\033[?25h\033[0 q" : "\033[?25l", stderr);
  fflush(stderr);
}

static int utf8_expect(unsigned char c) {
  if (c < 0x80) return 1;
  if ((c & 0xe0) == 0xc0) return c >= 0xc2 ? 2 : 1;
  if ((c & 0xf0) == 0xe0) return 3;
  if ((c & 0xf8) == 0xf0 && c <= 0xf4) return 4;
  return 1;
}

static int utf8_prev_len(const char *s, size_t len) {
  size_t i;
  int n;
  if (len == 0) return 0;
  i = len - 1;
  while (i > 0 && ((unsigned char)s[i] & 0xc0) == 0x80) i--;
  n = utf8_expect((unsigned char)s[i]);
  if (i + (size_t)n != len) return 1;
  return n;
}

/* 本会话输入历史，并追加到 .neo/shell_history。方向键只回看，不写进模型上下文。 */
#define SHELL_HIST_MAX 200
static char *shell_hist[SHELL_HIST_MAX];
static int shell_hist_n;
static char shell_hist_draft[LINE_MAX];
static const char shell_hist_file[] = ".neo/shell_history";

#if defined(__linux__) || defined(__APPLE__)
static void shell_hist_rewrite(void) {
  FILE *f;
  int i;
  mkdir(".neo", 0700);
  f = fopen(shell_hist_file, "w");
  if (!f) return;
  for (i = 0; i < shell_hist_n; i++) {
    if (shell_hist[i] && !strchr(shell_hist[i], '\n')) fprintf(f, "%s\n", shell_hist[i]);
  }
  fclose(f);
}
#endif

static void shell_hist_remember(const char *s, int persist) {
  char *copy;
  int dropped = 0;
  if (!s || !s[0] || strchr(s, '\n')) return;
  if (shell_hist_n > 0 && strcmp(shell_hist[shell_hist_n - 1], s) == 0) return;
  copy = strdup(s);
  if (!copy) return;
  if (shell_hist_n == SHELL_HIST_MAX) {
    free(shell_hist[0]);
    memmove(shell_hist, shell_hist + 1, (size_t)(SHELL_HIST_MAX - 1) * sizeof(char *));
    shell_hist_n--;
    dropped = 1;
  }
  shell_hist[shell_hist_n++] = copy;
#if defined(__linux__) || defined(__APPLE__)
  if (!persist) return;
  if (dropped) {
    shell_hist_rewrite();
  } else {
    FILE *f;
    mkdir(".neo", 0700);
    f = fopen(shell_hist_file, "a");
    if (f) {
      fprintf(f, "%s\n", s);
      fclose(f);
    }
  }
#else
  (void)persist;
  (void)dropped;
#endif
}

static void shell_hist_add(const char *s) { shell_hist_remember(s, 1); }

static void shell_hist_load(void) {
#if defined(__linux__) || defined(__APPLE__)
  FILE *f = fopen(shell_hist_file, "r");
  char buf[4096];
  int n0;
  if (!f) return;
  n0 = 0;
  while (fgets(buf, (int)sizeof(buf), f)) {
    size_t n = strlen(buf);
    int partial = n && buf[n - 1] != '\n' && !feof(f);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    if (partial) {
      int c;
      while ((c = fgetc(f)) != EOF && c != '\n') {
      }
      continue;
    }
    if (buf[0]) {
      if (shell_hist_n == SHELL_HIST_MAX) n0 = 1;
      shell_hist_remember(buf, 0);
    }
  }
  fclose(f);
  if (n0) shell_hist_rewrite();
#else
  (void)0;
#endif
}

static void shell_hist_free(void) {
  int i;
  for (i = 0; i < shell_hist_n; i++) free(shell_hist[i]);
  shell_hist_n = 0;
}

/* 提示符带缩短后的当前目录，风格接近 Nushell：路径在前，neo% 在后。 */
static void shell_print_prompt(void) {
#if defined(__linux__) || defined(__APPLE__)
  char cwd[512];
  char show[560];
  const char *home;
  size_t hlen;
  if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
  home = getenv("HOME");
  hlen = home ? strlen(home) : 0;
  if (hlen && strncmp(cwd, home, hlen) == 0 && (cwd[hlen] == '/' || cwd[hlen] == '\0'))
    snprintf(show, sizeof(show), "~%s", cwd + hlen);
  else
    snprintf(show, sizeof(show), "%s", cwd);
  if (daemon_term_color())
    fprintf(stderr, "%s%s%s %s%sneo%s%s%%%s ", D_GREEN, show, D_RESET, D_BOLD, D_MAGENTA,
            D_RESET, D_BOLD D_YELLOW, D_RESET);
  else
    fprintf(stderr, "%s neo%% ", show);
#else
  fprintf(stderr, "neo%% ");
#endif
  fflush(stderr);
}

static void shell_redraw_line(const char *buf) {
  fputs("\r\033[2K", stderr);
  if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0])
    shell_print_prompt();
  else
    fputs("User> ", stderr);
  if (buf && buf[0]) fputs(buf, stderr);
  fflush(stderr);
}

/* 内建命令在进模型之前处理。返回 1 表示这一行已经做完。 */
static char shell_old_cwd[512];

static int shell_name_cmp(const void *a, const void *b);

static int shell_cmd_is(const char *line, const char *cmd, const char **rest) {
  size_t n = strlen(cmd);
  if (strncmp(line, cmd, n) != 0) return 0;
  if (line[n] == '\0') {
    if (rest) *rest = line + n;
    return 1;
  }
  if (line[n] == ' ' || line[n] == '\t') {
    const char *p = line + n;
    while (*p == ' ' || *p == '\t') p++;
    if (rest) *rest = p;
    return 1;
  }
  return 0;
}

static void shell_expand_user(const char *in, char *out, size_t cap) {
  const char *home = getenv("HOME");
  if (!in || !in[0]) {
    snprintf(out, cap, "%s", ".");
    return;
  }
  if (in[0] == '~' && home && home[0] && (in[1] == '/' || in[1] == '\0'))
    snprintf(out, cap, "%s%s", home, in + 1);
  else
    snprintf(out, cap, "%s", in);
}

static void shell_fmt_size(unsigned long long n, char *out, size_t cap) {
  if (n < 1024)
    snprintf(out, cap, "%llu B", n);
  else if (n < 1024ull * 1024ull)
    snprintf(out, cap, "%.1f KiB", (double)n / 1024.0);
  else
    snprintf(out, cap, "%.1f MiB", (double)n / 1048576.0);
}

#if defined(__linux__) || defined(__APPLE__)
static int shell_ls(const char *arg, int col) {
  char path[1024];
  DIR *d;
  struct dirent *de;
  struct stat st;
  char **names = NULL;
  int n = 0, capn = 0, i, show_dot = 0;
  const char *use = arg;
  if (use && strncmp(use, "-a", 2) == 0 && (use[2] == '\0' || use[2] == ' ')) {
    show_dot = 1;
    use += 2;
    while (*use == ' ') use++;
  }
  shell_expand_user(use && use[0] ? use : ".", path, sizeof(path));
  if (stat(path, &st) != 0) {
    fprintf(stderr, "ls: 打不开 %s\n", path);
    return 1;
  }
  if (!S_ISDIR(st.st_mode)) {
    char sz[32];
    shell_fmt_size((unsigned long long)st.st_size, sz, sizeof(sz));
    fprintf(stderr, "%s  file  %s\n", path, sz);
    return 1;
  }
  d = opendir(path);
  if (!d) {
    fprintf(stderr, "ls: 打不开 %s\n", path);
    return 1;
  }
  while ((de = readdir(d)) != NULL) {
    if (!show_dot && de->d_name[0] == '.') continue;
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (n >= 400) break;
    if (n >= capn) {
      int nc = capn ? capn * 2 : 32;
      char **nn = realloc(names, (size_t)nc * sizeof(char *));
      if (!nn) break;
      names = nn;
      capn = nc;
    }
    names[n] = strdup(de->d_name);
    if (names[n]) n++;
  }
  closedir(d);
  qsort(names, (size_t)n, sizeof(char *), shell_name_cmp);
  if (col) fputs(D_BOLD D_CYAN, stderr);
  fputs("name                type   size\n", stderr);
  if (col) fputs(D_RESET, stderr);
  for (i = 0; i < n; i++) {
    char full[1280];
    char sz[32];
    const char *kind = "file";
    const char *color = col ? D_WHITE : "";
    const char *kcol = col ? D_DIM : "";
    snprintf(full, sizeof(full), "%s/%s", path, names[i]);
    sz[0] = '\0';
    if (stat(full, &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        kind = "dir";
        color = col ? D_BOLD D_CYAN : "";
        kcol = col ? D_CYAN : "";
        snprintf(sz, sizeof(sz), "-");
      } else {
        shell_fmt_size((unsigned long long)st.st_size, sz, sizeof(sz));
        if (col && (st.st_mode & S_IXUSR)) color = D_BOLD D_GREEN;
      }
    }
    if (col)
      fprintf(stderr, "%s%-20s%s  %s%-4s%s  %s%s%s\n", color, names[i], D_RESET, kcol, kind, D_RESET,
              D_YELLOW, sz, D_RESET);
    else
      fprintf(stderr, "%-20s  %-4s  %s\n", names[i], kind, sz);
    free(names[i]);
  }
  free(names);
  return 1;
}

static int shell_cd(const char *arg) {
  char path[1024];
  char now[512];
  const char *home = getenv("HOME");
  if (!getcwd(now, sizeof(now))) snprintf(now, sizeof(now), ".");
  if (!arg || !arg[0]) {
    if (!home || !home[0] || chdir(home) != 0) {
      fprintf(stderr, "cd: 回不到家目录\n");
      return 1;
    }
  } else if (strcmp(arg, "-") == 0) {
    if (!shell_old_cwd[0] || chdir(shell_old_cwd) != 0) {
      fprintf(stderr, "cd: 没有上一个目录\n");
      return 1;
    }
  } else {
    shell_expand_user(arg, path, sizeof(path));
    if (chdir(path) != 0) {
      fprintf(stderr, "cd: 没有这个目录 %s\n", path);
      return 1;
    }
  }
  snprintf(shell_old_cwd, sizeof(shell_old_cwd), "%s", now);
  return 1;
}
#endif

static int shell_name_cmp(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

static void shell_row(int col, const char *key_color, const char *key, const char *val) {
  if (col)
    fprintf(stderr, "%s%-16s%s %s\n", key_color, key, D_RESET, val ? val : "");
  else
    fprintf(stderr, "%-16s %s\n", key, val ? val : "");
}

#define SHELL_ALIAS_MAX 48
static char *shell_alias_name[SHELL_ALIAS_MAX];
static char *shell_alias_val[SHELL_ALIAS_MAX];
static int shell_alias_n;

#define SHELL_DIRSTACK 16
static char *shell_dirstack[SHELL_DIRSTACK];
static int shell_dirstack_n;

static int shell_alias_find(const char *name) {
  int i;
  for (i = 0; i < shell_alias_n; i++) {
    if (shell_alias_name[i] && strcmp(shell_alias_name[i], name) == 0) return i;
  }
  return -1;
}

/* 只替换第一个词，避免 alias / unalias 自己被展开。 */
static void shell_alias_expand(char *line, size_t cap) {
  char word[128];
  const char *rest;
  size_t i = 0, w = 0;
  int idx;
  if (!line || strncmp(line, "alias", 5) == 0 || strncmp(line, "unalias", 7) == 0) return;
  while (line[i] == ' ' || line[i] == '\t') i++;
  while (line[i] && line[i] != ' ' && line[i] != '\t' && w + 1 < sizeof(word)) word[w++] = line[i++];
  word[w] = '\0';
  if (!word[0]) return;
  idx = shell_alias_find(word);
  if (idx < 0) return;
  rest = line + i;
  snprintf(line, cap, "%s%s", shell_alias_val[idx] ? shell_alias_val[idx] : "", rest);
}

static int shell_alias_cmd(const char *spec, int col) {
  char name[128];
  const char *eq;
  int idx, i;
  if (!spec || !spec[0]) {
    for (i = 0; i < shell_alias_n; i++)
      shell_row(col, D_BOLD D_MAGENTA, shell_alias_name[i], shell_alias_val[i]);
    return 1;
  }
  eq = strchr(spec, '=');
  if (!eq) {
    idx = shell_alias_find(spec);
    if (idx < 0) fprintf(stderr, "%salias:%s 没有 %s\n", col ? D_RED : "", col ? D_RESET : "", spec);
    else shell_row(col, D_BOLD D_MAGENTA, shell_alias_name[idx], shell_alias_val[idx]);
    return 1;
  }
  if ((size_t)(eq - spec) == 0 || (size_t)(eq - spec) >= sizeof(name)) {
    fprintf(stderr, "%salias:%s 名字不合法\n", col ? D_RED : "", col ? D_RESET : "");
    return 1;
  }
  memcpy(name, spec, (size_t)(eq - spec));
  name[eq - spec] = '\0';
  idx = shell_alias_find(name);
  if (idx < 0) {
    if (shell_alias_n >= SHELL_ALIAS_MAX) {
      fprintf(stderr, "%salias:%s 满了\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    idx = shell_alias_n++;
    shell_alias_name[idx] = strdup(name);
  } else {
    free(shell_alias_val[idx]);
  }
  shell_alias_val[idx] = strdup(eq + 1);
  return 1;
}

static int shell_unalias(const char *name, int col) {
  int idx, i;
  if (!name || !name[0]) {
    fprintf(stderr, "%sunalias:%s 缺名字\n", col ? D_RED : "", col ? D_RESET : "");
    return 1;
  }
  idx = shell_alias_find(name);
  if (idx < 0) {
    fprintf(stderr, "%sunalias:%s 没有 %s\n", col ? D_RED : "", col ? D_RESET : "", name);
    return 1;
  }
  free(shell_alias_name[idx]);
  free(shell_alias_val[idx]);
  for (i = idx; i + 1 < shell_alias_n; i++) {
    shell_alias_name[i] = shell_alias_name[i + 1];
    shell_alias_val[i] = shell_alias_val[i + 1];
  }
  shell_alias_n--;
  return 1;
}

static int shell_is_builtin_name(const char *name) {
  static const char *names[] = {"help",    "?",      "ls",     "cd",      "pwd",     "date",
                                "whoami",  "sys",    "cap",      "commands", "dags",  "history", "clear",
                                "exit",    "quit",   "echo",   "env",     "export",  "unset",
                                "type",    "which",  "alias",  "unalias", "hostname","uptime",
                                "id",      "pushd",  "popd",   "dirs",    "cat",     "head",
                                "tail",    "mkdir",  "touch",  "basename","dirname", "realpath",
                                "wc",      "cal",    "printenv",
                                "models",  "telemetry", "bench", "doctor", "release", "verify"};
  int i;
  for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
    if (strcmp(name, names[i]) == 0) return 1;
  }
  return 0;
}

#if defined(__linux__) || defined(__APPLE__)
static int shell_show_file(const char *arg, int col, int mode, int nkeep) {
  char path[1024];
  FILE *f;
  char buf[1024];
  int line = 0;
  int shown = 0;
  char *ring[64];
  int rn = 0, i;
  if (nkeep < 1) nkeep = 10;
  if (nkeep > 64) nkeep = 64;
  if (!arg || !arg[0]) {
    fprintf(stderr, "%s缺文件名%s\n", col ? D_RED : "", col ? D_RESET : "");
    return 1;
  }
  shell_expand_user(arg, path, sizeof(path));
  f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "%s打不开%s %s\n", col ? D_RED : "", col ? D_RESET : "", path);
    return 1;
  }
  {
    char probe[512];
    size_t pn = fread(probe, 1, sizeof(probe), f);
    if (memchr(probe, 0, pn)) {
      fprintf(stderr, "%s二进制文件%s %s\n", col ? D_YELLOW : "", col ? D_RESET : "", path);
      fclose(f);
      return 1;
    }
    rewind(f);
  }
  if (mode == 2) {
    memset(ring, 0, sizeof(ring));
    while (fgets(buf, (int)sizeof(buf), f)) {
      size_t n = strlen(buf);
      while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
      if (rn >= nkeep) {
        free(ring[0]);
        memmove(ring, ring + 1, (size_t)(nkeep - 1) * sizeof(char *));
        rn--;
      }
      ring[rn++] = strdup(buf);
    }
    for (i = 0; i < rn; i++) {
      if (col) fprintf(stderr, "%s%s%s\n", D_WHITE, ring[i] ? ring[i] : "", D_RESET);
      else fprintf(stderr, "%s\n", ring[i] ? ring[i] : "");
      free(ring[i]);
    }
    fclose(f);
    return 1;
  }
  while (fgets(buf, (int)sizeof(buf), f)) {
    size_t n = strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    line++;
    if (mode == 1 && shown >= nkeep) break;
    if (mode == 0 && shown >= 400) {
      fprintf(stderr, "%s… 其余省略%s\n", col ? D_DIM : "", col ? D_RESET : "");
      break;
    }
    if (col)
      fprintf(stderr, "%s%4d%s  %s%s%s\n", D_YELLOW, line, D_RESET,
              (buf[0] == '#') ? D_DIM D_GREEN : "", buf, D_RESET);
    else
      fprintf(stderr, "%4d  %s\n", line, buf);
    shown++;
  }
  fclose(f);
  return 1;
}

static int shell_parse_n(const char *rest, int def, const char **path) {
  int n = def;
  if (rest && strncmp(rest, "-n", 2) == 0) {
    const char *p = rest + 2;
    if (*p == ' ') p++;
    n = atoi(p);
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    *path = p;
    if (n < 1) n = def;
    return n;
  }
  *path = rest;
  return def;
}

static void shell_print_dirs(int col) {
  char cwd[512];
  int i;
  if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
  if (col) fprintf(stderr, "%s%s%s", D_BOLD D_GREEN, cwd, D_RESET);
  else fputs(cwd, stderr);
  for (i = shell_dirstack_n - 1; i >= 0; i--) {
    if (col) fprintf(stderr, " %s%s%s", D_CYAN, shell_dirstack[i], D_RESET);
    else fprintf(stderr, " %s", shell_dirstack[i]);
  }
  fputc('\n', stderr);
}
#endif

static int shell_utf8_codepoint(const char *s, unsigned int *cp) {
  const unsigned char *p = (const unsigned char *)s;
  if (p[0] < 0x80) { *cp = p[0]; return 1; }
  if ((p[0] & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) {
    *cp = ((unsigned int)(p[0] & 0x1f) << 6) | (p[1] & 0x3f);
    return 2;
  }
  if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
    *cp = ((unsigned int)(p[0] & 0x0f) << 12) | ((unsigned int)(p[1] & 0x3f) << 6) |
          (p[2] & 0x3f);
    return 3;
  }
  if ((p[0] & 0xf8) == 0xf0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
      (p[3] & 0xc0) == 0x80) {
    *cp = ((unsigned int)(p[0] & 0x07) << 18) | ((unsigned int)(p[1] & 0x3f) << 12) |
          ((unsigned int)(p[2] & 0x3f) << 6) | (p[3] & 0x3f);
    return 4;
  }
  *cp = p[0];
  return 1;
}

static int shell_codepoint_width(unsigned int cp) {
  if ((cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf) ||
      (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff) ||
      (cp >= 0xfe10 && cp <= 0xfe6f) || (cp >= 0xff00 && cp <= 0xff60) ||
      (cp >= 0x1f300 && cp <= 0x1faff)) return 2;
  if ((cp >= 0x0300 && cp <= 0x036f) || cp == 0x200d) return 0;
  return 1;
}

static int shell_text_width(const char *text) {
  int width = 0;
  unsigned int cp;
  int n;
  if (!text) return 0;
  while (*text) {
    n = shell_utf8_codepoint(text, &cp);
    width += shell_codepoint_width(cp);
    text += n;
  }
  return width;
}

static void shell_brief_text(const char *src, char *dst, size_t cap, int max_width) {
  size_t i = 0, n = 0;
  int width = 0;
  if (!dst || cap < 8) return;
  if (!src) src = "";
  while (src[i] && src[i] != '\n') {
    unsigned int cp;
    int need = shell_utf8_codepoint(src + i, &cp);
    int cw = shell_codepoint_width(cp);
    if (width + cw > max_width) break;
    if (src[i + need] && src[i + need] != '\n' && width + cw + 1 > max_width) {
      if (n + 4 >= cap) break;
      memcpy(dst + n, "…", 3);
      n += 3;
      width++;
      break;
    }
    if (n + (size_t)need + 4 >= cap) break;
    memcpy(dst + n, src + i, (size_t)need);
    n += (size_t)need;
    width += cw;
    i += need;
  }
  dst[n] = '\0';
}

static void shell_table_rule(const int *widths, int n) {
  int i, j;
  fputc('+', stderr);
  for (i = 0; i < n; i++) {
    for (j = 0; j < widths[i] + 2; j++) fputc('-', stderr);
    fputc('+', stderr);
  }
  fputc('\n', stderr);
}

static void shell_table_cells(const char *const *cells, const int *widths, int n, int col, int header) {
  int i, pad;
  if (col) fputs(header ? D_BOLD D_CYAN : D_RESET, stderr);
  for (i = 0; i < n; i++) {
    fputs("| ", stderr);
    fputs(cells[i] ? cells[i] : "", stderr);
    pad = widths[i] - shell_text_width(cells[i] ? cells[i] : "");
    while (pad-- > 0) fputc(' ', stderr);
    fputc(' ', stderr);
  }
  fputs("|\n", stderr);
  if (col) fputs(D_RESET, stderr);
}

static void shell_table_cells_key(const char *const *cells, const int *widths, int n, int col,
                                  const char *key_color) {
  int i, pad;
  for (i = 0; i < n; i++) {
    fputs("| ", stderr);
    if (col && i == 0 && key_color) fputs(key_color, stderr);
    fputs(cells[i] ? cells[i] : "", stderr);
    if (col && i == 0 && key_color) fputs(D_RESET, stderr);
    pad = widths[i] - shell_text_width(cells[i] ? cells[i] : "");
    while (pad-- > 0) fputc(' ', stderr);
    fputc(' ', stderr);
  }
  fputs("|\n", stderr);
}

static void shell_table_title(const char *title, int col) {
  if (col) fputs(D_BOLD D_CYAN, stderr);
  fprintf(stderr, "\n%s\n", title);
  if (col) fputs(D_RESET, stderr);
}

static const char *shell_cap_source(cap_source_t source) {
  if (source == CAP_SRC_COMMAND) return "command";
  if (source == CAP_SRC_MCP) return "mcp";
  return "builtin";
}

static const char *shell_cap_effect(cap_effect_t effect) {
  if (effect == CAP_EFFECT_READ) return "read";
  if (effect == CAP_EFFECT_WRITE) return "write";
  if (effect == CAP_EFFECT_NETWORK) return "network";
  return "exec";
}

static int shell_contains_ci(const char *haystack, const char *needle) {
  size_t n;
  if (!haystack || !needle || !needle[0]) return 1;
  n = strlen(needle);
  for (; *haystack; haystack++) {
    size_t i;
    for (i = 0; i < n; i++) {
      unsigned char a = (unsigned char)haystack[i];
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

static int shell_cap_matches(const cap_row_t *row, const char *filter) {
  if (!filter || !filter[0]) return 1;
  return shell_contains_ci(row->name, filter) || shell_contains_ci(row->description, filter) ||
         shell_contains_ci(shell_cap_source(row->source), filter) ||
         shell_contains_ci(shell_cap_effect(row->effect), filter);
}

static void shell_parse_filter_page(const char *input, char *filter, size_t filter_sz, int *page) {
  char copy[LINE_MAX];
  char *end, *last, *number;
  size_t n;
  if (!filter || !filter_sz || !page) return;
  filter[0] = '\0';
  *page = 1;
  if (!input) return;
  snprintf(copy, sizeof(copy), "%s", input);
  n = strlen(copy);
  while (n > 0 && (copy[n - 1] == ' ' || copy[n - 1] == '\t')) copy[--n] = '\0';
  if (!n) return;
  number = strrchr(copy, ' ');
  last = number ? number + 1 : copy;
  {
    char *p = last;
    while (*p && *p >= '0' && *p <= '9') p++;
    if (*p || p == last) {
      snprintf(filter, filter_sz, "%s", copy);
      return;
    }
  }
  *page = atoi(last);
  if (*page < 1) *page = 1;
  if (!number) return;
  *number = '\0';
  while (number > copy && (number[-1] == ' ' || number[-1] == '\t')) number--;
  *number = '\0';
  end = copy + strlen(copy);
  while (end > copy && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
  snprintf(filter, filter_sz, "%s", copy);
}

static void shell_print_commands(const agent_config_t *conf, int col, const char *filter, int page) {
  capability_matrix_t matrix;
  int i, matched = 0, seen = 0, shown = 0, pages, start;
  static const int widths[] = {22, 8, 8, 34};
  static const char *headers[] = {"能力", "来源", "effect", "说明"};
  if (!conf || !conf->tools.enabled) {
    fprintf(stderr, "%s能力矩阵没开%s\n", col ? D_YELLOW : "", col ? D_RESET : "");
    return;
  }
  capability_matrix_init(&matrix);
  if (capability_matrix_build_from_config(&matrix, conf) != 0) {
    fprintf(stderr, "%s无法构建能力矩阵%s\n", col ? D_RED : "", col ? D_RESET : "");
    capability_matrix_free(&matrix);
    return;
  }
  for (i = 0; i < matrix.count; i++) if (shell_cap_matches(&matrix.rows[i], filter)) matched++;
  pages = matched > 0 ? (matched + SHELL_PAGE_SIZE - 1) / SHELL_PAGE_SIZE : 1;
  if (page < 1) page = 1;
  if (page > pages) page = pages;
  start = (page - 1) * SHELL_PAGE_SIZE;
  {
    char title[320];
    if (filter && filter[0])
      snprintf(title, sizeof(title), "Capability Matrix — %s · 第 %d/%d 页（%d 条）", filter, page, pages, matched);
    else snprintf(title, sizeof(title), "Capability Matrix · 第 %d/%d 页（%d 条）", page, pages, matched);
    shell_table_title(title, col);
  }
  shell_table_rule(widths, 4);
  shell_table_cells(headers, widths, 4, col, 1);
  shell_table_rule(widths, 4);
  for (i = 0; i < matrix.count; i++) {
    const cap_row_t *row = &matrix.rows[i];
    char name[96], brief[160];
    const char *cells[4];
    if (!shell_cap_matches(row, filter)) continue;
    if (seen++ < start) continue;
    if (shown >= SHELL_PAGE_SIZE) break;
    shell_brief_text(row->name, name, sizeof(name), widths[0]);
    shell_brief_text(row->description, brief, sizeof(brief), widths[3]);
    cells[0] = name;
    cells[1] = shell_cap_source(row->source);
    cells[2] = shell_cap_effect(row->effect);
    cells[3] = brief;
    shell_table_cells(cells, widths, 4, col, 0);
    shown++;
  }
  shell_table_rule(widths, 4);
  if (!matched) {
    fprintf(stderr, "没有匹配 '%s' 的能力；不带过滤查看完整矩阵。\n", filter ? filter : "");
  } else {
    fprintf(stderr, "第 %d/%d 页 · 每页 %d 条 · 共 %d 条", page, pages, SHELL_PAGE_SIZE, matched);
    if (page < pages) {
      if (filter && filter[0]) fprintf(stderr, " · 下一页: commands %s %d\n", filter, page + 1);
      else fprintf(stderr, " · 下一页: commands %d\n", page + 1);
    } else fputc('\n', stderr);
  }
  capability_matrix_free(&matrix);
}

static void shell_print_dags(const agent_config_t *conf, int col, const char *filter, int page) {
  int i, matched = 0, seen = 0, shown = 0, pages, start;
  static const int widths[] = {24, 42};
  static const char *headers[] = {"DAG", "说明"};
  if (!conf || conf->dag_count <= 0) {
    fprintf(stderr, "%s没有已加载的 DAG%s\n", col ? D_YELLOW : "", col ? D_RESET : "");
    return;
  }
  for (i = 0; i < conf->dag_count; i++) {
    const char *name = conf->dags[i].name ? conf->dags[i].name : "";
    const char *desc = conf->dags[i].description ? conf->dags[i].description : "";
    if (!filter || !filter[0] || shell_contains_ci(name, filter) || shell_contains_ci(desc, filter)) matched++;
  }
  pages = matched > 0 ? (matched + SHELL_PAGE_SIZE - 1) / SHELL_PAGE_SIZE : 1;
  if (page < 1) page = 1;
  if (page > pages) page = pages;
  start = (page - 1) * SHELL_PAGE_SIZE;
  {
    char title[320];
    if (filter && filter[0])
      snprintf(title, sizeof(title), "DAG catalog — %s · 第 %d/%d 页（%d 条）", filter, page, pages, matched);
    else snprintf(title, sizeof(title), "DAG catalog · 第 %d/%d 页（%d 条）", page, pages, matched);
    shell_table_title(title, col);
  }
  shell_table_rule(widths, 2);
  shell_table_cells(headers, widths, 2, col, 1);
  shell_table_rule(widths, 2);
  for (i = 0; i < conf->dag_count; i++) {
    const char *name_value = conf->dags[i].name ? conf->dags[i].name : "";
    const char *desc = conf->dags[i].description ? conf->dags[i].description : "";
    char name[96], brief[160];
    const char *cells[2];
    if (filter && filter[0] && !shell_contains_ci(name_value, filter) && !shell_contains_ci(desc, filter)) continue;
    if (seen++ < start) continue;
    if (shown >= SHELL_PAGE_SIZE) break;
    shell_brief_text(name_value, name, sizeof(name), widths[0]);
    shell_brief_text(desc, brief, sizeof(brief), widths[1]);
    cells[0] = name;
    cells[1] = brief;
    shell_table_cells(cells, widths, 2, col, 0);
    shown++;
  }
  shell_table_rule(widths, 2);
  if (!matched) {
    fprintf(stderr, "没有匹配 '%s' 的 DAG；不带过滤查看完整 catalog。\n", filter ? filter : "");
  } else {
    fprintf(stderr, "第 %d/%d 页 · 每页 %d 条 · 共 %d 条", page, pages, SHELL_PAGE_SIZE, matched);
    if (page < pages) {
      if (filter && filter[0]) fprintf(stderr, " · 下一页: dags %s %d\n", filter, page + 1);
      else fprintf(stderr, " · 下一页: dags %d\n", page + 1);
    } else fputc('\n', stderr);
  }
}

static int shell_append_available(capability_matrix_t *matrix, const char *const *names, int count,
                                  char *out, size_t cap) {
  int i, added = 0;
  size_t used = strlen(out);
  for (i = 0; i < count; i++) {
    size_t n;
    if (!capability_matrix_find(matrix, names[i])) continue;
    n = strlen(names[i]);
    if (used + n + (added ? 2 : 0) + 1 >= cap) break;
    if (added) { memcpy(out + used, ", ", 2); used += 2; }
    memcpy(out + used, names[i], n);
    used += n;
    out[used] = '\0';
    added++;
  }
  return added;
}

static void shell_print_help_index(int col) {
  static const int common_widths[] = {22, 48};
  static const char *common_headers[] = {"常用命令", "说明"};
  static const char *common[][2] = {
      {"ls · cd · pwd", "查看目录与切换位置"},
      {"cat · head · tail", "读取文件内容"},
      {"mkdir · touch", "创建目录与空文件"},
      {"commands [过滤] [页]", "完整能力矩阵，每页 10 条"},
      {"dags [过滤] [页]", "完整 DAG catalog，每页 10 条"},
      {"cap NAME [JSON]", "直调能力，仍走 Policy / 审批 / 沙箱"},
      {"build · test", "交给 Neo 选择构建或测试能力 / DAG"},
      {"help <主题>", "查看下一级帮助，如 help matrix"},
      {"!命令", "直接交给 /bin/sh"},
      {"其它输入", "交给 Neo 选择能力或 DAG"},
  };
  static const char *common_colors[] = {D_CYAN, D_CYAN, D_CYAN, D_GREEN, D_MAGENTA,
                                        D_YELLOW, D_GREEN, D_BLUE, D_WHITE, D_GREEN};
  static const int topic_widths[] = {16, 58};
  static const char *topic_headers[] = {"help 主题", "查看内容"};
  static const char *topics[][2] = {
      {"help shell", "本地 Shell 分类与快捷键"},
      {"help matrix", "Capability Matrix 与常用能力"},
      {"help dag", "DAG catalog 与研发流程"},
      {"help project", "敏捷项目结构与 project_* 能力"},
      {"help ai", "build / test / 自然语言的路由"},
  };
  static const char *topic_colors[] = {D_GREEN, D_CYAN, D_MAGENTA, D_YELLOW, D_BLUE};
  int i;
  shell_table_title("Neo AI Shell — help", col);
  shell_table_rule(common_widths, 2);
  shell_table_cells(common_headers, common_widths, 2, col, 1);
  shell_table_rule(common_widths, 2);
  for (i = 0; i < 10; i++) shell_table_cells_key(common[i], common_widths, 2, col, common_colors[i]);
  shell_table_rule(common_widths, 2);
  shell_table_title("下一级帮助", col);
  shell_table_rule(topic_widths, 2);
  shell_table_cells(topic_headers, topic_widths, 2, col, 1);
  shell_table_rule(topic_widths, 2);
  for (i = 0; i < 5; i++) shell_table_cells_key(topics[i], topic_widths, 2, col, topic_colors[i]);
  shell_table_rule(topic_widths, 2);
  fputs("展开全部: help all\n", stderr);
}

static void shell_print_help_shell(int col) {
  static const int widths[] = {22, 48};
  static const char *headers[] = {"命令", "说明"};
  static const char *rows[][2] = {
      {"帮助", "help / type / commands [过滤] [页] / dags [过滤] [页]"},
      {"目录", "ls / cd / pwd / pushd / popd / dirs"},
      {"路径", "basename / dirname / realpath"},
      {"读取", "echo / cat / head / tail / wc"},
      {"创建", "mkdir / touch"},
      {"时间与主机", "date / cal / whoami / id / hostname / uptime / sys"},
      {"环境", "env / export / unset / printenv / alias / unalias"},
      {"会话", "history / clear / exit"},
      {"直调能力", "cap NAME [JSON]（Policy / 审批）"},
      {"Shell / AI", "!命令 → /bin/sh；其它 → Neo 选择能力或 DAG"},
  };
  int i;
  shell_table_title("Neo AI Shell — 本地内建与路由", col);
  shell_table_rule(widths, 2);
  shell_table_cells(headers, widths, 2, col, 1);
  shell_table_rule(widths, 2);
  for (i = 0; i < 10; i++) {
    char command[96], description[256];
    const char *cells[2];
    shell_brief_text(rows[i][0], command, sizeof(command), widths[0]);
    shell_brief_text(rows[i][1], description, sizeof(description), widths[1]);
    cells[0] = command;
    cells[1] = description;
    shell_table_cells(cells, widths, 2, col, 0);
  }
  shell_table_rule(widths, 2);
  if (col)
    fprintf(stderr, "%s上下方向键%s 翻历史。%sTab%s 补全。%sCtrl-U%s 清行，%sCtrl-L%s 清屏，%sCtrl-C%s 取消本行。\n",
            D_YELLOW, D_RESET, D_YELLOW, D_RESET, D_YELLOW, D_RESET, D_YELLOW, D_RESET, D_YELLOW, D_RESET);
  else
    fputs("上下方向键  翻历史。Tab 补全。Ctrl-U 清行，Ctrl-L 清屏，Ctrl-C 取消本行。\n", stderr);
}

static void shell_print_help_matrix(const agent_config_t *conf, int col) {
  capability_matrix_t matrix;
  int i, builtins = 0, commands = 0, mcp = 0;
  int reads = 0, writes = 0, execs = 0, networks = 0;
  if (!conf || !conf->tools.enabled) {
    fprintf(stderr, "%sCapability Matrix: disabled%s\n", col ? D_YELLOW : "", col ? D_RESET : "");
    return;
  }
  capability_matrix_init(&matrix);
  if (capability_matrix_build_from_config(&matrix, conf) != 0) {
    fprintf(stderr, "%sCapability Matrix: unavailable%s\n", col ? D_RED : "", col ? D_RESET : "");
    capability_matrix_free(&matrix);
    return;
  }
  for (i = 0; i < matrix.count; i++) {
    const cap_row_t *row = &matrix.rows[i];
    if (row->source == CAP_SRC_BUILTIN) builtins++;
    else if (row->source == CAP_SRC_COMMAND) commands++;
    else if (row->source == CAP_SRC_MCP) mcp++;
    if (row->effect == CAP_EFFECT_READ) reads++;
    else if (row->effect == CAP_EFFECT_WRITE) writes++;
    else if (row->effect == CAP_EFFECT_NETWORK) networks++;
    else execs++;
  }
  {
    static const int widths[] = {16, 58};
    static const char *headers[] = {"项目", "状态 / 入口"};
    char total[96], sources[128], effects[128];
    snprintf(total, sizeof(total), "%d enabled", matrix.count);
    snprintf(sources, sizeof(sources), "%d builtin, %d command, %d MCP", builtins, commands, mcp);
    snprintf(effects, sizeof(effects), "%d read, %d write, %d exec, %d network", reads, writes, execs, networks);
    shell_table_title("Capability Matrix 概览", col);
    shell_table_rule(widths, 2);
    shell_table_cells(headers, widths, 2, col, 1);
    shell_table_rule(widths, 2);
    {
      const char *rows[][2] = {
          {"总计", total}, {"来源", sources}, {"Effect", effects},
          {"完整矩阵", "commands [过滤] [页码]（每页 10 条）"},
          {"直接调用", "cap <能力名> [JSON参数]"},
      };
      size_t r;
      for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        char value[256];
        const char *cells[2];
        shell_brief_text(rows[r][1], value, sizeof(value), widths[1]);
        cells[0] = rows[r][0];
        cells[1] = value;
        shell_table_cells(cells, widths, 2, col, 0);
      }
    }
    shell_table_rule(widths, 2);
    {
      static const char *files[] = {"read_file", "write_file", "edit_file", "apply_patch", "delete_file"};
      static const char *search[] = {"list_dir", "grep", "glob", "outline", "find_symbol", "find_references"};
      static const char *project[] = {"project_list", "project_read", "project_write"};
      static const char *git[] = {"git_status_short", "git_diff_stat", "git_log_five", "git_diff"};
      static const char *build[] = {"run_make", "run_pytest", "cc_build_run"};
      static const char *network[] = {"web_search", "web_fetch", "http_get"};
      static const int group_widths[] = {14, 60};
      static const char *group_headers[] = {"类别", "常用能力"};
      char values[7][512];
      int present[7];
      memset(values, 0, sizeof(values));
      present[0] = shell_append_available(&matrix, files, 5, values[0], sizeof(values[0]));
      present[1] = shell_append_available(&matrix, search, 6, values[1], sizeof(values[1]));
      present[2] = shell_append_available(&matrix, project, 3, values[2], sizeof(values[2]));
      present[3] = shell_append_available(&matrix, git, 4, values[3], sizeof(values[3]));
      present[4] = shell_append_available(&matrix, build, 3, values[4], sizeof(values[4]));
      present[5] = shell_append_available(&matrix, network, 3, values[5], sizeof(values[5]));
      present[6] = shell_append_available(&matrix, (const char *const[]){"memory_add"}, 1, values[6], sizeof(values[6]));
      shell_table_title("常用能力入口（完整矩阵用 commands）", col);
      shell_table_rule(group_widths, 2);
      shell_table_cells(group_headers, group_widths, 2, col, 1);
      shell_table_rule(group_widths, 2);
      {
        static const char *labels[] = {"文件读写", "搜索与目录", "项目材料", "Git", "构建测试", "网络", "记忆"};
        int g;
        for (g = 0; g < 7; g++) {
          char brief[160];
          const char *cells[2];
          if (!present[g]) continue;
          shell_brief_text(values[g], brief, sizeof(brief), group_widths[1]);
          cells[0] = labels[g];
          cells[1] = brief;
          shell_table_cells(cells, group_widths, 2, col, 0);
        }
      }
      shell_table_rule(group_widths, 2);
    }
  }
  capability_matrix_free(&matrix);
}

static void shell_print_help_dag(const agent_config_t *conf, int col) {
  static const int widths[] = {18, 56};
  static const char *headers[] = {"入口", "行为"};
  char total[64], devs[256] = "";
  int i, shown = 0;
  for (i = 0; conf && i < conf->dag_count && shown < 12; i++) {
    const char *name = conf->dags[i].name ? conf->dags[i].name : "";
    if (strncmp(name, "dev_", 4) != 0) continue;
    snprintf(devs + strlen(devs), sizeof(devs) - strlen(devs), "%s%s", shown ? ", " : "", name);
    shown++;
  }
  snprintf(total, sizeof(total), "%d loaded", conf ? conf->dag_count : 0);
  shell_table_title("DAG catalog 帮助", col);
  shell_table_rule(widths, 2);
  shell_table_cells(headers, widths, 2, col, 1);
  shell_table_rule(widths, 2);
  {
    const char *rows[][2] = {
        {"DAG 总数", total}, {"研发 DAG", shown ? devs : "(none)"},
        {"完整 catalog", "dags [过滤] [页码]（每页 10 条）"},
        {"dev_requirements", "需求材料 → requirements/requirements.md"},
        {"dev_design", "需求 → design/design.md + backlog/backlog.md"},
        {"dev_implement", "设计/待办 → 修改源码 + implementation/change-summary.md"},
        {"dev_verify", "make test + diff → testing/test-report.md"},
    };
    size_t r;
    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
      char value[300];
      const char *cells[2];
      shell_brief_text(rows[r][1], value, sizeof(value), widths[1]);
      cells[0] = rows[r][0];
      cells[1] = value;
      shell_table_cells(cells, widths, 2, col, 0);
    }
  }
  shell_table_rule(widths, 2);
}

static void shell_print_help_project(int col) {
  static const int widths[] = {18, 56};
  static const char *headers[] = {"入口", "说明"};
  static const char *rows[][2] = {
      {"默认根目录", "projects/<项目名>/"},
      {"单项目兼容", "project/（需求 / 需求池 / 设计 / src / test）"},
      {"requirements", "用户故事、范围、验收标准"},
      {"design", "方案、接口、风险"},
      {"backlog", "待办任务；兼容 需求池 / requirements_pool"},
      {"implementation", "改动说明；兼容 src / 源码"},
      {"testing", "测试记录；兼容 test / 测试"},
      {"project_list", "列出项目与五类材料目录"},
      {"project_read / write", "按项目、材料类型读写文本，仍受路径沙箱约束"},
      {"项目选择", "NEO_PROJECT、.neo/current_project，或单项目自动选择"},
  };
  int i;
  shell_table_title("敏捷项目材料帮助", col);
  shell_table_rule(widths, 2);
  shell_table_cells(headers, widths, 2, col, 1);
  shell_table_rule(widths, 2);
  for (i = 0; i < 10; i++) {
    char value[300];
    const char *cells[2];
    shell_brief_text(rows[i][1], value, sizeof(value), widths[1]);
    cells[0] = rows[i][0];
    cells[1] = value;
    shell_table_cells(cells, widths, 2, col, 0);
  }
  shell_table_rule(widths, 2);
}

static void shell_print_help_ai(int col) {
  static const int widths[] = {20, 54};
  static const char *headers[] = {"输入 / 入口", "AI Shell 行为"};
  static const char *rows[][2] = {
      {"build", "交给 Neo 选择构建能力或 DAG"},
      {"test", "交给 Neo 选择测试能力或 DAG"},
      {"cap NAME [JSON]", "直接调用矩阵能力；仍走 Policy / 审批 / 沙箱"},
      {"commands [过滤] [页]", "查看完整 Capability Matrix，每页 10 条"},
      {"dags [过滤] [页]", "查看完整 DAG catalog，每页 10 条"},
      {"自然语言任务", "Neo 规划并选择 Capability Matrix 或 DAG"},
      {"help all", "展开全部帮助主题"},
  };
  int i;
  shell_table_title("AI Shell 路由帮助", col);
  shell_table_rule(widths, 2);
  shell_table_cells(headers, widths, 2, col, 1);
  shell_table_rule(widths, 2);
  for (i = 0; i < 7; i++) {
    char value[300];
    const char *cells[2];
    shell_brief_text(rows[i][1], value, sizeof(value), widths[1]);
    cells[0] = rows[i][0];
    cells[1] = value;
    shell_table_cells(cells, widths, 2, col, 0);
  }
  shell_table_rule(widths, 2);
}

static void shell_help_topic(const agent_config_t *conf, const char *topic, int col) {
  char clean[64];
  const char *p = topic ? topic : "";
  size_t n = 0;
  while (*p == ' ' || *p == '\t') p++;
  while (*p && *p != ' ' && *p != '\t' && n + 1 < sizeof(clean)) {
    clean[n++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    p++;
  }
  clean[n] = '\0';
  if (!clean[0] || strcmp(clean, "index") == 0) shell_print_help_index(col);
  else if (strcmp(clean, "shell") == 0 || strcmp(clean, "builtins") == 0) shell_print_help_shell(col);
  else if (strcmp(clean, "matrix") == 0 || strcmp(clean, "cap") == 0 || strcmp(clean, "capabilities") == 0)
    shell_print_help_matrix(conf, col);
  else if (strcmp(clean, "dag") == 0 || strcmp(clean, "dags") == 0) shell_print_help_dag(conf, col);
  else if (strcmp(clean, "project") == 0 || strcmp(clean, "projects") == 0) shell_print_help_project(col);
  else if (strcmp(clean, "ai") == 0 || strcmp(clean, "route") == 0) shell_print_help_ai(col);
  else if (strcmp(clean, "all") == 0) {
    shell_print_help_shell(col);
    shell_print_help_matrix(conf, col);
    shell_print_help_dag(conf, col);
    shell_print_help_project(col);
    shell_print_help_ai(col);
  } else {
    fprintf(stderr, "%s未知帮助主题: %s%s\n", col ? D_RED : "", clean, col ? D_RESET : "");
    fputs("可用主题: shell · matrix · dag · project · ai · all\n", stderr);
  }
}

static int shell_direct_capability(const agent_config_t *conf, const char *rest, int col) {
  char name[160], args[LINE_MAX], root_real[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0, n = 0;
  const char *p = rest;
  int rc;
  if (!conf || !rest) return 1;
  while (*p == ' ' || *p == '\t') p++;
  while (*p && *p != ' ' && *p != '\t' && n + 1 < sizeof(name)) name[n++] = *p++;
  name[n] = '\0';
  if (!name[0]) {
    fputs("用法: cap <能力名> [JSON参数]\n", stderr);
    return 1;
  }
  while (*p == ' ' || *p == '\t') p++;
  snprintf(args, sizeof(args), "%s", *p ? p : "{}");
  if (args[0] != '{' && args[0] != '[') {
    fprintf(stderr, "%scap:%s JSON 参数必须以 { 或 [ 开头\n", col ? D_RED : "", col ? D_RESET : "");
    return 1;
  }
  if (!conf->tools.root || !realpath(conf->tools.root, root_real)) {
    if (!getcwd(root_real, sizeof(root_real))) snprintf(root_real, sizeof(root_real), ".");
  }
  rc = neo_dispatch_tool(conf, root_real, name, args, &out, &out_len, 0);
  if (out && out_len) {
    fwrite(out, 1, out_len, stdout);
    if (out[out_len - 1] != '\n') fputc('\n', stdout);
    fflush(stdout);
  } else if (rc != 0) {
    fprintf(stderr, "%scap %s failed%s\n", col ? D_RED : "", name, col ? D_RESET : "");
  }
  free(out);
  return 1;
}

static int shell_builtin(const agent_config_t *conf, const char *line) {
  int col;
  const char *rest = NULL;
  if (!getenv("NEO_SHELL") || !getenv("NEO_SHELL")[0] || !line) return 0;
  col = daemon_term_color();
  if (strcmp(line, "?") == 0 || shell_cmd_is(line, "help", &rest)) {
    shell_help_topic(conf, rest, col);
    return 1;
  }
  if (shell_cmd_is(line, "cap", &rest)) return shell_direct_capability(conf, rest, col);
  if (strcmp(line, "models") == 0) {
    int i;
    fprintf(stderr, "%s%-14s %-24s %-11s %-5s %-5s%s\n",
            col ? D_BOLD D_CYAN : "", "ALIAS", "MODEL", "DRIVER", "DECL", "LIVE", col ? D_RESET : "");
    if (conf && conf->model_count > 0) {
      for (i = 0; i < conf->model_count; i++) {
        const model_config_t *m = &conf->models[i];
        int from_live = 0;
        int eff = neo_telemetry_effective_tier(conf, m, NULL, &from_live);
        char d_str[8], l_str[8];
        if (m->tier >= 0) snprintf(d_str, sizeof(d_str), "L%d", m->tier);
        else snprintf(d_str, sizeof(d_str), "-");
        if (from_live) snprintf(l_str, sizeof(l_str), "L%d", eff);
        else snprintf(l_str, sizeof(l_str), "-");
        fprintf(stderr, "%-14s %-24.24s %-11s %-5s %-5s\n",
                m->alias ? m->alias : "?", m->name ? m->name : "",
                m->driver.prompt_style ? m->driver.prompt_style : "default", d_str, l_str);
      }
    } else if (conf) {
      int from_live = 0;
      int eff = neo_telemetry_effective_tier(conf, &conf->model, NULL, &from_live);
      fprintf(stderr, "%-14s %-24.24s %-11s %-5s %-5s\n",
              "default", conf->model.name ? conf->model.name : "",
              conf->model.driver.prompt_style ? conf->model.driver.prompt_style : "default",
              conf->model.tier >= 0 ? "set" : "-", from_live ? (eff >= 0 ? "live" : "-") : "-");
    }
    return 1;
  }
  if (shell_cmd_is(line, "telemetry", &rest)) {
    int prom = (rest && strstr(rest, "--prom") != NULL);
    int as_json = (rest && (strstr(rest, "-j") != NULL || strstr(rest, "--json") != NULL));
    if (prom) (void)neo_telemetry_print_prometheus(conf, stdout);
    else (void)neo_telemetry_print_summary(conf, stdout, as_json);
    fflush(stdout);
    return 1;
  }
  if (shell_cmd_is(line, "doctor", &rest)) {
    int as_json = (rest && (strstr(rest, "-j") != NULL || strstr(rest, "--json") != NULL));
    (void)neo_govern_doctor(conf, as_json, stdout);
    fflush(stdout);
    return 1;
  }
  if (shell_cmd_is(line, "release", &rest)) {
    const char *tag = (rest && rest[0]) ? rest : "shell";
    (void)neo_govern_emit_release_manifest(conf, tag, NULL, stdout);
    fflush(stdout);
    return 1;
  }
  if (shell_cmd_is(line, "verify", &rest)) {
    if (!rest || !rest[0]) {
      fputs("用法: verify <提案文件路径>\n", stderr);
      return 1;
    }
    (void)neo_govern_verify_proposal(conf, rest, 0, stdout);
    fflush(stdout);
    return 1;
  }
  if (shell_cmd_is(line, "bench", &rest)) {
    int ref_only = (rest && strstr(rest, "--ref-only") != NULL);
    int all = (rest && strstr(rest, "--all") != NULL);
    int tune = (rest && strstr(rest, "--tune-driver") != NULL);
    int no_cache = (rest && strstr(rest, "--no-cache") != NULL);
    if (ref_only) (void)neo_bench_print_reference(stdout, 0);
    else if (tune) (void)neo_bench_tune_driver(conf, 1, 0, stdout);
    else if (all) (void)neo_bench_run_all(conf, 1, !no_cache, 0, stdout);
    else (void)neo_bench_run(conf, 1, !no_cache, 0, stdout);
    fflush(stdout);
    return 1;
  }
  if (shell_cmd_is(line, "echo", &rest)) {
    int nl = 1;
    if (rest && strncmp(rest, "-n", 2) == 0 && (rest[2] == '\0' || rest[2] == ' ')) {
      nl = 0;
      rest += 2;
      while (*rest == ' ') rest++;
    }
    if (col) fputs(D_WHITE, stderr);
    fputs(rest ? rest : "", stderr);
    if (col) fputs(D_RESET, stderr);
    if (nl) fputc('\n', stderr);
    return 1;
  }
  if (strcmp(line, "env") == 0 || strcmp(line, "export") == 0) {
#if defined(__linux__) || defined(__APPLE__)
    extern char **environ;
    char **e;
    for (e = environ; e && *e; e++) {
      char *eq = strchr(*e, '=');
      if (!eq) continue;
      if (col) {
        fwrite(*e, 1, (size_t)(eq - *e), stderr);
        fputs(D_DIM, stderr);
        fputc('=', stderr);
        fputs(D_RESET D_GREEN, stderr);
        fputs(eq + 1, stderr);
        fputs(D_RESET "\n", stderr);
      } else {
        fprintf(stderr, "%s\n", *e);
      }
    }
#endif
    return 1;
  }
  if (shell_cmd_is(line, "export", &rest)) {
    char name[128];
    const char *eq = rest ? strchr(rest, '=') : NULL;
    if (!eq || eq == rest || (size_t)(eq - rest) >= sizeof(name)) {
      fprintf(stderr, "%sexport:%s 用法 export 名字=值\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    memcpy(name, rest, (size_t)(eq - rest));
    name[eq - rest] = '\0';
#if defined(__linux__) || defined(__APPLE__)
    setenv(name, eq + 1, 1);
#endif
    return 1;
  }
  if (shell_cmd_is(line, "unset", &rest) || shell_cmd_is(line, "printenv", &rest)) {
    int is_unset = strncmp(line, "unset", 5) == 0;
    if (!rest || !rest[0] || strchr(rest, '=')) {
      fprintf(stderr, "%s缺名字%s\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
#if defined(__linux__) || defined(__APPLE__)
    if (is_unset) unsetenv(rest);
    else {
      const char *v = getenv(rest);
      if (col && v) fprintf(stderr, "%s%s%s\n", D_GREEN, v, D_RESET);
      else fprintf(stderr, "%s\n", v ? v : "");
    }
#else
    (void)is_unset;
#endif
    return 1;
  }
  if (shell_cmd_is(line, "alias", &rest)) return shell_alias_cmd(rest, col);
  if (shell_cmd_is(line, "unalias", &rest)) return shell_unalias(rest, col);
  if (shell_cmd_is(line, "type", &rest) || shell_cmd_is(line, "which", &rest)) {
    if (!rest || !rest[0]) {
      fprintf(stderr, "%s缺名字%s\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    if (shell_is_builtin_name(rest))
      fprintf(stderr, "%s%s%s  %s内建%s\n", col ? D_BOLD D_CYAN : "", rest, col ? D_RESET : "",
              col ? D_GREEN : "", col ? D_RESET : "");
    else
      fprintf(stderr, "%s%s%s  %s交给 Neo%s\n", col ? D_WHITE : "", rest, col ? D_RESET : "",
              col ? D_DIM : "", col ? D_RESET : "");
    return 1;
  }
#if defined(__linux__) || defined(__APPLE__)
  if (shell_cmd_is(line, "ls", &rest)) return shell_ls(rest, col);
  if (shell_cmd_is(line, "cd", &rest)) return shell_cd(rest);
  if (shell_cmd_is(line, "pushd", &rest)) {
    char now[512];
    if (!getcwd(now, sizeof(now))) snprintf(now, sizeof(now), ".");
    if (!rest || !rest[0]) {
      if (shell_dirstack_n < 1 || chdir(shell_dirstack[shell_dirstack_n - 1]) != 0) {
        fprintf(stderr, "%spushd:%s 栈是空的\n", col ? D_RED : "", col ? D_RESET : "");
        return 1;
      }
      free(shell_dirstack[shell_dirstack_n - 1]);
      shell_dirstack[shell_dirstack_n - 1] = strdup(now);
    } else {
      char path[1024];
      shell_expand_user(rest, path, sizeof(path));
      if (chdir(path) != 0) {
        fprintf(stderr, "%spushd:%s 没有这个目录\n", col ? D_RED : "", col ? D_RESET : "");
        return 1;
      }
      if (shell_dirstack_n == SHELL_DIRSTACK) {
        free(shell_dirstack[0]);
        memmove(shell_dirstack, shell_dirstack + 1, (size_t)(SHELL_DIRSTACK - 1) * sizeof(char *));
        shell_dirstack_n--;
      }
      shell_dirstack[shell_dirstack_n++] = strdup(now);
    }
    shell_print_dirs(col);
    return 1;
  }
  if (strcmp(line, "popd") == 0) {
    if (shell_dirstack_n < 1) {
      fprintf(stderr, "%spopd:%s 栈是空的\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_dirstack_n--;
    if (chdir(shell_dirstack[shell_dirstack_n]) != 0)
      fprintf(stderr, "%spopd:%s 回不去了\n", col ? D_RED : "", col ? D_RESET : "");
    free(shell_dirstack[shell_dirstack_n]);
    shell_print_dirs(col);
    return 1;
  }
  if (strcmp(line, "dirs") == 0) {
    shell_print_dirs(col);
    return 1;
  }
  if (shell_cmd_is(line, "cat", &rest)) return shell_show_file(rest, col, 0, 0);
  if (shell_cmd_is(line, "head", &rest)) {
    const char *path = rest;
    int n = shell_parse_n(rest, 10, &path);
    return shell_show_file(path, col, 1, n);
  }
  if (shell_cmd_is(line, "tail", &rest)) {
    const char *path = rest;
    int n = shell_parse_n(rest, 10, &path);
    return shell_show_file(path, col, 2, n);
  }
  if (shell_cmd_is(line, "mkdir", &rest)) {
    char path[1024];
    if (!rest || !rest[0]) {
      fprintf(stderr, "%smkdir:%s 缺路径\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_expand_user(rest, path, sizeof(path));
    if (mkdir(path, 0755) != 0)
      fprintf(stderr, "%smkdir:%s 建不了 %s\n", col ? D_RED : "", col ? D_RESET : "", path);
    return 1;
  }
  if (shell_cmd_is(line, "touch", &rest)) {
    char path[1024];
    FILE *f;
    if (!rest || !rest[0]) {
      fprintf(stderr, "%stouch:%s 缺路径\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_expand_user(rest, path, sizeof(path));
    f = fopen(path, "a");
    if (!f) fprintf(stderr, "%stouch:%s 建不了 %s\n", col ? D_RED : "", col ? D_RESET : "", path);
    else fclose(f);
    return 1;
  }
  if (shell_cmd_is(line, "basename", &rest) || shell_cmd_is(line, "dirname", &rest)) {
    char path[1024];
    char *sl;
    int base = strncmp(line, "basename", 8) == 0;
    if (!rest || !rest[0]) {
      fprintf(stderr, "%s缺路径%s\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_expand_user(rest, path, sizeof(path));
    sl = strrchr(path, '/');
    if (base) {
      const char *s = (sl && sl[1]) ? sl + 1 : path;
      fprintf(stderr, "%s%s%s\n", col ? D_CYAN : "", s, col ? D_RESET : "");
    } else if (!sl) {
      fprintf(stderr, "%s.%s\n", col ? D_CYAN : "", col ? D_RESET : "");
    } else if (sl == path) {
      fprintf(stderr, "%s/%s\n", col ? D_CYAN : "", col ? D_RESET : "");
    } else {
      *sl = '\0';
      fprintf(stderr, "%s%s%s\n", col ? D_CYAN : "", path, col ? D_RESET : "");
    }
    return 1;
  }
  if (shell_cmd_is(line, "realpath", &rest)) {
    char path[1024];
    char *rp;
    if (!rest || !rest[0]) {
      fprintf(stderr, "%s缺路径%s\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_expand_user(rest, path, sizeof(path));
    rp = realpath(path, NULL);
    if (!rp) fprintf(stderr, "%srealpath:%s 没有 %s\n", col ? D_RED : "", col ? D_RESET : "", path);
    else {
      fprintf(stderr, "%s%s%s\n", col ? D_BOLD D_GREEN : "", rp, col ? D_RESET : "");
      free(rp);
    }
    return 1;
  }
  if (shell_cmd_is(line, "wc", &rest)) {
    char path[1024];
    FILE *f;
    unsigned long lines = 0, words = 0, bytes = 0;
    int c, inw = 0;
    if (!rest || !rest[0]) {
      fprintf(stderr, "%swc:%s 缺文件\n", col ? D_RED : "", col ? D_RESET : "");
      return 1;
    }
    shell_expand_user(rest, path, sizeof(path));
    f = fopen(path, "rb");
    if (!f) {
      fprintf(stderr, "%swc:%s 打不开 %s\n", col ? D_RED : "", col ? D_RESET : "", path);
      return 1;
    }
    while ((c = fgetc(f)) != EOF) {
      bytes++;
      if (c == '\n') lines++;
      if (c == ' ' || c == '\n' || c == '\t' || c == '\r') inw = 0;
      else if (!inw) {
        inw = 1;
        words++;
      }
    }
    fclose(f);
    if (col)
      fprintf(stderr, "%s%lu%s 行  %s%lu%s 词  %s%lu%s 字节  %s%s%s\n", D_YELLOW, lines, D_RESET, D_CYAN,
              words, D_RESET, D_GREEN, bytes, D_RESET, D_DIM, path, D_RESET);
    else
      fprintf(stderr, "%lu 行  %lu 词  %lu 字节  %s\n", lines, words, bytes, path);
    return 1;
  }
  if (strcmp(line, "hostname") == 0) {
    struct utsname un;
    if (uname(&un) == 0)
      fprintf(stderr, "%s%s%s\n", col ? D_BOLD D_CYAN : "", un.nodename, col ? D_RESET : "");
    return 1;
  }
  if (strcmp(line, "uptime") == 0) {
    double loadv[3];
    if (getloadavg(loadv, 3) == 3) {
      if (col)
        fprintf(stderr, "load  %s%.2f %.2f %.2f%s\n", D_YELLOW, loadv[0], loadv[1], loadv[2], D_RESET);
      else
        fprintf(stderr, "load  %.2f %.2f %.2f\n", loadv[0], loadv[1], loadv[2]);
    }
#if defined(__APPLE__)
    {
      struct timeval boot;
      size_t sz = sizeof(boot);
      if (sysctlbyname("kern.boottime", &boot, &sz, NULL, 0) == 0) {
        long up = (long)(time(NULL) - boot.tv_sec);
        if (up < 0) up = 0;
        if (col)
          fprintf(stderr, "up    %s%ldd %ldh %ldm%s\n", D_GREEN, up / 86400, (up % 86400) / 3600,
                  (up % 3600) / 60, D_RESET);
        else
          fprintf(stderr, "up    %ldd %ldh %ldm\n", up / 86400, (up % 86400) / 3600, (up % 3600) / 60);
      }
    }
#endif
    return 1;
  }
  if (strcmp(line, "id") == 0) {
    struct passwd *pw = getpwuid(getuid());
    if (col)
      fprintf(stderr, "user  %s%s%s\nuid   %s%u%s\ngid   %s%u%s\n", D_MAGENTA, pw && pw->pw_name ? pw->pw_name : "?",
              D_RESET, D_YELLOW, (unsigned)getuid(), D_RESET, D_YELLOW, (unsigned)getgid(), D_RESET);
    else
      fprintf(stderr, "user  %s\nuid   %u\ngid   %u\n", pw && pw->pw_name ? pw->pw_name : "?", (unsigned)getuid(),
              (unsigned)getgid());
    return 1;
  }
  if (strcmp(line, "cal") == 0) {
    time_t now = time(NULL);
    struct tm tm, first;
    int y, m, today, wday, dim, d, i;
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    localtime_r(&now, &tm);
    y = tm.tm_year + 1900;
    m = tm.tm_mon;
    today = tm.tm_mday;
    first = tm;
    first.tm_mday = 1;
    mktime(&first);
    wday = first.tm_wday;
    dim = mdays[m];
    if (m == 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) dim = 29;
    if (col) fprintf(stderr, "%s%04d-%02d%s\n%sSu Mo Tu We Th Fr Sa%s\n", D_BOLD D_CYAN, y, m + 1, D_RESET, D_DIM, D_RESET);
    else fprintf(stderr, "%04d-%02d\nSu Mo Tu We Th Fr Sa\n", y, m + 1);
    for (i = 0; i < wday; i++) fputs("   ", stderr);
    for (d = 1; d <= dim; d++) {
      int mark = col && d == today;
      if (mark) fprintf(stderr, "%s%2d%s", D_BOLD D_YELLOW, d, D_RESET);
      else fprintf(stderr, "%2d", d);
      if ((wday + d) % 7 == 0 || d == dim) fputc('\n', stderr);
      else fputc(' ', stderr);
    }
    return 1;
  }
#endif
  if (strcmp(line, "pwd") == 0) {
#if defined(__linux__) || defined(__APPLE__)
    char cwd[512];
    if (getcwd(cwd, sizeof(cwd)))
      fprintf(stderr, "%s%s%s\n", col ? D_BOLD D_GREEN : "", cwd, col ? D_RESET : "");
    else
      fprintf(stderr, ".\n");
#else
    fprintf(stderr, ".\n");
#endif
    return 1;
  }
  if (strcmp(line, "date") == 0) {
    time_t now = time(NULL);
    struct tm tm;
    char buf[64];
#if defined(__linux__) || defined(__APPLE__)
    localtime_r(&now, &tm);
#else
    tm = *localtime(&now);
#endif
    if (strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm) == 0) buf[0] = '\0';
    fprintf(stderr, "%s%s%s\n", col ? D_BOLD D_YELLOW : "", buf, col ? D_RESET : "");
    return 1;
  }
  if (strcmp(line, "whoami") == 0) {
    const char *u = getenv("USER");
    if (!u || !u[0]) u = getenv("LOGNAME");
    fprintf(stderr, "%s%s%s\n", col ? D_BOLD D_MAGENTA : "", u && u[0] ? u : "?", col ? D_RESET : "");
    return 1;
  }
  if (strcmp(line, "sys") == 0) {
#if defined(__linux__) || defined(__APPLE__)
    struct utsname un;
    char cwd[512];
    const char *u = getenv("USER");
    if (uname(&un) == 0) {
      shell_row(col, D_CYAN, "host", un.nodename);
      {
        char os[160];
        snprintf(os, sizeof(os), "%s %s", un.sysname, un.release);
        shell_row(col, D_CYAN, "os", os);
      }
    }
    shell_row(col, D_CYAN, "user", u && u[0] ? u : "?");
    if (getcwd(cwd, sizeof(cwd))) shell_row(col, D_CYAN, "cwd", cwd);
#else
    fprintf(stderr, "sys: 这个平台没有 uname\n");
#endif
    return 1;
  }
  if (shell_cmd_is(line, "commands", &rest)) {
    char filter[256];
    int page;
    while (rest && (*rest == ' ' || *rest == '\t')) rest++;
    shell_parse_filter_page(rest, filter, sizeof(filter), &page);
    shell_print_commands(conf, col, filter[0] ? filter : NULL, page);
    return 1;
  }
  if (shell_cmd_is(line, "dags", &rest)) {
    char filter[256];
    int page;
    while (rest && (*rest == ' ' || *rest == '\t')) rest++;
    shell_parse_filter_page(rest, filter, sizeof(filter), &page);
    shell_print_dags(conf, col, filter[0] ? filter : NULL, page);
    return 1;
  }
  if (strcmp(line, "history") == 0) {
    int i;
    for (i = 0; i < shell_hist_n; i++) {
      if (col)
        fprintf(stderr, "%s%4d%s  %s%s%s\n", D_YELLOW, i + 1, D_RESET, D_CYAN, shell_hist[i], D_RESET);
      else fprintf(stderr, "%4d  %s\n", i + 1, shell_hist[i]);
    }
    return 1;
  }
  if (strcmp(line, "clear") == 0) {
    fputs("\033[2J\033[H", stderr);
    fflush(stderr);
    return 1;
  }
  return 0;
}

static int utf8_cols(const char *s, int n) {
  wchar_t wc;
  mbstate_t st;
  int w;
  memset(&st, 0, sizeof(st));
  if (mbrtowc(&wc, s, (size_t)n, &st) > 0) {
    w = wcwidth(wc);
    if (w > 0) return w;
  }
  return 1;
}

#if defined(__linux__) || defined(__APPLE__)
/* Tab：第一个词补内建和别名，后面的词补文件名。多个匹配先补公共前缀，再列出。 */
static void shell_complete(char *buf, size_t cap, size_t *lenp) {
  static const char *names[] = {"help",     "ls",      "cd",       "pwd",      "pushd",   "popd",
                                "dirs",     "echo",    "cat",      "head",     "tail",    "mkdir",
                                "touch",    "basename","dirname",  "realpath", "wc",      "date",
                                "cal",      "whoami",  "id",       "hostname", "uptime",  "sys",
                                "env",      "export",  "unset",    "printenv", "alias",   "unalias",
                                "type",     "which",   "commands", "dags",     "history", "clear",
                                "exit",     "quit",    "cap"};
  size_t len = *lenp;
  size_t start = len;
  size_t tlen;
  char token[768];
  char *hits[80];
  int nh = 0, i, j, first = 1;
  size_t common;
  if (!buf || cap < 2) return;
  while (start > 0 && buf[start - 1] != ' ' && buf[start - 1] != '\t') start--;
  for (i = 0; i < (int)start; i++) {
    if (buf[i] != ' ' && buf[i] != '\t') {
      first = 0;
      break;
    }
  }
  tlen = len - start;
  if (tlen >= sizeof(token)) {
    fputc('\a', stderr);
    return;
  }
  memcpy(token, buf + start, tlen);
  token[tlen] = '\0';
  if (first) {
    for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
      if (strncmp(names[i], token, tlen) == 0 && nh < 80) hits[nh++] = strdup(names[i]);
    }
    for (i = 0; i < shell_alias_n && nh < 80; i++) {
      if (shell_alias_name[i] && strncmp(shell_alias_name[i], token, tlen) == 0)
        hits[nh++] = strdup(shell_alias_name[i]);
    }
  } else {
    char dirbuf[768];
    char expanded[1024];
    const char *slash = strrchr(token, '/');
    const char *pre = token;
    const char *dir = ".";
    DIR *d;
    struct dirent *de;
    if (slash) {
      size_t dl = (size_t)(slash - token);
      if (dl >= sizeof(dirbuf)) dl = sizeof(dirbuf) - 1;
      memcpy(dirbuf, token, dl);
      dirbuf[dl] = '\0';
      dir = dirbuf[0] ? dirbuf : "/";
      pre = slash + 1;
    }
    shell_expand_user(dir, expanded, sizeof(expanded));
    d = opendir(expanded);
    if (d) {
      size_t plen = strlen(pre);
      while ((de = readdir(d)) != NULL && nh < 80) {
        char full[1280];
        struct stat st;
        int isdir = 0;
        if (de->d_name[0] == '.' && pre[0] != '.') continue;
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strncmp(de->d_name, pre, plen) != 0) continue;
        snprintf(full, sizeof(full), "%s/%s", expanded, de->d_name);
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) isdir = 1;
        if (slash)
          snprintf(full, sizeof(full), "%.*s%s%s", (int)(slash - token + 1), token, de->d_name,
                   isdir ? "/" : "");
        else
          snprintf(full, sizeof(full), "%s%s", de->d_name, isdir ? "/" : "");
        hits[nh++] = strdup(full);
      }
      closedir(d);
    }
  }
  if (nh == 0) {
    fputc('\a', stderr);
    fflush(stderr);
    return;
  }
  if (nh > 1) qsort(hits, (size_t)nh, sizeof(char *), shell_name_cmp);
  common = strlen(hits[0]);
  for (i = 1; i < nh; i++) {
    size_t k = 0;
    while (k < common && hits[i][k] && hits[0][k] == hits[i][k]) k++;
    common = k;
  }
  if (common > tlen || nh == 1) {
    char repl[768];
    size_t ncopy = nh == 1 ? strlen(hits[0]) : common;
    int add_sp = 0;
    if (ncopy >= sizeof(repl)) ncopy = sizeof(repl) - 1;
    memcpy(repl, hits[0], ncopy);
    repl[ncopy] = '\0';
    if (nh == 1 && first && repl[0] && repl[strlen(repl) - 1] != '/') add_sp = 1;
    if (start + ncopy + (size_t)add_sp + 1 < cap) {
      memcpy(buf + start, repl, ncopy);
      if (add_sp) buf[start + ncopy++] = ' ';
      buf[start + ncopy] = '\0';
      *lenp = start + ncopy;
    }
  }
  if (nh > 1 && common == tlen) {
    fputc('\n', stderr);
    for (i = 0; i < nh; i++) {
      int dir = hits[i] && hits[i][0] && hits[i][strlen(hits[i]) - 1] == '/';
      if (daemon_term_color())
        fprintf(stderr, "%s%-20s%s", dir ? D_CYAN : D_GREEN, hits[i], D_RESET);
      else
        fprintf(stderr, "%-20s", hits[i]);
      if ((i + 1) % 4 == 0 || i + 1 == nh) fputc('\n', stderr);
    }
  }
  for (j = 0; j < nh; j++) free(hits[j]);
  fflush(stderr);
}

static int shell_read_line(char *buf, size_t cap) {
  struct termios saved, raw;
  size_t len = 0;
  int browse = -1;
  if (cap < 2) return -1;
  if (tcgetattr(STDIN_FILENO, &saved) != 0) return -1;
  raw = saved;
  raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO | IEXTEN);
  raw.c_iflag &= (tcflag_t) ~(IXON | ICRNL | ISTRIP);
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return -1;
  shell_cursor_blink(0);
  srand((unsigned)time(NULL) ^ (unsigned)getpid());
  buf[0] = '\0';
  {
    int phase = 0;
    int base_r = 80, base_g = 180, base_b = 255, bold = 1;
    for (;;) {
      fd_set fds;
      struct timeval tv;
      int sel;
      unsigned char ch;
      ssize_t n;
      double breath;
      int r, g, b;
      FD_ZERO(&fds);
      FD_SET(STDIN_FILENO, &fds);
      tv.tv_sec = 0;
      tv.tv_usec = 40000;
      sel = select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv);
      breath = 0.15 + 0.85 * (0.5 + 0.5 * sin(phase * 3.14159265 / 24.0));
      r = (int)(base_r * breath);
      g = (int)(base_g * breath);
      b = (int)(base_b * breath);
      if (daemon_term_color()) {
        /* 亮起来是宽方块，暗下去收成细条，颜色和粗细一起变。 */
        if (breath > 0.55)
          fprintf(stderr, "\033[%dm\033[48;2;%d;%d;%dm \033[0m\b", bold ? 1 : 2, r, g, b);
        else
          fprintf(stderr, "\033[%dm\033[38;2;%d;%d;%dm│\033[0m\b", bold ? 1 : 2, r, g, b);
      }
      fflush(stderr);
      phase++;
      if (phase >= 48) {
        phase = 0;
        base_r = 40 + rand() % 216;
        base_g = 40 + rand() % 216;
        base_b = 40 + rand() % 216;
        bold = rand() % 2;
      }
      if (sel <= 0) continue;
      n = read(STDIN_FILENO, &ch, 1);
      fputs(" \b", stderr);
      if (n == 0) {
      tcsetattr(STDIN_FILENO, TCSANOW, &saved);
      shell_cursor_blink(0);
      return len ? 0 : -1;
    }
    if (n < 0) {
      if (errno == EINTR) continue;
      tcsetattr(STDIN_FILENO, TCSANOW, &saved);
      shell_cursor_blink(0);
      return -1;
    }
    if (ch == '\n' || ch == '\r') {
      fputc('\n', stderr);
      fflush(stderr);
      buf[len] = '\0';
      tcsetattr(STDIN_FILENO, TCSANOW, &saved);
      shell_cursor_blink(1);
      return 0;
    }
    if (ch == 0x03) {
      fputs("^C\n", stderr);
      buf[0] = '\0';
      tcsetattr(STDIN_FILENO, TCSANOW, &saved);
      shell_cursor_blink(1);
      return 0;
    }
    if (ch == 0x04) {
      /* 空行上的 Ctrl+D 与 exit 相同。行内还有字时不退出。 */
      if (len == 0) {
        fputc('\n', stderr);
        fflush(stderr);
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        shell_cursor_blink(1);
        return -1;
      }
      continue;
    }
    if (ch == 0x15 || ch == 0x0c) {
      if (ch == 0x0c) fputs("\033[2J\033[H", stderr);
      len = 0;
      buf[0] = '\0';
      browse = -1;
      shell_redraw_line(buf);
      continue;
    }
    if (ch == 0x7f || ch == 0x08) {
      int plen, cols, i;
      if (len == 0) continue;
      plen = utf8_prev_len(buf, len);
      cols = utf8_cols(buf + len - (size_t)plen, plen);
      len -= (size_t)plen;
      buf[len] = '\0';
      for (i = 0; i < cols; i++) fputs("\b \b", stderr);
      fflush(stderr);
      continue;
    }
    if (ch == 0x1b) {
      /* 吃掉方向键等转义，避免把残序列写进输入。Fn+Delete 是 \033[3~。 */
      unsigned char seq[8];
      int si = 0;
      struct termios peek = raw;
      peek.c_cc[VMIN] = 0;
      peek.c_cc[VTIME] = 1;
      tcsetattr(STDIN_FILENO, TCSANOW, &peek);
      while (si < (int)sizeof(seq) && read(STDIN_FILENO, &seq[si], 1) == 1) si++;
      tcsetattr(STDIN_FILENO, TCSANOW, &raw);
      if (si >= 2 && seq[0] == '[' && (seq[1] == 'A' || seq[1] == 'B') &&
          getenv("NEO_SHELL") && getenv("NEO_SHELL")[0] && shell_hist_n > 0) {
        int moved = 0;
        if (seq[1] == 'A') {
          if (browse < 0) {
            snprintf(shell_hist_draft, sizeof(shell_hist_draft), "%s", buf);
            browse = shell_hist_n - 1;
            moved = 1;
          } else if (browse > 0) {
            browse--;
            moved = 1;
          }
        } else if (browse >= 0) {
          browse++;
          if (browse >= shell_hist_n) browse = -1;
          moved = 1;
        }
        if (moved) {
          if (browse >= 0)
            snprintf(buf, cap, "%s", shell_hist[browse]);
          else
            snprintf(buf, cap, "%s", shell_hist_draft);
          len = strlen(buf);
          shell_redraw_line(buf);
        }
      } else if (si >= 3 && seq[0] == '[' && seq[1] == '3' && seq[2] == '~' && len > 0) {
        /* 光标后删除：当前行编辑没有光标移动，当作退格。 */
        int plen = utf8_prev_len(buf, len);
        int cols = utf8_cols(buf + len - (size_t)plen, plen);
        int i;
        len -= (size_t)plen;
        buf[len] = '\0';
        for (i = 0; i < cols; i++) fputs("\b \b", stderr);
        fflush(stderr);
      }
      continue;
    }
    if (ch == '\t') {
      shell_complete(buf, cap, &len);
      shell_redraw_line(buf);
      continue;
    }
    if (ch < 0x20) continue;
    if (len + 4 >= cap) continue;
    {
      unsigned char seq[4];
      int need = utf8_expect(ch);
      int got = 1;
      int i;
      memset(seq, 0, sizeof(seq));
      seq[0] = ch;
      if (need > 1) {
        struct termios peek = raw;
        peek.c_cc[VMIN] = 0;
        peek.c_cc[VTIME] = 2;
        tcsetattr(STDIN_FILENO, TCSANOW, &peek);
        while (got < need && read(STDIN_FILENO, &seq[got], 1) == 1) got++;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
      }
      if (got != need) continue;
      for (i = 1; i < need; i++) {
        if ((seq[i] & 0xc0) != 0x80) {
          got = 0;
          break;
        }
      }
      if (got != need) continue;
      memcpy(buf + len, seq, (size_t)need);
      len += (size_t)need;
      buf[len] = '\0';
      fwrite(seq, 1, (size_t)need, stderr);
      fflush(stderr);
    }
    }
  }
}
#else
static int shell_read_line(char *buf, size_t cap) {
  if (!fgets(buf, (int)cap, stdin)) return -1;
  return 0;
}
static void shell_cursor_blink(int on) { (void)on; }
#endif
#else
static void daemon_stdin_termios_restore(void) {}
static void daemon_stdin_utf8_enable(void) {}
#endif

/* 助手正文：TTY 上按结果/总结分段上色；Markdown 走 md4c。失败则回退原文。 */
static void daemon_print_assistant(const char *data, size_t size, int render, int interactive) {
  int use_color = interactive && daemon_term_color();
  const char *gr = use_color ? D_GREEN : "";
  const char *bd = use_color ? D_BOLD : "";
  const char *re = use_color ? D_RESET : "";
  int shell = getenv("NEO_SHELL") && getenv("NEO_SHELL")[0];

  if (interactive && !shell) {
    fprintf(stdout, "\n%s%sneo>%s\n", bd, gr, re);
    fflush(stdout);
  }
  if (render && data && size && neo_term_print_reply(data, size, stdout, use_color) == 0) {
    if (data[size - 1] != '\n') putchar('\n');
    if (interactive) putchar('\n');
    fflush(stdout);
    return;
  }
  if (data && size) {
    fwrite(data, 1, size, stdout);
    if (data[size - 1] != '\n') putchar('\n');
  }
  if (interactive) putchar('\n');
  fflush(stdout);
}

/* 轮转单维微探针节拍：开启 telemetry.probe_interval_sec>0 时按周期抽测 1 维更新水位。 */
static void daemon_maybe_probe(const agent_config_t *conf, time_t *last_ts, int *cursor,
                               int verbose) {
  time_t now;
  if (!conf || !conf->telemetry.enabled || conf->telemetry.probe_interval_sec <= 0) return;
  now = time(NULL);
  if (*last_ts != 0 && (now - *last_ts) < (time_t)conf->telemetry.probe_interval_sec) return;
  (void)neo_bench_run_one_probe(conf, (*cursor)++, verbose);
  *last_ts = now;
}

int run_daemon_stdin(agent_config_t *conf, int debug, int verbose, int render,
                     char *const *session_ids, int n_ids) {
  char *system_prompt = malloc(SYSTEM_MAX);
  char *line_buf = malloc(LINE_MAX);
  int interactive;
  int max_turns;
  const char *write_id = NULL;
  time_t last_probe_ts = 0;
  int probe_cursor = 0;
  if (!system_prompt || !line_buf) {
    free(system_prompt);
    free(line_buf);
    return -1;
  }
  max_turns = conf && conf->session_max_turns > 0 ? conf->session_max_turns : 10;
  if (session_mount_disk(session_ids, n_ids, max_turns) != 0) {
    fprintf(stderr, "neo daemon: failed to load session(s)\n");
    free(system_prompt);
    free(line_buf);
    return -1;
  }
  if (n_ids > 0 && session_ids) write_id = session_ids[0];
  interactive = daemon_stdin_interactive();
  if (interactive) {
#if defined(__linux__) || defined(__APPLE__)
    (void)setlocale(LC_CTYPE, "");
#endif
    if (!(getenv("NEO_SHELL") && getenv("NEO_SHELL")[0])) {
      fprintf(stderr,
              "neo daemon: interactive mode. Prompts: User> (input) / neo> (reply). "
              "Type 'exit' or 'quit' or EOF to stop.\n");
    }
  } else if (!(getenv("NEO_SHELL") && getenv("NEO_SHELL")[0])) {
    fprintf(stderr, "neo daemon: stdin mode. Type 'exit' or 'quit' or EOF to stop.\n");
  }
  daemon_log_session_banner(session_ids, n_ids);
  if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) shell_hist_load();
  for (;;) {
    size_t len;
    llm_response_t resp = {0};
    int use_color;
    const char *cy, *bd, *re;

    daemon_maybe_probe(conf, &last_probe_ts, &probe_cursor, verbose || debug);

    if (interactive && getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) {
      shell_print_prompt();
    } else if (interactive) {
      use_color = daemon_term_color();
      cy = use_color ? D_CYAN : "";
      bd = use_color ? D_BOLD : "";
      re = use_color ? D_RESET : "";
      if (write_id && write_id[0])
        fprintf(stderr, "%s%sUser[%s]>%s ", bd, cy, write_id, re);
      else
        fprintf(stderr, "%s%sUser>%s ", bd, cy, re);
      fflush(stderr);
    }
#if defined(__linux__) || defined(__APPLE__)
    if (interactive) {
      if (shell_read_line(line_buf, LINE_MAX) != 0) break;
      len = strlen(line_buf);
    } else
#endif
    {
      if (!fgets(line_buf, LINE_MAX, stdin)) break;
      len = strlen(line_buf);
      while (len > 0 && (line_buf[len - 1] == '\n' || line_buf[len - 1] == '\r')) line_buf[--len] = '\0';
    }
    if (len == 0) continue;
    if (strcmp(line_buf, "exit") == 0 || strcmp(line_buf, "quit") == 0) break;
    if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) shell_hist_add(line_buf);
    if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0]) shell_alias_expand(line_buf, LINE_MAX);
    if (shell_builtin(conf, line_buf)) continue;
    if (getenv("NEO_SHELL") && line_buf[0] == '!') {
      const char *cmd = line_buf + 1;
      int st;
      while (*cmd == ' ') cmd++;
      if (*cmd) {
        st = system(cmd);
        if (daemon_term_color()) {
          int ok = st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
          int code = st == -1 ? 127 : (WIFEXITED(st) ? WEXITSTATUS(st) : 1);
          fprintf(stderr, "%s! %d%s\n", ok ? D_GREEN : D_RED, code, D_RESET);
        } else {
          fprintf(stderr, "neo shell: ! exit %d\n", st == -1 ? 127 : WEXITSTATUS(st));
        }
      }
      continue;
    }
    /* 提示里给出的命令（neo -C <目录> "问题"）被粘贴回来时，就在本进程内执行：
     * 解析出目录与问题，切过去再照常处理，而不是 fork 一个可能更旧的 neo。 */
    if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0] &&
        (strncmp(line_buf, "neo ", 4) == 0 || strncmp(line_buf, "./neo ", 6) == 0)) {
      const char *p = strstr(line_buf, "-C ");
      if (p) {
        char dir[1024];
        const char *d = p + 3;
        size_t di = 0;
        while (*d == ' ') d++;
        if (*d == '"' || *d == '\'') d++;
        while (*d && *d != ' ' && *d != '"' && *d != '\'' && di + 1 < sizeof(dir))
          dir[di++] = *d++;
        dir[di] = '\0';
        /* 目录之后：跳过收尾引号与空格，剩下的才是真正的问题。 */
        while (*d == '"' || *d == '\'' || *d == ' ') d++;
        if (dir[0] && *d && chdir(dir) == 0) {
          if (daemon_term_color()) fprintf(stderr, "%s↳ cd %s%s\n", D_DIM, dir, D_RESET);
          else fprintf(stderr, "cd %s\n", dir);
          {
            size_t qn = strlen(d);
            /* 去掉问题末尾的收尾引号 */
            while (qn > 0 && (d[qn - 1] == '"' || d[qn - 1] == '\'')) qn--;
            if (qn >= LINE_MAX) qn = LINE_MAX - 1;
            memcpy(line_buf, d, qn);
            line_buf[qn] = '\0';
            len = qn;
          }
          if (len == 0) continue;
        } else if (dir[0]) {
          fprintf(stderr, "neo: 进不去 %s\n", dir);
          continue;
        }
      }
    }
    (void)neo_memory_auto_store(conf, line_buf, verbose || debug);
    build_system_prompt(conf, line_buf, system_prompt, SYSTEM_MAX, verbose || debug);
    if (debug) daemon_debug_print(conf, system_prompt, line_buf);
    if (do_one_turn(conf, system_prompt, line_buf, &resp) != 0) {
      if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0] && daemon_term_color())
        fprintf(stderr, "%s%s错误%s  模型请求失败。这句话没发出去，可以再试一次。\n", D_BOLD, D_RED,
                D_RESET);
      else if (getenv("NEO_SHELL") && getenv("NEO_SHELL")[0])
        fprintf(stderr, "错误  模型请求失败。这句话没发出去，可以再试一次。\n");
      else
        fprintf(stderr, "neo: LLM request failed\n");
      llm_response_free(&resp);
      continue;
    }
    if (resp.data && resp.size) {
      daemon_print_assistant(resp.data, resp.size, render, interactive);
      {
        char *saved = neo_session_with_tool_digest(resp.data);
        const char *hist = saved ? saved : resp.data;
        session_append("user", line_buf);
        session_append("assistant", hist);
        session_trim_to(max_turns);
        session_persist_turn(write_id, line_buf, hist, max_turns);
        free(saved);
      }
    }
    llm_response_free(&resp);
  }
  daemon_stdin_termios_restore();
  shell_hist_free();
  session_clear_all();
  free(system_prompt);
  free(line_buf);
  return 0;
}

#ifdef HAVE_UNIX_SOCKET
int run_daemon_socket(agent_config_t *conf, const char *socket_path, int debug, int verbose,
                      char *const *session_ids, int n_ids) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  int max_turns;
  const char *write_id = NULL;
  if (fd < 0) {
    perror("socket");
    return -1;
  }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
  unlink(socket_path);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("bind");
    close(fd);
    return -1;
  }
  if (listen(fd, 5) < 0) {
    perror("listen");
    close(fd);
    return -1;
  }
  max_turns = conf && conf->session_max_turns > 0 ? conf->session_max_turns : 10;
  if (session_mount_disk(session_ids, n_ids, max_turns) != 0) {
    fprintf(stderr, "neo daemon: failed to load session(s)\n");
    close(fd);
    return -1;
  }
  if (n_ids > 0 && session_ids) write_id = session_ids[0];
  fprintf(stderr, "neo daemon: listening on %s\n", socket_path);
  daemon_log_session_banner(session_ids, n_ids);

  char *system_prompt = malloc(SYSTEM_MAX);
  char *line_buf = malloc(LINE_MAX);
  time_t last_probe_ts = 0;
  int probe_cursor = 0;
  if (!system_prompt || !line_buf) {
    free(system_prompt);
    free(line_buf);
    session_clear_all();
    close(fd);
    return -1;
  }

  for (;;) {
    int client;
    /* 开启 telemetry.probe_interval_sec 时用 select 定时唤醒，空闲 socket daemon 也能按周期探测。 */
    if (conf && conf->telemetry.enabled && conf->telemetry.probe_interval_sec > 0) {
      fd_set rfds;
      struct timeval tv;
      int sel;
      daemon_maybe_probe(conf, &last_probe_ts, &probe_cursor, verbose || debug);
      FD_ZERO(&rfds);
      FD_SET(fd, &rfds);
      tv.tv_sec = conf->telemetry.probe_interval_sec > 5 ? 5 : conf->telemetry.probe_interval_sec;
      tv.tv_usec = 0;
      sel = select(fd + 1, &rfds, NULL, NULL, &tv);
      if (sel <= 0) continue;
    }
    client = accept(fd, NULL, NULL);
    if (client < 0) continue;
    line_buf[0] = '\0';
    size_t n = 0;
    while (n < LINE_MAX - 1) {
      char c;
      if (read(client, &c, 1) != 1) break;
      if (c == '\n' || c == '\r') break;
      line_buf[n++] = c;
    }
    line_buf[n] = '\0';
    if (n > 0) {
      (void)neo_memory_auto_store(conf, line_buf, verbose || debug);
      build_system_prompt(conf, line_buf, system_prompt, SYSTEM_MAX, verbose || debug);
      if (debug) daemon_debug_print(conf, system_prompt, line_buf);
      llm_response_t resp = {0};
      if (do_one_turn(conf, system_prompt, line_buf, &resp) == 0 && resp.data && resp.size) {
        write(client, resp.data, resp.size);
        if (resp.size > 0 && resp.data[resp.size - 1] != '\n') write(client, "\n", 1);
        {
          char *saved = neo_session_with_tool_digest(resp.data);
          const char *hist = saved ? saved : resp.data;
          session_append("user", line_buf);
          session_append("assistant", hist);
          session_trim_to(max_turns);
          session_persist_turn(write_id, line_buf, hist, max_turns);
          free(saved);
        }
      }
      llm_response_free(&resp);
    }
    close(client);
  }
  free(system_prompt);
  free(line_buf);
  session_clear_all();
  close(fd);
  return 0;
}
#else
int run_daemon_socket(agent_config_t *conf, const char *socket_path, int debug, int verbose,
                      char *const *session_ids, int n_ids) {
  (void)conf;
  (void)socket_path;
  (void)debug;
  (void)verbose;
  (void)session_ids;
  (void)n_ids;
  fprintf(stderr, "neo: Unix socket not supported on this platform\n");
  return -1;
}
#endif
