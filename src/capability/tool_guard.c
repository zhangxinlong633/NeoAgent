#include "tool_guard.h"

#include <stdio.h>
#include <string.h>

/* 同一份只读材料允许看三次（改前、改中、改后各一次），第四次才是绕圈。
 * 早先的 2 太紧：模型刚摸两下就被拦，用户看到的就是「答不上来」。 */
#define GUARD_REPEAT_LIMIT 3
/* 卸到 offload 的转储最多回头看一次，避免“读转储 → 再读转储”。 */
#define GUARD_OFFLOAD_LIMIT 1
/* 已经写成功之后，再浏览这么多份不同材料就该收手了。 */
#define GUARD_POST_WRITE_BUDGET 12
/* 同一个路径被读工具累计访问这么多次，即使参数换来换去也判为绕圈。 */
#define GUARD_SAME_PATH_LIMIT 8
/* 按 offset/limit 分段读大文件是正当做法：同一路径的分段读单独放宽。 */
#define GUARD_RANGED_READ_LIMIT 40
/* 同样的抓取请求最多两次；第三次没有新信息。 */
#define GUARD_FETCH_LIMIT 2
/* 整轮抓取总预算：模型会靠换 UA / 换参数绕过精确匹配，这里按总量兜底。 */
#define GUARD_FETCH_TOTAL 8

typedef struct {
  char tool[32];
  char args[192];
  int hits;
} guard_entry_t;

/* 按路径累计：模型常换着 grep 的 pattern 反复读同一个文件。 */
typedef struct {
  char path[160];
  int hits;
} path_entry_t;

static guard_entry_t g_entries[NEO_GUARD_MAX];
static int g_count;
static path_entry_t g_paths[NEO_GUARD_MAX];
static int g_path_count;
static int g_reads_after_write;
static int g_writes_seen;
static int g_fetch_total; /* 本次任务里抓取类调用的总次数（跨 URL、跨 UA） */

void neo_guard_note_write(void) {
  g_reads_after_write = 0;
  g_writes_seen = 1;
}

void neo_guard_reset(void) {
  g_count = 0;
  g_path_count = 0;
  g_reads_after_write = 0;
  g_writes_seen = 0;
  g_fetch_total = 0;
  memset(g_entries, 0, sizeof(g_entries));
  memset(g_paths, 0, sizeof(g_paths));
}

int neo_guard_count(void) { return g_count; }

static int is_read_only(const char *name) {
  if (!name) return 0;
  return strcmp(name, "read_file") == 0 || strcmp(name, "list_dir") == 0 ||
         strcmp(name, "grep") == 0 || strcmp(name, "stat") == 0 ||
         strcmp(name, "glob") == 0 || strcmp(name, "outline") == 0;
}

/* 网络 / 抓取类：不写盘，但重复同一次抓取纯属浪费轮次，也要拦。 */
static int is_fetch(const char *name) {
  if (!name) return 0;
  return strcmp(name, "http_get") == 0 || strcmp(name, "unix_curl") == 0 ||
         strcmp(name, "weather_wttr") == 0 || strcmp(name, "stock_brief") == 0;
}

static void copy_trim(char *dst, size_t cap, const char *src) {
  size_t n;
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

/* 从参数 JSON 里抠出 "path" 的值。grep/glob 的参数会变，但目标路径往往同一个。 */
static void extract_path(const char *args, char *out, size_t cap) {
  const char *p;
  size_t i = 0;
  out[0] = '\0';
  if (!args) return;
  p = strstr(args, "\"path\"");
  if (!p) return;
  p += 6;
  while (*p == ' ' || *p == '\t' || *p == ':') p++;
  if (*p != '"') return;
  p++;
  while (*p && *p != '"' && i + 1 < cap) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p++;
  }
  out[i] = '\0';
}

static int note_path_hits(const char *path) {
  int i;
  if (!path || !path[0]) return 0;
  for (i = 0; i < g_path_count; i++) {
    if (strcmp(g_paths[i].path, path) == 0) {
      g_paths[i].hits++;
      return g_paths[i].hits;
    }
  }
  if (g_path_count < NEO_GUARD_MAX) {
    copy_trim(g_paths[g_path_count].path, sizeof(g_paths[g_path_count].path), path);
    g_paths[g_path_count].hits = 1;
    g_path_count++;
  }
  return 1;
}

const char *neo_guard_check(const char *tool_name, const char *args_json) {
  char tool[32];
  char args[192];
  char path[160];
  int i;
  int limit;
  int pathHits;
  int ranged;

  if (!is_read_only(tool_name) && !is_fetch(tool_name)) return NULL;

  copy_trim(tool, sizeof(tool), tool_name);
  copy_trim(args, sizeof(args), args_json ? args_json : "{}");
  /* 分段读大文件（带 offset/limit）不算绕圈：那是正确用法。
   * 只对 read_file 生效，其它工具即使带了 limit 字段也不放宽。 */
  ranged = strcmp(tool_name, "read_file") == 0 &&
           (strstr(args, "\"offset\"") != NULL || strstr(args, "\"limit\"") != NULL);

  /* 抓取类：按总量兜底。模型会靠换 UA / 换 m. 站点 / 换查询参数绕过精确匹配，
   * 只比对「工具+参数」拦不住，所以这里给整轮一个总预算。 */
  if (is_fetch(tool_name)) {
    /* 总量在任何放行前先记一次：重复请求也算，否则总量能被重复请求绕过。 */
    g_fetch_total++;
    if (g_fetch_total > GUARD_FETCH_TOTAL) {
      return "STOP: 本次任务已经抓取多次，换 UA、换子域、换参数都不会改变结果。"
             "停止抓取，直接给出你已经确认的结论；拿不到的部分如实说明原因。";
    }
    for (i = 0; i < g_count; i++) {
      if (strcmp(g_entries[i].tool, tool) != 0) continue;
      if (strcmp(g_entries[i].args, args) != 0) continue;
      g_entries[i].hits++;
      if (g_entries[i].hits > GUARD_FETCH_LIMIT) {
        return "REPEAT: 同样的抓取你已经试过两次，结果不会变。"
               "不要再重试同一个 URL；换一个确实不同的来源，"
               "或者直接如实说明这个来源拿不到，并给出你已确认的结论。";
      }
      return NULL;
    }
    if (g_count < NEO_GUARD_MAX) {
      copy_trim(g_entries[g_count].tool, sizeof(g_entries[g_count].tool), tool);
      copy_trim(g_entries[g_count].args, sizeof(g_entries[g_count].args), args);
      g_entries[g_count].hits = 1;
      g_count++;
    }
    return NULL;
  }

  /* 已经落盘之后还在到处翻仓库：这是“活干完了但停不下来”，直接叫停。 */
  if (g_writes_seen) {
    g_reads_after_write++;
    if (g_reads_after_write > GUARD_POST_WRITE_BUDGET) {
      return "STOP: 目标文件已经写好了。不要再浏览仓库；直接用一两句话说明写了哪些文件就结束。";
    }
  }

  /* 同一个路径被反复访问（哪怕换工具、换 pattern）也停止。 */
  extract_path(args, path, sizeof(path));
  pathHits = note_path_hits(path);
  if (pathHits > (ranged ? GUARD_RANGED_READ_LIMIT : GUARD_SAME_PATH_LIMIT)) {
    return ranged ? "REPEAT: 同一个文件已经分了很多段读。请基于已读到的内容作答；"
                    "确实还缺内容就改用 grep 精确定位目标行。"
                  : "REPEAT: 你已经在本次任务里反复看过这个文件。"
                    "不要再读它；目标是什么就直接用 write_file / edit_file 落地，"
                    "或用 run_command 跑一下验证，然后简短说明结果。";
  }

  for (i = 0; i < g_count; i++) {
    if (strcmp(g_entries[i].tool, tool) != 0) continue;
    if (strcmp(g_entries[i].args, args) != 0) continue;
    g_entries[i].hits++;
    limit = strstr(args, ".neo/offload/") ? GUARD_OFFLOAD_LIMIT : GUARD_REPEAT_LIMIT;
    if (g_entries[i].hits > limit) {
      return "REPEAT: 你已经在本次任务里用同样的参数调用过这个只读工具。"
             "不要再看同一份材料；请直接动手用 write_file / edit_file 完成目标，"
             "然后简短说明结果。";
    }
    /* 达到上限那一格（hits == limit）仍放行；超过才拦。 */
    return NULL;
  }

  if (g_count < NEO_GUARD_MAX) {
    copy_trim(g_entries[g_count].tool, sizeof(g_entries[g_count].tool), tool);
    copy_trim(g_entries[g_count].args, sizeof(g_entries[g_count].args), args);
    g_entries[g_count].hits = 1;
    g_count++;
  }
  return NULL;
}
