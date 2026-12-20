#include "command_tools.h"
#include "config.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
  agent_config_t c;
  char root_real[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;
  int idx;
  int rc;
  tool_command_t abs_cmd;
  char *argv_abs[4];

  config_init(&c);
  if (config_load_file(&c, "tests/fixtures/commands_min.json5") != 0) {
    fprintf(stderr, "load failed\n");
    return 1;
  }
  if (!realpath(".", root_real)) {
    fprintf(stderr, "realpath failed\n");
    config_free(&c);
    return 1;
  }
  idx = command_tool_find(&c, "echo_args");
  if (idx < 0) {
    fprintf(stderr, "find failed\n");
    config_free(&c);
    return 1;
  }
  rc = command_tool_run(&c, root_real, &c.tools.commands[idx], "{\"ping\":1}", &out, &out_len, 0);
  if (rc != 0 || !out) {
    fprintf(stderr, "run failed rc=%d\n", rc);
    free(out);
    config_free(&c);
    return 1;
  }
  if (strstr(out, "name=echo_args") == NULL) {
    fprintf(stderr, "missing name in output:\n%s\n", out);
    free(out);
    config_free(&c);
    return 1;
  }
  if (strstr(out, "stdin={\"ping\":1}") == NULL) {
    fprintf(stderr, "missing stdin in output:\n%s\n", out);
    free(out);
    config_free(&c);
    return 1;
  }
  free(out);
  out = NULL;

  /* 绝对路径 argv[0]：白名单声明的 /bin/date */
  memset(&abs_cmd, 0, sizeof(abs_cmd));
  abs_cmd.name = (char *)"date_iso";
  argv_abs[0] = (char *)"/bin/date";
  argv_abs[1] = (char *)"-u";
  argv_abs[2] = (char *)"+%Y-%m-%dT%H:%M:%SZ";
  argv_abs[3] = NULL;
  abs_cmd.argv = argv_abs;
  abs_cmd.argv_count = 3;
  abs_cmd.timeout_sec = 5;
  abs_cmd.max_output_bytes = 256;
  abs_cmd.pass_args = 1; /* env：避免把 JSON 喂给 date */
  rc = command_tool_run(&c, root_real, &abs_cmd, "{}", &out, &out_len, 0);
  if (rc != 0 || !out || strlen(out) < 10) {
    fprintf(stderr, "absolute argv run failed rc=%d out=%s\n", rc, out ? out : "(null)");
    free(out);
    config_free(&c);
    return 1;
  }
  free(out);
  out = NULL;

  /* 非零退出必须带 EXIT: 前缀；多跑几次，防止管道 EOF 抢在 waitpid 之前把失败当成 0。 */
  {
    tool_command_t fail_cmd;
    char *argv_fail[2];
    int i;
    memset(&fail_cmd, 0, sizeof(fail_cmd));
    fail_cmd.name = (char *)"exit_7";
    argv_fail[0] = (char *)"./tests/fixtures/bin/exit_7.sh";
    argv_fail[1] = NULL;
    fail_cmd.argv = argv_fail;
    fail_cmd.argv_count = 1;
    fail_cmd.timeout_sec = 5;
    fail_cmd.max_output_bytes = 256;
    fail_cmd.pass_args = 1;
    for (i = 0; i < 40; i++) {
      rc = command_tool_run(&c, root_real, &fail_cmd, "{}", &out, &out_len, 0);
      if (rc != 0 || !out || strncmp(out, "EXIT:7\n", 7) != 0) {
        fprintf(stderr, "expected EXIT:7 on try %d, rc=%d out=%s\n", i, rc, out ? out : "(null)");
        free(out);
        config_free(&c);
        return 1;
      }
      free(out);
      out = NULL;
    }
  }

  /* 矩阵默认 timeout 30，override=1 应墙钟杀掉 sleep 5 */
  {
    tool_command_t slow;
    char *argv_slow[2];
    memset(&slow, 0, sizeof(slow));
    slow.name = (char *)"sleep_n";
    argv_slow[0] = (char *)"./tests/fixtures/bin/sleep_n.sh";
    argv_slow[1] = NULL;
    slow.argv = argv_slow;
    slow.argv_count = 1;
    slow.timeout_sec = 30;
    slow.max_output_bytes = 256;
    slow.pass_args = 0;
    rc = command_tool_run(&c, root_real, &slow, "{}", &out, &out_len, 1);
    if (!out || strncmp(out, "ERROR: timeout", 14) != 0) {
      fprintf(stderr, "expected ERROR: timeout, rc=%d out=%s\n", rc, out ? out : "(null)");
      free(out);
      config_free(&c);
      return 1;
    }
    (void)rc;
    free(out);
    out = NULL;
  }

  config_free(&c);
  printf("ok\n");
  return 0;
}
