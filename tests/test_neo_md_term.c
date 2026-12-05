/* neo_md_term 冒烟：标题 / 表格 / 加粗应出现在无色渲染结果中。 */
#include "neo_md_term.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define FAIL(msg) do { fprintf(stderr, "FAIL: %s\n", msg); return 1; } while (0)

int main(void) {
  static const char *md =
      "## Hello\n\n"
      "This is **bold** and `code`.\n\n"
      "| A | B |\n"
      "|---|---|\n"
      "| 1 | 2 |\n";
  char *buf = NULL;
  size_t n = 0;
  FILE *mem;
  int rc;

  mem = open_memstream(&buf, &n);
  if (!mem) FAIL("open_memstream");
  rc = neo_md_term_render(md, strlen(md), mem, 0);
  fclose(mem);
  if (rc != 0) FAIL("render");
  if (!buf) FAIL("empty buf");
  if (!strstr(buf, "Hello")) FAIL("missing heading text");
  if (!strstr(buf, "bold")) FAIL("missing bold text");
  if (!strstr(buf, "code")) FAIL("missing code text");
  if (!strstr(buf, "│") && !strstr(buf, "|")) {
    /* 渲染器用 U+2502；无匹配则失败 */
    FAIL("missing table separator");
  }
  free(buf);
  buf = NULL;
  n = 0;
  mem = open_memstream(&buf, &n);
  if (!mem) FAIL("open_memstream reply");
  rc = neo_term_print_reply("结果\n- 上证: 3618\n路径 ./src/dag.c\n\n总结\n全部完成。\n",
                            strlen("结果\n- 上证: 3618\n路径 ./src/dag.c\n\n总结\n全部完成。\n"), mem, 0);
  fclose(mem);
  if (rc != 0) FAIL("reply");
  if (!buf || strstr(buf, "结果") || strstr(buf, "总结") || strstr(buf, "全部完成"))
    FAIL("heading or summary still shown");
  if (!strstr(buf, "3618")) FAIL("reply text");
  free(buf);
  buf = NULL;
  n = 0;
  mem = open_memstream(&buf, &n);
  if (!mem) FAIL("open_memstream md section");
  {
    static const char *mdsec =
        "结果\n"
        "**一、模型火箭**\n"
        "1. **箭体**：纸筒，直径 30mm。\n"
        "2. **发动机**：购买成品。\n";
    rc = neo_term_print_reply(mdsec, strlen(mdsec), mem, 0);
  }
  fclose(mem);
  if (rc != 0) FAIL("md section");
  if (!buf || strstr(buf, "**")) FAIL("raw markdown left");
  if (!strstr(buf, "模型火箭") || !strstr(buf, "箭体") || !strstr(buf, "1.")) FAIL("md section text");
  free(buf);
  fprintf(stderr, "ok test_neo_md_term\n");
  return 0;
}
