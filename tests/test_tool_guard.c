/* tool_guard：重复只读调用的拦截规则。 */
#include "tool_guard.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void expect(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    failures++;
  }
}

int main(void) {
  /* 写操作永不放行拦截 */
  neo_guard_reset();
  expect(neo_guard_check("write_file", "{\"path\":\"a.txt\"}") == NULL, "write_file allowed");
  expect(neo_guard_check("write_file", "{\"path\":\"a.txt\"}") == NULL, "write_file repeat allowed");
  expect(neo_guard_check("write_file", "{\"path\":\"a.txt\"}") == NULL, "write_file still allowed");

  /* 只读：前三次放行（第三次带软提示），第四次拦 */
  neo_guard_reset();
  expect(neo_guard_check("read_file", "{\"path\":\"src/a.ts\"}") == NULL, "read #1 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\"src/a.ts\"}") == NULL, "read #2 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\"src/a.ts\"}") == NULL, "read #3 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\"src/a.ts\"}") != NULL, "read #4 blocked");
  expect(neo_guard_check("read_file", "{\"path\":\"src/a.ts\"}") != NULL, "read #5 blocked");

  /* 不同参数互不影响 */
  neo_guard_reset();
  expect(neo_guard_check("read_file", "{\"path\":\"a\"}") == NULL, "a #1");
  expect(neo_guard_check("read_file", "{\"path\":\"a\"}") == NULL, "a #2");
  expect(neo_guard_check("read_file", "{\"path\":\"b\"}") == NULL, "b #1 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\"a\"}") == NULL, "a #3 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\"a\"}") != NULL, "a #4 blocked");

  /* 不同工具分开计数 */
  neo_guard_reset();
  expect(neo_guard_check("read_file", "{}") == NULL, "read_file #1");
  expect(neo_guard_check("list_dir", "{}") == NULL, "list_dir #1");
  expect(neo_guard_check("read_file", "{}") == NULL, "read_file #2");
  expect(neo_guard_check("read_file", "{}") == NULL, "read_file #3 allowed");
  expect(neo_guard_check("read_file", "{}") != NULL, "read_file #4 blocked");
  expect(neo_guard_check("list_dir", "{}") == NULL, "list_dir #2 allowed");

  /* offload 转储最多回头看一次 */
  neo_guard_reset();
  expect(neo_guard_check("read_file", "{\"path\":\".neo/offload/tool-1.txt\"}") == NULL,
         "offload #1 allowed");
  expect(neo_guard_check("read_file", "{\"path\":\".neo/offload/tool-1.txt\"}") != NULL,
         "offload #2 blocked");

  /* 拦截文案要让模型知道下一步做什么 */
  neo_guard_reset();
  neo_guard_check("read_file", "{\"path\":\"x\"}");
  neo_guard_check("read_file", "{\"path\":\"x\"}");
  neo_guard_check("read_file", "{\"path\":\"x\"}");
  {
    const char *msg = neo_guard_check("read_file", "{\"path\":\"x\"}");
    expect(msg != NULL, "blocked message exists");
    expect(msg && strstr(msg, "REPEAT:") != NULL, "message has REPEAT prefix");
    expect(msg && strstr(msg, "write_file") != NULL, "message tells model to write");
  }

  /* reset 之后重新开始 */
  neo_guard_reset();
  expect(neo_guard_count() == 0, "reset clears count");
  neo_guard_check("read_file", "{\"path\":\"x\"}");
  expect(neo_guard_count() == 1, "count tracks entries");

  /* 换工具/换 pattern 读同一路径，累计够次数也要拦 */
  neo_guard_reset();
  {
    int blocked = 0;
    int k;
    for (k = 0; k < 12; k++) {
      char args[96];
      snprintf(args, sizeof(args), "{\"path\":\"src/operate.ts\",\"pattern\":\"p%d\"}", k);
      if (neo_guard_check(k % 2 ? "grep" : "read_file", args) != NULL) {
        blocked = 1;
        break;
      }
    }
    expect(blocked, "same path via different tools/patterns gets blocked");
  }

  /* 不同路径不会被误伤 */
  neo_guard_reset();
  {
    int k;
    int blocked = 0;
    for (k = 0; k < 6; k++) {
      char args[96];
      snprintf(args, sizeof(args), "{\"path\":\"src/f%d.ts\"}", k);
      if (neo_guard_check("read_file", args) != NULL) blocked = 1;
    }
    expect(!blocked, "different paths stay allowed");
  }

  /* 写成功之后浏览预算收紧：超过 12 次不同材料就停 */
  neo_guard_reset();
  neo_guard_note_write();
  {
    int i;
    int stopped = 0;
    for (i = 0; i < 20; i++) {
      char args[64];
      snprintf(args, sizeof(args), "{\"path\":\"f%d\"}", i);
      if (neo_guard_check("read_file", args) != NULL) {
        stopped = 1;
        break;
      }
    }
    expect(stopped, "post-write browsing stops");
    expect(i <= 13, "stops soon after write");
  }

  /* 没写过东西时不该触发这条 */
  neo_guard_reset();
  {
    int i;
    int stopped = 0;
    for (i = 0; i < 20; i++) {
      char args[64];
      snprintf(args, sizeof(args), "{\"path\":\"g%d\"}", i);
      if (neo_guard_check("list_dir", args) != NULL) {
        stopped = 1;
        break;
      }
    }
    expect(!stopped, "browsing before write is not capped");
  }

  if (failures == 0) {
    printf("ok tool_guard\n");
    return 0;
  }
  fprintf(stderr, "%d failure(s)\n", failures);
  return 1;
}
