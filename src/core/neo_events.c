/*
 * 结构化运行事件：默认关闭，避免吵；NEO_EVENTS=1 时写 JSONL。
 * 不做第二套日志系统——只是薄封装，供 dag / tool / llm / CLI 挂钩。
 * run_id：进程内首次 emit 懒生成，不跨进程持久化。
 */
#include "neo_events.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#if defined(__APPLE__) || defined(__linux__)
#include <sys/time.h>
#endif

#define NEO_EVENTS_DETAIL_MAX 200
#define NEO_EVENTS_SCHEMA_V 1

/* 16 hex chars + NUL；空串表示尚未生成 */
static char g_run_id[17];
static char g_release_id[32];

void neo_events_set_release_id(const char *rel_id) {
  if (!rel_id || !rel_id[0]) {
    g_release_id[0] = '\0';
    return;
  }
  snprintf(g_release_id, sizeof(g_release_id), "%s", rel_id);
}

const char *neo_events_release_id(void) {
  return g_release_id[0] ? g_release_id : NULL;
}

long neo_events_now_ms(void) {
#if defined(__APPLE__) || defined(__linux__)
  struct timeval tv;
  if (gettimeofday(&tv, NULL) != 0) return 0;
  return (long)tv.tv_sec * 1000L + (long)tv.tv_usec / 1000L;
#else
  return (long)time(NULL) * 1000L;
#endif
}

int neo_events_enabled(void) {
  const char *e = getenv("NEO_EVENTS");
  if (!e || !e[0]) return 0;
  if (e[0] == '0' || strcasecmp(e, "false") == 0 || strcasecmp(e, "no") == 0 ||
      strcasecmp(e, "off") == 0)
    return 0;
  if (e[0] == '1' || strcasecmp(e, "true") == 0 || strcasecmp(e, "yes") == 0 ||
      strcasecmp(e, "on") == 0)
    return 1;
  /* 其它非空值也视为开启，便于 NEO_EVENTS=jsonl */
  return 1;
}

static void ensure_run_id(void) {
  unsigned char b[8];
  size_t i;
  FILE *f;
  if (g_run_id[0]) return;
  memset(b, 0, sizeof(b));
  f = fopen("/dev/urandom", "rb");
  if (f) {
    if (fread(b, 1, sizeof(b), f) != sizeof(b)) {
      /* 读不足则混入时间，避免全零 */
      long t = (long)time(NULL) ^ (long)neo_events_now_ms();
      memcpy(b, &t, sizeof(t) < sizeof(b) ? sizeof(t) : sizeof(b));
    }
    fclose(f);
  } else {
    long t = (long)time(NULL) ^ (long)neo_events_now_ms();
    memcpy(b, &t, sizeof(t) < sizeof(b) ? sizeof(t) : sizeof(b));
  }
  for (i = 0; i < sizeof(b); i++)
    snprintf(g_run_id + i * 2, 3, "%02x", b[i]);
}

static void json_escape_append(char *dst, size_t dst_sz, size_t *used, const char *s) {
  size_t i;
  if (!s) s = "";
  for (i = 0; s[i] && *used + 2 < dst_sz; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') {
      if (*used + 3 >= dst_sz) break;
      dst[(*used)++] = '\\';
      dst[(*used)++] = (char)c;
    } else if (c < 0x20) {
      if (*used + 7 >= dst_sz) break;
      *used += (size_t)snprintf(dst + *used, dst_sz - *used, "\\u%04x", c);
    } else {
      dst[(*used)++] = (char)c;
    }
  }
  dst[*used] = '\0';
}

void neo_events_emit(const char *name, int ok, long ms, const char *detail) {
  char line[768];
  char esc[NEO_EVENTS_DETAIL_MAX * 6 + 8];
  size_t eu = 0;
  const char *path;
  FILE *f;
  time_t ts;

  if (!neo_events_enabled()) return;
  if (!name || !name[0]) name = "unknown";
  if (ms < 0) ms = 0;
  ensure_run_id();
  ts = time(NULL);
  esc[0] = '\0';
  json_escape_append(esc, sizeof(esc), &eu, detail);

  if (g_release_id[0]) {
    snprintf(line, sizeof(line),
             "{\"v\":%d,\"ts\":%ld,\"run_id\":\"%s\",\"release_id\":\"%s\",\"name\":\"%s\",\"ok\":%d,\"ms\":%ld,\"detail\":\"%s\"}\n",
             NEO_EVENTS_SCHEMA_V, (long)ts, g_run_id, g_release_id, name, ok ? 1 : 0, ms, esc);
  } else {
    snprintf(line, sizeof(line),
             "{\"v\":%d,\"ts\":%ld,\"run_id\":\"%s\",\"name\":\"%s\",\"ok\":%d,\"ms\":%ld,\"detail\":\"%s\"}\n",
             NEO_EVENTS_SCHEMA_V, (long)ts, g_run_id, name, ok ? 1 : 0, ms, esc);
  }

  path = getenv("NEO_EVENTS_PATH");
  if (path && path[0]) {
    f = fopen(path, "a");
    if (!f) {
      fprintf(stderr, "neo events: cannot open %s\n", path);
      fputs(line, stderr);
      return;
    }
    fputs(line, f);
    fclose(f);
    return;
  }
  fputs(line, stderr);
}

/* DAG 节点事件保持与普通事件相同的 JSONL 形状，并增加可稳定消费的节点字段。 */
void neo_events_emit_step(const char *name, const char *dag, const char *step,
                          const char *step_type, const char *tool, int ok, long ms) {
  char line[1280];
  char esc_dag[192], esc_step[192], esc_type[96], esc_tool[192];
  size_t u = 0;
  const char *path;
  FILE *f;
  time_t ts;

  if (!neo_events_enabled()) return;
  if (!name || !name[0]) name = "dag_step_event";
  if (ms < 0) ms = 0;
  ensure_run_id();
  esc_dag[0] = esc_step[0] = esc_type[0] = esc_tool[0] = '\0';
  json_escape_append(esc_dag, sizeof(esc_dag), &u, dag);
  u = 0;
  json_escape_append(esc_step, sizeof(esc_step), &u, step);
  u = 0;
  json_escape_append(esc_type, sizeof(esc_type), &u, step_type);
  u = 0;
  json_escape_append(esc_tool, sizeof(esc_tool), &u, tool);
  ts = time(NULL);
  if (g_release_id[0]) {
    snprintf(line, sizeof(line),
             "{\"v\":1,\"ts\":%ld,\"run_id\":\"%s\",\"release_id\":\"%s\",\"name\":\"%s\",\"ok\":%d,\"ms\":%ld,"
             "\"detail\":\"%s:%s\",\"dag\":\"%s\",\"step\":\"%s\",\"step_type\":\"%s\",\"tool\":\"%s\"}\n",
             (long)ts, g_run_id, g_release_id, name, ok ? 1 : 0, ms, esc_dag, esc_step,
             esc_dag, esc_step, esc_type, esc_tool);
  } else {
    snprintf(line, sizeof(line),
             "{\"v\":1,\"ts\":%ld,\"run_id\":\"%s\",\"name\":\"%s\",\"ok\":%d,\"ms\":%ld,"
             "\"detail\":\"%s:%s\",\"dag\":\"%s\",\"step\":\"%s\",\"step_type\":\"%s\",\"tool\":\"%s\"}\n",
             (long)ts, g_run_id, name, ok ? 1 : 0, ms, esc_dag, esc_step,
             esc_dag, esc_step, esc_type, esc_tool);
  }
  path = getenv("NEO_EVENTS_PATH");
  if (path && path[0]) {
    f = fopen(path, "a");
    if (f) {
      fputs(line, f);
      fclose(f);
      return;
    }
  }
  fputs(line, stderr);
  fflush(stderr);
}

/* 运行记录：配置打开才写，一次 dag_run 一个文件。与 NEO_EVENTS 互不开关。 */
static FILE *g_record_fp;
static char g_record_dag[96];
static char g_record_step[96];
static char g_record_user[64];
static int g_record_seq;

static void record_write(const char *step, const char *capability, const char *effect, int ok,
                         long ms) {
  char line[768];
  char esc_dag[128], esc_step[128], esc_cap[128], esc_eff[64], esc_user[96];
  size_t u;
  if (!g_record_fp) return;
  if (ms < 0) ms = 0;
  u = 0;
  esc_dag[0] = '\0';
  json_escape_append(esc_dag, sizeof(esc_dag), &u, g_record_dag);
  u = 0;
  esc_step[0] = '\0';
  json_escape_append(esc_step, sizeof(esc_step), &u, step ? step : "");
  u = 0;
  esc_cap[0] = '\0';
  json_escape_append(esc_cap, sizeof(esc_cap), &u, capability ? capability : "");
  u = 0;
  esc_eff[0] = '\0';
  json_escape_append(esc_eff, sizeof(esc_eff), &u, effect ? effect : "");
  u = 0;
  esc_user[0] = '\0';
  json_escape_append(esc_user, sizeof(esc_user), &u, g_record_user);
  if (g_release_id[0]) {
    snprintf(line, sizeof(line),
             "{\"v\":1,\"ts\":%ld,\"run_id\":\"%s\",\"release_id\":\"%s\",\"dag\":\"%s\",\"step\":\"%s\","
             "\"capability\":\"%s\",\"effect\":\"%s\",\"ok\":%d,\"ms\":%ld,\"user\":\"%s\"}\n",
             (long)time(NULL), g_run_id, g_release_id, esc_dag, esc_step, esc_cap, esc_eff,
             ok ? 1 : 0, ms, esc_user);
  } else {
    snprintf(line, sizeof(line),
             "{\"v\":1,\"ts\":%ld,\"run_id\":\"%s\",\"dag\":\"%s\",\"step\":\"%s\","
             "\"capability\":\"%s\",\"effect\":\"%s\",\"ok\":%d,\"ms\":%ld,\"user\":\"%s\"}\n",
             (long)time(NULL), g_run_id, esc_dag, esc_step, esc_cap, esc_eff, ok ? 1 : 0, ms,
             esc_user);
  }
  fputs(line, g_record_fp);
  fflush(g_record_fp);
}

void neo_run_record_begin(const char *dir, const char *dag_name) {
  char path[512];
  const char *user;
  if (g_record_fp) {
    fclose(g_record_fp);
    g_record_fp = NULL;
  }
  g_record_dag[0] = '\0';
  g_record_step[0] = '\0';
  if (!dir || !dir[0]) return;
  if (strstr(dir, "..")) {
    fprintf(stderr, "neo: record_dir rejected\n");
    return;
  }
  if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
    fprintf(stderr, "neo: record_dir mkdir failed: %s\n", dir);
    return;
  }
  ensure_run_id();
  user = getenv("USER");
  if (!user || !user[0]) user = "local";
  snprintf(g_record_user, sizeof(g_record_user), "%s", user);
  snprintf(g_record_dag, sizeof(g_record_dag), "%s", dag_name ? dag_name : "");
  /* 同一进程里 run_id 不变；序号保证每次 begin 一份新文件，失败那次不会被续跑覆盖。 */
  g_record_seq++;
  snprintf(path, sizeof(path), "%s/%s-%s-%d.jsonl", dir, g_record_dag[0] ? g_record_dag : "run",
           g_run_id, g_record_seq);
  g_record_fp = fopen(path, "w");
  if (!g_record_fp) {
    fprintf(stderr, "neo: cannot open run record %s\n", path);
    return;
  }
  record_write("(start)", "", "run", 1, 0);
}

void neo_run_record_set_step(const char *step_id) {
  snprintf(g_record_step, sizeof(g_record_step), "%s", step_id ? step_id : "");
}

void neo_run_record_capability(const char *capability, const char *effect, int ok, long ms) {
  record_write(g_record_step, capability, effect, ok, ms);
}

void neo_run_record_end(int ok) {
  if (!g_record_fp) return;
  record_write("(end)", "", "run", ok, 0);
  fclose(g_record_fp);
  g_record_fp = NULL;
}
