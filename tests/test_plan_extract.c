#include "plan.h"
#include "config.h"
#include "dag.h"
#include "dag_dir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int expect_contains(const char *hay, const char *needle, const char *label) {
  if (!hay || !strstr(hay, needle)) {
    fprintf(stderr, "FAIL %s: missing %s\n", label, needle);
    return 1;
  }
  return 0;
}

int main(void) {
  char *json = NULL;
  agent_config_t base, planned;
  char tmp[256];
  int fails = 0;
  const char *fenced =
      "Sure:\n```json\n"
      "{\"dags\":[{\"name\":\"planned\",\"steps\":["
      "{\"id\":\"a\",\"type\":\"llm\",\"prompt\":\"hello\"}]}]}"
      "\n```\n";
  const char *bare =
      "{\"dags\":[{\"name\":\"bare\",\"steps\":["
      "{\"id\":\"x\",\"type\":\"llm\",\"prompt\":\"x\"}]}]}";

  if (plan_extract_dags_json(fenced, &json) != 0) {
    fprintf(stderr, "extract fenced failed\n");
    return 1;
  }
  fails += expect_contains(json, "\"dags\"", "fenced");
  fails += expect_contains(json, "planned", "fenced");
  free(json);
  json = NULL;

  if (plan_extract_dags_json(bare, &json) != 0) {
    fprintf(stderr, "extract bare failed\n");
    return 1;
  }
  fails += expect_contains(json, "bare", "bare");
  free(json);
  json = NULL;

  if (plan_extract_dags_json("no json here", &json) == 0) {
    fprintf(stderr, "expected extract failure\n");
    free(json);
    return 1;
  }

  config_init(&base);
  base.model.base_url = strdup("http://127.0.0.1:9");
  base.model.name = strdup("test-model");
  base.model.api_key = strdup("k");
  base.model.max_tokens = 100;
  base.model.temperature = 0.0;
  base.tools.enabled = 0;
  base.tools.root = strdup(".");
  base.memory.path = strdup("MEMORY.md");
  base.memory.max_chars = 100;
  base.session_max_turns = 2;

  if (plan_materialize_config(&base, bare, &planned, tmp, sizeof(tmp)) != 0) {
    fprintf(stderr, "materialize failed\n");
    config_free(&base);
    return 1;
  }
  if (planned.dag_count < 1 || !planned.dags[0].name ||
      strcmp(planned.dags[0].name, "bare") != 0) {
    fprintf(stderr, "bad materialize name\n");
    config_free(&planned);
    config_free(&base);
    if (tmp[0]) unlink(tmp);
    return 1;
  }
  config_free(&planned);
  if (tmp[0]) unlink(tmp);

  {
    char *prompt = plan_build_system_prompt(&base, 10);
    if (!prompt || !strstr(prompt, "JSON") || !strstr(prompt, "10")) {
      fprintf(stderr, "prompt missing JSON/target\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    if (!strstr(prompt, "knowledge") || !strstr(prompt, "engineering")) {
      fprintf(stderr, "prompt missing knowledge/engineering routing\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    if (!strstr(prompt, "DAG catalog") || !strstr(prompt, "\"use\"")) {
      fprintf(stderr, "prompt missing DAG catalog / use preference\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    if (strstr(prompt, "Even for Q&A")) {
      fprintf(stderr, "prompt still forces Q&A team flow\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    if (!strstr(prompt, "acceptance") || !strstr(prompt, "budget") ||
        !strstr(prompt, "smallest valid plan")) {
      fprintf(stderr, "prompt missing goal-driven plan contract\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    if (!strstr(prompt, "Do not pad") && !strstr(prompt, "do not pad")) {
      fprintf(stderr, "prompt missing do-not-pad guidance\n");
      free(prompt);
      config_free(&base);
      return 1;
    }
    free(prompt);
  }

  {
    char *snapshot = plan_build_workspace_snapshot(&base, "fix Makefile test workflow", 7000);
    if (!snapshot || !strstr(snapshot, "Makefile") || !strstr(snapshot, "tests/") ||
        strstr(snapshot, "- .git/") != NULL) {
      fprintf(stderr, "workspace snapshot missing relevant paths or leaked ignored dirs: %s\n",
              snapshot ? snapshot : "(null)");
      free(snapshot);
      config_free(&base);
      return 1;
    }
    free(snapshot);
  }

  {
    const char *valid =
        "{\"plan\":{\"objective\":\"fix tests\",\"acceptance\":[\"make test passes\"],"
        "\"budget\":{\"max_steps\":2}},\"dags\":[{\"name\":\"p\",\"steps\":["
        "{\"id\":\"a\",\"type\":\"llm\",\"prompt\":\"x\"}]}]}";
    const char *missing_contract =
        "{\"dags\":[{\"name\":\"p\",\"steps\":[{\"id\":\"a\",\"type\":\"llm\",\"prompt\":\"x\"}]}]}";
    const char *over_budget =
        "{\"plan\":{\"objective\":\"fix\",\"acceptance\":[\"ok\"],"
        "\"budget\":{\"max_steps\":1}},\"dags\":[{\"name\":\"p\",\"steps\":["
        "{\"id\":\"a\",\"type\":\"llm\",\"prompt\":\"x\"},"
        "{\"id\":\"b\",\"type\":\"llm\",\"prompt\":\"y\",\"depends_on\":[\"a\"]}]}]}";
    const char *broken_flow =
        "{\"plan\":{\"objective\":\"merge\",\"acceptance\":[\"ok\"],"
        "\"budget\":{\"max_steps\":3}},\"dags\":[{\"name\":\"p\",\"steps\":["
        "{\"id\":\"read\",\"type\":\"llm\",\"prompt\":\"read\"},"
        "{\"id\":\"answer\",\"type\":\"llm\",\"prompt\":\"use {{steps.read}}\"}]}]}";
    char *error = NULL;
    if (plan_validate_contract(valid, 4, &error) != 0 || error) {
      fprintf(stderr, "valid goal contract rejected: %s\n", error ? error : "(null)");
      free(error);
      config_free(&base);
      return 1;
    }
    free(error);
    error = NULL;
    if (plan_validate_contract(missing_contract, 4, &error) == 0 || !error) {
      fprintf(stderr, "missing goal contract was accepted\n");
      free(error);
      config_free(&base);
      return 1;
    }
    free(error);
    error = NULL;
    if (plan_validate_contract(over_budget, 4, &error) == 0 || !error) {
      fprintf(stderr, "over-budget plan was accepted\n");
      free(error);
      config_free(&base);
      return 1;
    }
    free(error);
    error = NULL;
    if (plan_validate_contract(broken_flow, 4, &error) == 0 || !error ||
        !strstr(error, "depends_on")) {
      fprintf(stderr, "template reference without depends_on was accepted\n");
      free(error);
      config_free(&base);
      return 1;
    }
    free(error);
    if (plan_extract_dags_json(valid, &json) != 0 || !json || !strstr(json, "\"plan\"") ||
        !strstr(json, "\"plan_id\"") || !strstr(json, "goal-driven-v1")) {
      fprintf(stderr, "extract dropped plan contract metadata\n");
      free(json);
      config_free(&base);
      return 1;
    }
    free(json);
    json = NULL;
  }

  {
    char **names = NULL;
    int n = 0;
    if (plan_extract_use("```json\n{\"use\":[\"dir_count\"]}\n```", &names, &n) != 0 || n != 1 ||
        !names || strcmp(names[0], "dir_count") != 0) {
      fprintf(stderr, "extract use array failed\n");
      plan_free_use(names, n);
      config_free(&base);
      return 1;
    }
    plan_free_use(names, n);
    if (plan_extract_use("{\"use\":\"solo\"}", &names, &n) != 0 || n != 1 || strcmp(names[0], "solo")) {
      fprintf(stderr, "extract use string failed\n");
      plan_free_use(names, n);
      config_free(&base);
      return 1;
    }
    plan_free_use(names, n);
  }

  {
    char *tool_names[2];
    char *syn = NULL;
    tool_names[0] = (char *)"date_iso";
    tool_names[1] = (char *)"list_dir";
    syn = plan_dags_json_for_tools(tool_names, 2);
    if (!syn || !strstr(syn, "adhoc_tools") || !strstr(syn, "date_iso") || !strstr(syn, "list_dir")) {
      fprintf(stderr, "synthesize adhoc_tools failed: %s\n", syn ? syn : "(null)");
      free(syn);
      config_free(&base);
      return 1;
    }
    free(syn);
  }

  config_free(&base);

  {
    agent_config_t c;
    char *cat;
    config_init(&c);
    if (config_load_file(&c, "tests/fixtures/tools_dag_dir.json5") != 0) {
      fprintf(stderr, "load dag dir fixture failed\n");
      return 1;
    }
    if (!config_find_dag(&c, "dir_count")) {
      fprintf(stderr, "dir_count not loaded from dag_directory\n");
      config_free(&c);
      return 1;
    }
    cat = dag_dir_catalog_listing(&c);
    if (!cat || !strstr(cat, "dir_count") || !strstr(cat, "DAG:")) {
      fprintf(stderr, "catalog missing dir_count or DAG: prefix: %s\n", cat ? cat : "(null)");
      free(cat);
      config_free(&c);
      return 1;
    }
    free(cat);
    config_free(&c);
  }

  /* Task A1: catalog hint + unknown use 报告 */
  {
    agent_config_t c;
    dag_t *dags;
    char *hint;
    char *names[1];
    int nbad;
    config_init(&c);
    dags = calloc(3, sizeof(dag_t));
    if (!dags) {
      fprintf(stderr, "oom\n");
      return 1;
    }
    dags[0].name = strdup("alpha_dag");
    dags[1].name = strdup("beta_dag");
    dags[2].name = strdup("gamma_very_long_catalog_name_for_truncation_test");
    c.dags = dags;
    c.dag_count = 3;
    hint = plan_format_catalog_hint(&c, 2, 240);
    if (!hint || !strstr(hint, "alpha_dag") || !strstr(hint, "beta_dag") || !strstr(hint, "...")) {
      fprintf(stderr, "catalog hint max_names failed: %s\n", hint ? hint : "(null)");
      free(hint);
      config_free(&c);
      return 1;
    }
    free(hint);
    hint = plan_format_catalog_hint(&c, 16, 20);
    if (!hint || !strstr(hint, "...")) {
      fprintf(stderr, "catalog hint max_chars failed: %s\n", hint ? hint : "(null)");
      free(hint);
      config_free(&c);
      return 1;
    }
    free(hint);
    names[0] = "totally_unknown_xyz";
    nbad = plan_report_unknown_use_names(&c, "plan", names, 1);
    if (nbad != 1) {
      fprintf(stderr, "expected 1 unknown use, got %d\n", nbad);
      config_free(&c);
      return 1;
    }
    config_free(&c);
  }

  /* Task A2: requires 预检 — 缺能力须失败；矩阵内能力通过 */
  {
    agent_config_t c;
    dag_t dag;
    int n;
    config_init(&c);
    c.tools.enabled = 1;
    memset(&dag, 0, sizeof(dag));
    dag.name = "need_missing_cap";
    dag.requires = "[\"no_such_capability_xyz\"]";
    n = dag_check_requires(&c, "plan", &dag);
    if (n < 1) {
      fprintf(stderr, "expected missing requires to fail, got %d\n", n);
      config_free(&c);
      return 1;
    }
    dag.requires = "[\"list_dir\"]";
    n = dag_check_requires(&c, "plan", &dag);
    if (n != 0) {
      fprintf(stderr, "expected list_dir requires to pass, got %d\n", n);
      config_free(&c);
      return 1;
    }
    dag.requires = NULL;
    n = dag_check_requires(&c, "plan", &dag);
    if (n != 0) {
      fprintf(stderr, "expected empty requires to pass, got %d\n", n);
      config_free(&c);
      return 1;
    }
    dag.requires = "[\"list_dir\", \"no_such_capability_xyz\"]";
    n = dag_check_requires(&c, "run", &dag);
    if (n != 1) {
      fprintf(stderr, "expected 1 missing among mix, got %d\n", n);
      config_free(&c);
      return 1;
    }
    /* materialize 路径：缺 requires 须拒绝 */
    {
      agent_config_t planned;
      char tmp[256];
      const char *bad =
          "{\"dags\":[{\"name\":\"bad_req\",\"requires\":[\"no_such_capability_xyz\"],"
          "\"steps\":[{\"id\":\"a\",\"type\":\"llm\",\"prompt\":\"x\"}]}]}";
      tmp[0] = '\0';
      if (plan_materialize_config(&c, bad, &planned, tmp, sizeof(tmp)) == 0) {
        fprintf(stderr, "materialize should fail on missing requires\n");
        config_free(&planned);
        if (tmp[0]) unlink(tmp);
        config_free(&c);
        return 1;
      }
      if (tmp[0]) unlink(tmp);
    }
    config_free(&c);
  }

  /* Task A3: catalog_only 开关（env 优先于配置） */
  {
    agent_config_t c;
    char *prompt;
    config_init(&c);
    unsetenv("NEO_PLAN_CATALOG_ONLY");
    if (plan_catalog_only_enabled(&c) != 0) {
      fprintf(stderr, "default catalog_only should be off\n");
      return 1;
    }
    if (plan_ensure_invent_allowed(&c, "plan") != 0) {
      fprintf(stderr, "invent should be allowed by default\n");
      return 1;
    }
    c.plan.catalog_only = 1;
    if (plan_catalog_only_enabled(&c) != 1) {
      fprintf(stderr, "config catalog_only=1 not honored\n");
      return 1;
    }
    if (plan_ensure_invent_allowed(&c, "plan") == 0) {
      fprintf(stderr, "invent should be rejected when catalog_only\n");
      return 1;
    }
    prompt = plan_build_system_prompt(&c, 10);
    if (!prompt || !strstr(prompt, "CATALOG-ONLY") || !strstr(prompt, "MUST NOT invent")) {
      fprintf(stderr, "prompt missing catalog-only rules\n");
      free(prompt);
      config_free(&c);
      return 1;
    }
    free(prompt);
    c.plan.catalog_only = 0;
    setenv("NEO_PLAN_CATALOG_ONLY", "1", 1);
    if (plan_catalog_only_enabled(&c) != 1) {
      fprintf(stderr, "env NEO_PLAN_CATALOG_ONLY=1 not honored\n");
      unsetenv("NEO_PLAN_CATALOG_ONLY");
      config_free(&c);
      return 1;
    }
    setenv("NEO_PLAN_CATALOG_ONLY", "0", 1);
    c.plan.catalog_only = 1;
    if (plan_catalog_only_enabled(&c) != 0) {
      fprintf(stderr, "env=0 should force catalog_only off\n");
      unsetenv("NEO_PLAN_CATALOG_ONLY");
      config_free(&c);
      return 1;
    }
    unsetenv("NEO_PLAN_CATALOG_ONLY");
    config_free(&c);
    /* 配置文件 plan.catalog_only */
    {
      char path[] = "/tmp/neo-a3-plan-XXXXXX";
      int fd = mkstemp(path);
      FILE *f;
      agent_config_t loaded;
      if (fd < 0) {
        fprintf(stderr, "mkstemp failed\n");
        return 1;
      }
      f = fdopen(fd, "w");
      if (!f) {
        close(fd);
        unlink(path);
        return 1;
      }
      fputs("{ model: { base_url: \"http://127.0.0.1:9\", name: \"t\", api_key: \"x\" },\n"
            "  plan: { catalog_only: true, target_steps: 8 } }\n",
            f);
      fclose(f);
      config_init(&loaded);
      if (config_load_file(&loaded, path) != 0) {
        fprintf(stderr, "load catalog_only config failed\n");
        unlink(path);
        return 1;
      }
      unlink(path);
      if (!loaded.plan.catalog_only || loaded.plan.target_steps != 8) {
        fprintf(stderr, "parsed plan.catalog_only/target_steps wrong\n");
        config_free(&loaded);
        return 1;
      }
      if (plan_catalog_only_enabled(&loaded) != 1) {
        fprintf(stderr, "loaded config should enable catalog_only\n");
        config_free(&loaded);
        return 1;
      }
      config_free(&loaded);
    }
  }

  if (fails) return 1;
  printf("ok\n");
  return 0;
}
