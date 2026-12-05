/* 审批、运行记录、失败后续跑。 */
#include "config.h"
#include "dag.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fails;

static void expect(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL %s\n", msg);
    g_fails++;
  }
}

static int feed_stdin(const char *text) {
  int fds[2];
  if (pipe(fds) != 0) return -1;
  if (write(fds[1], text, strlen(text)) < 0) return -1;
  close(fds[1]);
  if (dup2(fds[0], STDIN_FILENO) < 0) return -1;
  if (fds[0] != STDIN_FILENO) close(fds[0]);
  return 0;
}

static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb");
  long n;
  char *buf;
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  n = ftell(f);
  if (n < 0) {
    fclose(f);
    return NULL;
  }
  rewind(f);
  buf = malloc((size_t)n + 1);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    fclose(f);
    return NULL;
  }
  buf[n] = '\0';
  fclose(f);
  return buf;
}

/* 在记录目录里找是否出现某段文本。 */
static int record_contains(const char *dir, const char *needle) {
  DIR *d = opendir(dir);
  struct dirent *ent;
  if (!d) return 0;
  while ((ent = readdir(d)) != NULL) {
    char path[512];
    char *body;
    size_t len;
    if (ent->d_name[0] == '.') continue;
    len = strlen(ent->d_name);
    if (len < 6 || strcmp(ent->d_name + len - 6, ".jsonl") != 0) continue;
    snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
    body = read_file(path);
    if (body && strstr(body, needle)) {
      free(body);
      closedir(d);
      return 1;
    }
    free(body);
  }
  closedir(d);
  return 0;
}

int main(void) {
  agent_config_t c;
  char *out = NULL;
  char *body;
  char recdir[] = "/tmp/neo-govern-XXXXXX";
  const char *made;

  unsetenv("NEO_APPROVE");
  unlink("tests/fixtures/govern.out");
  unlink("tests/fixtures/govern.flag");
  unlink("tests/fixtures/govern-write.txt");

  config_init(&c);
  expect(c.dag_runtime.approve == 0, "approve default off");
  expect(c.dag_runtime.resume == 0, "resume default off");
  expect(c.dag_runtime.record_dir == NULL, "record_dir default empty");
  if (config_load_file(&c, "tests/fixtures/dag_govern.json5") != 0) {
    fprintf(stderr, "FAIL load dag_govern.json5\n");
    return 1;
  }
  expect(c.dag_runtime.approve == 1, "approve parsed");
  expect(c.dag_runtime.resume == 1, "resume parsed");
  expect(c.dag_runtime.record_dir && strcmp(c.dag_runtime.record_dir, "tests/fixtures/govern-runs") == 0,
         "record_dir parsed");

  made = mkdtemp(recdir);
  expect(made != NULL, "mkdtemp");
  if (!made) {
    config_free(&c);
    return 1;
  }
  free(c.dag_runtime.record_dir);
  c.dag_runtime.record_dir = strdup(made);
  c.dag_runtime.approve = 0;

  expect(dag_run(&c, "govern_resume", &out, 0) != 0, "first run fails on second step");
  free(out);
  out = NULL;
  body = read_file("tests/fixtures/govern.out");
  expect(body && strcmp(body, "ok\n") == 0, "only the successful step wrote");
  free(body);

  expect(dag_run(&c, "govern_resume", &out, 0) == 0, "resume completes");
  free(out);
  out = NULL;
  body = read_file("tests/fixtures/govern.out");
  expect(body && strcmp(body, "ok\nresumed\n") == 0, "resumed skips the first side effect");
  free(body);
  expect(record_contains(made, "\"capability\":\"govern_ok\""), "record names the capability");
  expect(record_contains(made, "\"effect\":\"exec\""), "record names the effect");
  expect(record_contains(made, "\"user\":"), "record names the user");

  c.dag_runtime.approve = 1;
  c.dag_runtime.resume = 0;
  expect(dag_run(&c, "govern_read", &out, 0) == 0, "read effect does not wait for approval");
  free(out);
  out = NULL;

  expect(feed_stdin("n\n") == 0, "pipe deny");
  expect(dag_run(&c, "govern_write", &out, 0) != 0, "denied write fails the step");
  free(out);
  out = NULL;
  expect(access("tests/fixtures/govern-write.txt", F_OK) != 0, "denied write creates no file");

  expect(feed_stdin("y\n") == 0, "pipe allow");
  expect(dag_run(&c, "govern_write", &out, 0) == 0, "approved write runs");
  free(out);
  body = read_file("tests/fixtures/govern-write.txt");
  expect(body && strcmp(body, "hi") == 0, "approved write content");
  free(body);

  unlink("tests/fixtures/govern.out");
  unlink("tests/fixtures/govern.flag");
  unlink("tests/fixtures/govern-write.txt");
  config_free(&c);
  if (g_fails) {
    fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  printf("ok\n");
  return 0;
}
