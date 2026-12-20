#include "agent_tools.h"
#include "capability_matrix.h"
#include "config.h"
#include "mcp_stdio.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FAIL(msg)                          \
  do {                                     \
    fprintf(stderr, "FAIL: %s\n", (msg));  \
    return 1;                              \
  } while (0)

static int expect_strstr(const char *hay, const char *needle, const char *label) {
  if (!hay || !strstr(hay, needle)) {
    fprintf(stderr, "FAIL: %s missing '%s': %s\n", label, needle, hay ? hay : "(null)");
    return 1;
  }
  return 0;
}

static int test_empty_and_basics(void) {
  capability_matrix_t m;
  char *json;
  char *listing;

  capability_matrix_init(&m);
  if (m.count != 0) FAIL("expected empty");
  if (capability_matrix_find(&m, "read_file") != NULL) FAIL("find on empty");
  json = capability_matrix_tools_json(&m);
  if (!json || strcmp(json, "[]") != 0) {
    free(json);
    FAIL("tools_json expected []");
  }
  free(json);
  listing = capability_matrix_prompt_listing(&m);
  if (!listing || !strstr(listing, "none")) {
    free(listing);
    FAIL("listing expected none");
  }
  free(listing);
  capability_matrix_free(&m);
  return 0;
}

static int test_build_schema_fixture(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char *json;
  char *listing;
  const cap_row_t *row;

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_commands_schema.json5") != 0)
    FAIL("load schema fixture");
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build_from_config");
  }

  row = capability_matrix_find(&m, "read_file");
  if (!row || row->source != CAP_SRC_BUILTIN || row->effect != CAP_EFFECT_READ ||
      row->builtin_id != CAP_BUILTIN_READ_FILE)
    FAIL("read_file metadata");

  row = capability_matrix_find(&m, "write_file");
  if (!row || row->effect != CAP_EFFECT_WRITE) FAIL("write_file effect");

  row = capability_matrix_find(&m, "grep");
  if (!row || row->builtin_id != CAP_BUILTIN_GREP) FAIL("grep row");

  row = capability_matrix_find(&m, "stat");
  if (!row || row->effect != CAP_EFFECT_READ || row->builtin_id != CAP_BUILTIN_STAT)
    FAIL("stat row");
  row = capability_matrix_find(&m, "mkdir");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_MKDIR)
    FAIL("mkdir row");
  row = capability_matrix_find(&m, "append_file");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_APPEND_FILE)
    FAIL("append_file row");
  row = capability_matrix_find(&m, "edit_file");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_EDIT_FILE)
    FAIL("edit_file row");
  row = capability_matrix_find(&m, "glob");
  if (!row || row->effect != CAP_EFFECT_READ || row->builtin_id != CAP_BUILTIN_GLOB)
    FAIL("glob row");
  row = capability_matrix_find(&m, "delete_file");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_DELETE_FILE)
    FAIL("delete_file row");
  row = capability_matrix_find(&m, "copy_file");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_COPY_FILE)
    FAIL("copy_file row");
  row = capability_matrix_find(&m, "move_file");
  if (!row || row->effect != CAP_EFFECT_WRITE || row->builtin_id != CAP_BUILTIN_MOVE_FILE)
    FAIL("move_file row");
  row = capability_matrix_find(&m, "find_symbol");
  if (!row || row->effect != CAP_EFFECT_READ || row->builtin_id != CAP_BUILTIN_FIND_SYMBOL)
    FAIL("find_symbol row");
  row = capability_matrix_find(&m, "find_references");
  if (!row || row->effect != CAP_EFFECT_READ || row->builtin_id != CAP_BUILTIN_FIND_REFERENCES)
    FAIL("find_references row");

  if (capability_matrix_find(&m, "http_get")) FAIL("http_get should be absent");
  if (capability_matrix_find(&m, "run_command")) FAIL("run_command absent when shell off");

  row = capability_matrix_find(&m, "schema_echo");
  if (!row || row->source != CAP_SRC_COMMAND || row->effect != CAP_EFFECT_EXEC || !row->command)
    FAIL("schema_echo command metadata");
  if (!row->parameters_json || !strstr(row->parameters_json, "properties"))
    FAIL("schema_echo parameters");

  json = capability_matrix_tools_json(&m);
  if (!json || expect_strstr(json, "\"type\":\"function\"", "tools_json shape") ||
      expect_strstr(json, "schema_echo", "tools_json name") ||
      expect_strstr(json, "\"msg\"", "tools_json msg")) {
    free(json);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(json);

  listing = capability_matrix_prompt_listing(&m);
  if (!listing || !strstr(listing, "schema_echo") || !strstr(listing, "command") ||
      !strstr(listing, "builtin") || !strstr(listing, "domain × effect × place") ||
      !strstr(listing, "fs × read × local")) {
    free(listing);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("listing labels");
  }
  free(listing);

  {
    char hint[512];
    int expanded = capability_tensor_expand(&m, "read_file", hint, sizeof(hint));
    if (expanded < 1 || !strstr(hint, "write_file") || !strstr(hint, "不要停")) {
      fprintf(stderr, "FAIL tensor expand: %s\n", hint);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
  }

  /* disabled row omitted from OpenAI tools JSON */
  row = capability_matrix_find(&m, "write_file");
  ((cap_row_t *)row)->enabled = 0;
  json = capability_matrix_tools_json(&m);
  if (!json || strstr(json, "write_file") || !strstr(json, "read_file")) {
    free(json);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("disabled row should omit write_file only");
  }
  free(json);

  {
    char *cap = NULL;
    size_t cap_sz = 0;
    FILE *mem = open_memstream(&cap, &cap_sz);
    int w;
    if (!mem) {
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("open_memstream");
    }
    w = capability_warn_tool_truncation(20, 16, mem);
    fclose(mem);
    if (!w || !cap || !strstr(cap, "truncated")) {
      free(cap);
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("truncation warn");
    }
    free(cap);
    if (capability_warn_tool_truncation(3, 16, stderr) != 0) {
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("unexpected warn");
    }
  }

  capability_matrix_free(&m);
  config_free(&conf);
  return 0;
}

static int test_matrix_disabled(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char *json;

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_matrix_off.json5") != 0)
    FAIL("load matrix_off");
  if (conf.tools.enabled) FAIL("expected enabled=false");
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build disabled");
  }
  if (m.count != 0 || capability_matrix_find(&m, "read_file") ||
      capability_matrix_find(&m, "should_not_appear")) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("disabled matrix should be empty");
  }
  json = capability_matrix_tools_json(&m);
  if (!json || strcmp(json, "[]") != 0) {
    free(json);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("disabled tools_json");
  }
  free(json);
  capability_matrix_free(&m);
  config_free(&conf);
  return 0;
}

static int test_http_policy(void) {
  capability_matrix_t m;
  agent_config_t conf;
  const cap_row_t *row;
  char root[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_http_on.json5") != 0)
    FAIL("load http fixture");
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build http");
  }
  row = capability_matrix_find(&m, "http_get");
  if (!row || row->effect != CAP_EFFECT_NETWORK || row->builtin_id != CAP_BUILTIN_HTTP_GET) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("http_get row");
  }

  if (!realpath(".", root)) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("realpath");
  }
  /* allowlist reject — no network needed */
  if (neo_dispatch_tool(&conf, root, "http_get", "{\"url\":\"https://evil.example/x\"}", &out,
                        &out_len, 0) != 0) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("http_get dispatch");
  }
  if (!out || !strstr(out, "ERROR") || !strstr(out, "allow")) {
    fprintf(stderr, "FAIL: http allowlist: %s\n", out ? out : "(null)");
    free(out);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);

  capability_matrix_free(&m);
  config_free(&conf);
  return 0;
}

static int test_add_mcp_row(void) {
  capability_matrix_t m;
  const cap_row_t *row;
  char *listing;

  capability_matrix_init(&m);
  if (capability_matrix_add_mcp(&m, "mcp_unit_ping", "unit ping",
                                "{\"type\":\"object\"}", "unit", "ping") != 0)
    FAIL("add_mcp");
  row = capability_matrix_find(&m, "mcp_unit_ping");
  if (!row || row->source != CAP_SRC_MCP || !row->mcp_server || strcmp(row->mcp_server, "unit") ||
      !row->mcp_tool || strcmp(row->mcp_tool, "ping")) {
    capability_matrix_free(&m);
    FAIL("add_mcp metadata");
  }
  /* duplicate name is soft-skip */
  if (capability_matrix_add_mcp(&m, "mcp_unit_ping", "dup", "{}", "unit", "ping") != 0) {
    capability_matrix_free(&m);
    FAIL("dup add_mcp");
  }
  if (m.count != 1) {
    capability_matrix_free(&m);
    FAIL("dup should not grow count");
  }
  listing = capability_matrix_prompt_listing(&m);
  if (!listing || !strstr(listing, "mcp_unit_ping") || !strstr(listing, "mcp")) {
    free(listing);
    capability_matrix_free(&m);
    FAIL("mcp listing");
  }
  free(listing);
  capability_matrix_free(&m);
  return 0;
}

static int test_dispatch_builtins(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char root[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;
  const char *tmp_rel = "tests/fixtures/_cap_matrix_tmp.txt";
  const char *mark = "CAP_MATRIX_MARK_42";

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_commands_schema.json5") != 0)
    FAIL("load for dispatch");
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build for dispatch");
  }
  if (!realpath(".", root)) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("realpath");
  }

  {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"path\":\"%s\",\"content\":\"%s\\nline2\\n\"}", tmp_rel, mark);
    if (neo_dispatch_tool(&conf, root, "write_file", args, &out, &out_len, 0) != 0) {
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("write_file");
    }
    free(out);
    out = NULL;
  }

  {
    char args[256];
    snprintf(args, sizeof(args), "{\"path\":\"%s\"}", tmp_rel);
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0) {
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("read_file");
    }
    if (!out || !strstr(out, mark)) {
      fprintf(stderr, "FAIL: read_file content: %s\n", out ? out : "(null)");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
  }

  if (neo_dispatch_tool(&conf, root, "list_dir", "{\"path\":\"tests/fixtures\"}", &out, &out_len, 0) !=
      0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("list_dir");
  }
  if (!out || !strstr(out, "tools_commands_schema.json5")) {
    fprintf(stderr, "FAIL: list_dir: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;

  {
    char args[256];
    snprintf(args, sizeof(args), "{\"pattern\":\"%s\",\"path\":\"tests/fixtures\"}", mark);
    if (neo_dispatch_tool(&conf, root, "grep", args, &out, &out_len, 0) != 0) {
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("grep");
    }
    if (!out || !strstr(out, mark)) {
      fprintf(stderr, "FAIL: grep: %s\n", out ? out : "(null)");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
  }

  /* mkdir (parents) + append_file + stat */
  if (neo_dispatch_tool(&conf, root, "mkdir",
                        "{\"path\":\"tests/fixtures/_cap_mkdir_nest/a\",\"parents\":true}", &out,
                        &out_len, 0) != 0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("mkdir");
  }
  if (!out || strcmp(out, "ok") != 0) {
    fprintf(stderr, "FAIL: mkdir: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;

  if (neo_dispatch_tool(&conf, root, "append_file",
                        "{\"path\":\"tests/fixtures/_cap_mkdir_nest/a/note.txt\",\"content\":\"A\"}",
                        &out, &out_len, 0) != 0) {
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("append_file 1");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "append_file",
                        "{\"path\":\"tests/fixtures/_cap_mkdir_nest/a/note.txt\",\"content\":\"B\"}",
                        &out, &out_len, 0) != 0) {
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("append_file 2");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "read_file",
                        "{\"path\":\"tests/fixtures/_cap_mkdir_nest/a/note.txt\"}", &out,
                        &out_len, 0) != 0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("read after append");
  }
  if (!out || strcmp(out, "AB") != 0) {
    fprintf(stderr, "FAIL: append content: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;

  if (neo_dispatch_tool(&conf, root, "stat",
                        "{\"path\":\"tests/fixtures/_cap_mkdir_nest/a/note.txt\"}", &out,
                        &out_len, 0) != 0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("stat");
  }
  if (!out || !strstr(out, "type: file") || !strstr(out, "size:")) {
    fprintf(stderr, "FAIL: stat: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;
  unlink("tests/fixtures/_cap_mkdir_nest/a/note.txt");
  rmdir("tests/fixtures/_cap_mkdir_nest/a");
  rmdir("tests/fixtures/_cap_mkdir_nest");

  if (neo_dispatch_tool(&conf, root, "read_file", "{\"path\":\"../etc/passwd\"}", &out, &out_len, 0) !=
      0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("escape dispatch");
  }
  if (!out || !strstr(out, "ERROR") || !strstr(out, "path")) {
    fprintf(stderr, "FAIL: path escape: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;

  {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"path\":\"%s\",\"old_string\":\"%s\",\"new_string\":\"EDITED\"}", tmp_rel, mark);
    if (neo_dispatch_tool(&conf, root, "edit_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ok replacements=1")) {
      fprintf(stderr, "FAIL: edit_file: %s\n", out ? out : "(null)");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args), "{\"path\":\"%s\"}", tmp_rel);
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "EDITED")) {
      fprintf(stderr, "FAIL: edit_file readback: %s\n", out ? out : "(null)");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
  }
  {
    /* 按行号替换：长文件里逐字匹配容易对不上，行号是更稳的锚点。 */
    char args[384];
    if (neo_dispatch_tool(&conf, root, "write_file",
                          "{\"path\":\"tests/fixtures/_cap_range_edit.txt\",\"content\":"
                          "\"l1\\nl2\\nl3\\nl4\\nl5\\n\"}",
                          &out, &out_len, 0) != 0) {
      fprintf(stderr, "FAIL: line edit setup\n");
      free(out);
      unlink("tests/fixtures/_cap_range_edit.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args),
             "{\"path\":\"tests/fixtures/_cap_range_edit.txt\",\"start_line\":2,\"end_line\":4,"
             "\"content\":\"X\\nY\\n\"}");
    if (neo_dispatch_tool(&conf, root, "edit_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ok replaced lines 2-4")) {
      fprintf(stderr, "FAIL: line edit: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_range_edit.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args), "{\"path\":\"tests/fixtures/_cap_range_edit.txt\"}");
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "l1") || !strstr(out, "X") || !strstr(out, "Y") || !strstr(out, "l5") ||
        strstr(out, "l2") || strstr(out, "l4")) {
      fprintf(stderr, "FAIL: line edit readback: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_range_edit.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    /* 越界要报错，不能静默写坏文件。 */
    snprintf(args, sizeof(args),
             "{\"path\":\"tests/fixtures/_cap_range_edit.txt\",\"start_line\":99,\"end_line\":99,"
             "\"content\":\"nope\\n\"}");
    if (neo_dispatch_tool(&conf, root, "edit_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ERROR: start_line")) {
      fprintf(stderr, "FAIL: line edit out of range: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_range_edit.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    unlink("tests/fixtures/_cap_range_edit.txt");
  }
  {
    /* 分段读：大文件不必整读，offset/limit 只回指定行。 */
    char args[256];
    if (neo_dispatch_tool(&conf, root, "write_file",
                          "{\"path\":\"tests/fixtures/_cap_range.txt\",\"content\":"
                          "\"L0zero\\nL1one\\nL2two\\nL3three\\nL4four\\n\"}",
                          &out, &out_len, 0) != 0) {
      fprintf(stderr, "FAIL: range setup\n");
      free(out);
      unlink("tests/fixtures/_cap_range.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args),
             "{\"path\":\"tests/fixtures/_cap_range.txt\",\"offset\":1,\"limit\":2}");
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "L1one") || !strstr(out, "L2two") || strstr(out, "L0zero") ||
        strstr(out, "L3three")) {
      fprintf(stderr, "FAIL: ranged read: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_range.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    /* 越界要给出可操作的提示，而不是空返回。 */
    snprintf(args, sizeof(args), "{\"path\":\"tests/fixtures/_cap_range.txt\",\"offset\":99}");
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ERROR: offset")) {
      fprintf(stderr, "FAIL: ranged read out of range: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_range.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    unlink("tests/fixtures/_cap_range.txt");
  }
  {
    /* apply_patch：多文件原子性 —— 第二个编辑失败时，第一个文件必须保持原样。 */
    char args[768];
    if (neo_dispatch_tool(&conf, root, "write_file",
                          "{\"path\":\"tests/fixtures/_cap_patch_a.txt\",\"content\":\"AAA\\n\"}",
                          &out, &out_len, 0) != 0 ||
        neo_dispatch_tool(&conf, root, "write_file",
                          "{\"path\":\"tests/fixtures/_cap_patch_b.txt\",\"content\":\"BBB\\n\"}",
                          &out, &out_len, 0) != 0) {
      fprintf(stderr, "FAIL: apply_patch setup\n");
      free(out);
      unlink("tests/fixtures/_cap_patch_a.txt");
      unlink("tests/fixtures/_cap_patch_b.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args),
             "{\"edits\":[{\"path\":\"tests/fixtures/_cap_patch_a.txt\",\"old_string\":\"AAA\","
             "\"new_string\":\"a11\"},{\"path\":\"tests/fixtures/_cap_patch_b.txt\","
             "\"old_string\":\"BBB\",\"new_string\":\"b22\"}]}");
    if (neo_dispatch_tool(&conf, root, "apply_patch", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ok files=2")) {
      fprintf(stderr, "FAIL: apply_patch ok case: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_patch_a.txt");
      unlink("tests/fixtures/_cap_patch_b.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    /* 第二条编辑的 old_string 不存在：整批放弃，a 文件仍是 a11。 */
    snprintf(args, sizeof(args),
             "{\"edits\":[{\"path\":\"tests/fixtures/_cap_patch_a.txt\",\"old_string\":\"a11\","
             "\"new_string\":\"MUST_NOT_APPLY\"},{\"path\":\"tests/fixtures/_cap_patch_b.txt\","
             "\"old_string\":\"NOPE\",\"new_string\":\"x\"}]}");
    if (neo_dispatch_tool(&conf, root, "apply_patch", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "ERROR")) {
      fprintf(stderr, "FAIL: apply_patch should fail: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_patch_a.txt");
      unlink("tests/fixtures/_cap_patch_b.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args), "{\"path\":\"tests/fixtures/_cap_patch_a.txt\"}");
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "a11") || strstr(out, "MUST_NOT_APPLY")) {
      fprintf(stderr, "FAIL: apply_patch not atomic: %s\n", out ? out : "(null)");
      free(out);
      unlink("tests/fixtures/_cap_patch_a.txt");
      unlink("tests/fixtures/_cap_patch_b.txt");
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    unlink("tests/fixtures/_cap_patch_a.txt");
    unlink("tests/fixtures/_cap_patch_b.txt");
  }
  if (neo_dispatch_tool(&conf, root, "glob",
                        "{\"pattern\":\"_cap_matrix_tmp.txt\",\"path\":\"tests/fixtures\"}", &out,
                        &out_len, 0) != 0 ||
      !out || !strstr(out, "_cap_matrix_tmp.txt")) {
    fprintf(stderr, "FAIL: glob: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  out = NULL;
  {
    char args[256];
    char big[80];
    int saved = conf.tools.offload_bytes;
    memset(big, 'Z', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    snprintf(args, sizeof(args), "{\"path\":\"%s\",\"content\":\"%s\"}", tmp_rel, big);
    conf.tools.offload_bytes = 32;
    if (neo_dispatch_tool(&conf, root, "write_file", args, &out, &out_len, 0) != 0) {
      fprintf(stderr, "FAIL: offload setup write\n");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(out);
    out = NULL;
    snprintf(args, sizeof(args), "{\"path\":\"%s\"}", tmp_rel);
    if (neo_dispatch_tool(&conf, root, "read_file", args, &out, &out_len, 0) != 0 || !out ||
        !strstr(out, "OFFLOADED:")) {
      fprintf(stderr, "FAIL: offload: %s\n", out ? out : "(null)");
      free(out);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    {
      const char *p = strstr(out, "OFFLOADED: ");
      char spill[PATH_MAX];
      size_t i = 0;
      if (p) p += strlen("OFFLOADED: ");
      while (p && *p && *p != '\n' && i + 1 < sizeof(spill)) spill[i++] = *p++;
      spill[i] = '\0';
      if (spill[0]) unlink(spill);
    }
    free(out);
    out = NULL;
    conf.tools.offload_bytes = saved;
  }

  neo_tool_trace_reset();
  {
    char args[512];
    char *joined;
    snprintf(args, sizeof(args),
             "{\"path\":\"%s\",\"content\":\"trace-body\\n\"}", tmp_rel);
    if (neo_dispatch_tool(&conf, root, "write_file", args, &out, &out_len, 0) != 0) {
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      FAIL("trace write");
    }
    free(out);
    out = NULL;
    joined = neo_tool_outputs_joined();
    if (!joined || !strstr(joined, "ok") || strstr(joined, "结果")) {
      fprintf(stderr, "FAIL: joined tool output: %s\n", joined ? joined : "(null)");
      free(joined);
      unlink(tmp_rel);
      capability_matrix_free(&m);
      config_free(&conf);
      return 1;
    }
    free(joined);
  }

  if (neo_dispatch_tool(&conf, root, "no_such_tool", "{}", &out, &out_len, 0) != 0) {
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("unknown tool dispatch");
  }
  if (!out || !strstr(out, "unknown tool")) {
    fprintf(stderr, "FAIL: unknown tool msg: %s\n", out ? out : "(null)");
    free(out);
    unlink(tmp_rel);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);

  unlink(tmp_rel);
  capability_matrix_free(&m);
  config_free(&conf);
  return 0;
}

static int test_shell_and_mcp(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char root[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_commands_schema.json5") != 0)
    FAIL("reload schema");
  conf.tools.shell_enabled = 1;
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build shell");
  }
  if (!capability_matrix_find(&m, "run_command")) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("missing run_command");
  }
  if (!realpath(".", root)) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("realpath");
  }
  if (neo_dispatch_tool(&conf, root, "run_command",
                        "{\"argv\":[\"tests/fixtures/bin/echo-argv.sh\",\"hi\"]}", &out,
                        &out_len, 0) != 0) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("run_command");
  }
  if (!out || !strstr(out, "hi")) {
    fprintf(stderr, "FAIL: run_command: %s\n", out ? out : "(null)");
    free(out);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  capability_matrix_free(&m);
  config_free(&conf);

  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_mcp_stdio.json5") != 0)
    FAIL("load mcp");
  if (conf.tools.mcp_server_count < 1) {
    config_free(&conf);
    FAIL("mcp_servers");
  }
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("mcp build");
  }
  if (!capability_matrix_find(&m, "mcp_mock_echo")) {
    capability_matrix_free(&m);
    config_free(&conf);
    mcp_stdio_shutdown_all();
    FAIL("mcp_mock_echo");
  }
  if (!realpath(".", root)) {
    capability_matrix_free(&m);
    config_free(&conf);
    mcp_stdio_shutdown_all();
    FAIL("realpath mcp");
  }
  if (neo_dispatch_tool(&conf, root, "mcp_mock_echo", "{\"text\":\"hi\"}", &out, &out_len, 0) != 0) {
    capability_matrix_free(&m);
    config_free(&conf);
    mcp_stdio_shutdown_all();
    FAIL("mcp dispatch");
  }
  if (!out || !strstr(out, "hi")) {
    fprintf(stderr, "FAIL: mcp echo: %s\n", out ? out : "(null)");
    free(out);
    capability_matrix_free(&m);
    config_free(&conf);
    mcp_stdio_shutdown_all();
    return 1;
  }
  free(out);
  capability_matrix_free(&m);
  config_free(&conf);
  mcp_stdio_shutdown_all();
  return 0;
}

static int test_cap_dir_and_propose(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char root[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;
  const char *prop = "tests/fixtures/cap_pack/proposed/unit_prop.json5";

  unlink(prop);
  config_init(&conf);
  if (config_load_file(&conf, "tests/fixtures/tools_cap_dir.json5") != 0)
    FAIL("load cap dir fixture");
  if (conf.tools.command_count < 1 || !conf.tools.commands[0].name ||
      strcmp(conf.tools.commands[0].name, "dir_echo") != 0) {
    config_free(&conf);
    FAIL("directory command not loaded");
  }
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) {
    config_free(&conf);
    FAIL("build cap dir matrix");
  }
  if (!capability_matrix_find(&m, "dir_echo")) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("dir_echo missing from matrix");
  }
  if (!capability_matrix_find(&m, "propose_capability")) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("propose_capability missing");
  }
  if (!realpath(".", root)) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("realpath");
  }
  if (neo_dispatch_tool(
          &conf, root, "propose_capability",
          "{\"name\":\"unit_prop\",\"description\":\"unit proposed\",\"argv\":[\"./tests/fixtures/bin/"
          "echo-argv.sh\"]}",
          &out, &out_len, 0) != 0) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("propose dispatch");
  }
  if (!out || !strstr(out, "proposed:") || !strstr(out, "Not loaded")) {
    fprintf(stderr, "FAIL: propose msg: %s\n", out ? out : "(null)");
    free(out);
    capability_matrix_free(&m);
    config_free(&conf);
    return 1;
  }
  free(out);
  if (access(prop, R_OK) != 0) {
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("proposed file missing");
  }
  /* proposed must not appear in matrix this session */
  if (capability_matrix_find(&m, "unit_prop")) {
    unlink(prop);
    capability_matrix_free(&m);
    config_free(&conf);
    FAIL("proposed should not be live");
  }
  unlink(prop);
  capability_matrix_free(&m);
  config_free(&conf);
  return 0;
}

static int test_memory_add_row_and_dispatch(void) {
  agent_config_t conf;
  capability_matrix_t m;
  char *out = NULL;
  size_t out_len = 0;
  char store[] = "tests/fixtures/.tmp_memory_add.vdb";
  char tp[512];

  unlink(store);
  snprintf(tp, sizeof(tp), "%s.txts", store);
  unlink(tp);

  config_init(&conf);
  conf.tools.enabled = 1;
  conf.tools.root = strdup(".");
  conf.memory.vector_enabled = 1;
  conf.memory.vector_store = strdup(store);
  conf.memory.vector_dims = 32;
  conf.memory.vector_top_k = 3;

  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) FAIL("build");
  if (!capability_matrix_find(&m, "memory_add")) FAIL("memory_add missing");
  capability_matrix_free(&m);

  if (neo_dispatch_tool(&conf, ".", "memory_add", "{\"text\":\"remember dark mode prefs\"}", &out,
                        &out_len, 0) != 0)
    FAIL("dispatch");
  if (!out || !strstr(out, "OK")) {
    free(out);
    FAIL("dispatch result");
  }
  free(out);
  free(conf.tools.root);
  free(conf.memory.vector_store);
  unlink(store);
  unlink(tp);
  return 0;
}

static void write_bytes(const char *path, const void *data, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f) return;
  fwrite(data, 1, n, f);
  fclose(f);
}

/* 只写 stored 成员的最小 ZIP，供 xlsx 抽取测试使用。 */
static int write_stored_zip(const char *path, const char *name, const char *body) {
  FILE *f = fopen(path, "wb");
  unsigned namelen = (unsigned)strlen(name);
  unsigned len = (unsigned)strlen(body);
  unsigned char local[30] = {0};
  unsigned char central[46] = {0};
  unsigned char end[22] = {0};
  if (!f) return -1;
  local[0] = 0x50; local[1] = 0x4b; local[2] = 0x03; local[3] = 0x04;
  local[26] = (unsigned char)namelen;
  local[18] = (unsigned char)len; local[22] = (unsigned char)len;
  fwrite(local, 1, 30, f);
  fwrite(name, 1, namelen, f);
  fwrite(body, 1, len, f);
  central[0] = 0x50; central[1] = 0x4b; central[2] = 0x01; central[3] = 0x02;
  central[28] = (unsigned char)namelen;
  central[20] = (unsigned char)len; central[24] = (unsigned char)len;
  fwrite(central, 1, 46, f);
  fwrite(name, 1, namelen, f);
  end[0] = 0x50; end[1] = 0x4b; end[2] = 0x05; end[3] = 0x06;
  end[8] = 1; end[10] = 1;
  end[12] = (unsigned char)(46 + namelen);
  end[16] = (unsigned char)(30 + namelen + len);
  fwrite(end, 1, 22, f);
  fclose(f);
  return 0;
}

static int test_web_and_document(void) {
  capability_matrix_t m;
  agent_config_t conf;
  char root[PATH_MAX];
  char *out = NULL;
  size_t out_len = 0;
  const char *pdf =
      "%PDF-1.1\n1 0 obj<<>>endobj\nstream\nBT (HelloDoc) Tj ET\nendstream\n%%EOF\n";
  unsigned char png[24] = {
      0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
      0, 0, 0, 2, 0, 0, 0, 3};

  config_init(&conf);
  conf.tools.enabled = 1;
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) FAIL("build default");
  if (capability_matrix_find(&m, "web_search") || capability_matrix_find(&m, "web_fetch"))
    FAIL("web tools should be absent by default");
  if (!capability_matrix_find(&m, "read_document")) FAIL("read_document missing");
  capability_matrix_free(&m);

  conf.tools.web_search_enabled = 1;
  conf.tools.web_fetch_enabled = 1;
  capability_matrix_init(&m);
  if (capability_matrix_build_from_config(&m, &conf) != 0) FAIL("build web");
  if (!capability_matrix_find(&m, "web_search") || !capability_matrix_find(&m, "web_fetch"))
    FAIL("web tools missing when enabled");
  capability_matrix_free(&m);

  if (!realpath(".", root)) FAIL("realpath");
  if (neo_dispatch_tool(&conf, root, "web_fetch", "{\"url\":\"http://example.com\"}", &out, &out_len, 0) != 0)
    FAIL("web_fetch http dispatch");
  if (!out || !strstr(out, "https")) {
    free(out);
    FAIL("web_fetch should reject http");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "web_fetch", "{\"url\":\"https://localhost/\"}", &out, &out_len, 0) != 0)
    FAIL("web_fetch localhost dispatch");
  if (!out || !strstr(out, "public")) {
    free(out);
    FAIL("web_fetch should reject localhost");
  }
  free(out);
  out = NULL;

  write_bytes("tests/fixtures/doc_hello.pdf", pdf, strlen(pdf));
  write_bytes("tests/fixtures/doc_pixel.png", png, sizeof(png));
  write_stored_zip("tests/fixtures/doc_sheet.xlsx", "xl/worksheets/sheet1.xml",
                   "<worksheet><sheetData><row><c><v>42</v></c></row></sheetData></worksheet>");
  if (neo_dispatch_tool(&conf, root, "read_document", "{\"path\":\"tests/fixtures/doc_hello.pdf\"}",
                        &out, &out_len, 0) != 0)
    FAIL("pdf dispatch");
  if (!out || !strstr(out, "HelloDoc")) {
    fprintf(stderr, "pdf out: %s\n", out ? out : "(null)");
    free(out);
    FAIL("pdf text");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "read_document", "{\"path\":\"tests/fixtures/doc_sheet.xlsx\"}",
                        &out, &out_len, 0) != 0)
    FAIL("xlsx dispatch");
  if (!out || !strstr(out, "42")) {
    fprintf(stderr, "xlsx out: %s\n", out ? out : "(null)");
    free(out);
    FAIL("xlsx text");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "read_document", "{\"path\":\"tests/fixtures/doc_pixel.png\"}",
                        &out, &out_len, 0) != 0)
    FAIL("png dispatch");
  if (!out || !strstr(out, "2x3") || !strstr(out, "cannot see")) {
    fprintf(stderr, "png out: %s\n", out ? out : "(null)");
    free(out);
    FAIL("png metadata");
  }
  free(out);
  if (neo_dispatch_tool(&conf, root, "write_file",
                        "{\"path\":\"tests/fixtures/_cap_copy_src.txt\",\"content\":\"copy-me\"}",
                        &out, &out_len, 0) != 0)
    FAIL("write copy src");
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "copy_file",
                        "{\"source\":\"tests/fixtures/_cap_copy_src.txt\",\"dest\":\"tests/fixtures/_cap_copy_dst.txt\"}",
                        &out, &out_len, 0) != 0)
    FAIL("copy_file");
  if (!out || strcmp(out, "ok") != 0) {
    free(out);
    FAIL("copy_file result");
  }
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "move_file",
                        "{\"source\":\"tests/fixtures/_cap_copy_dst.txt\",\"dest\":\"tests/fixtures/_cap_moved.txt\"}",
                        &out, &out_len, 0) != 0)
    FAIL("move_file");
  free(out);
  out = NULL;
  if (neo_dispatch_tool(&conf, root, "delete_file", "{\"path\":\"tests/fixtures/_cap_moved.txt\"}",
                        &out, &out_len, 0) != 0)
    FAIL("delete_file");
  if (!out || strcmp(out, "ok") != 0) {
    free(out);
    FAIL("delete_file result");
  }
  free(out);
  out = NULL;
  if (access("tests/fixtures/_cap_moved.txt", F_OK) == 0) FAIL("delete_file left the file");
  if (neo_dispatch_tool(&conf, root, "delete_file", "{\"path\":\"../outside.txt\"}", &out, &out_len, 0) != 0)
    FAIL("delete escape dispatch");
  if (!out || !strstr(out, "ERROR")) {
    free(out);
    FAIL("delete_file should reject ..");
  }
  free(out);
  if (neo_dispatch_tool(&conf, root, "find_symbol", "{\"name\":\"tool_find_symbol\",\"path\":\"src/capability/agent_tools.c\"}",
                        &out, &out_len, 0) != 0)
    FAIL("find_symbol");
  if (!out || !strstr(out, "tool_find_symbol")) {
    fprintf(stderr, "find_symbol out: %s\n", out ? out : "(null)");
    free(out);
    FAIL("find_symbol result");
  }
  free(out);
  out = NULL;
  unlink("tests/fixtures/_cap_copy_src.txt");
  unlink("tests/fixtures/doc_hello.pdf");
  unlink("tests/fixtures/doc_pixel.png");
  unlink("tests/fixtures/doc_sheet.xlsx");
  config_free(&conf);
  return 0;
}

int main(void) {
  if (test_empty_and_basics()) return 1;
  if (test_build_schema_fixture()) return 1;
  if (test_matrix_disabled()) return 1;
  if (test_http_policy()) return 1;
  if (test_add_mcp_row()) return 1;
  if (test_dispatch_builtins()) return 1;
  if (test_shell_and_mcp()) return 1;
  if (test_cap_dir_and_propose()) return 1;
  if (test_memory_add_row_and_dispatch()) return 1;
  if (test_web_and_document()) return 1;
  printf("ok\n");
  return 0;
}
