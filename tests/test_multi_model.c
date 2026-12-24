/*
 * 多模型池（models{}）、Model Driver、角色绑定模型与 DAG 节点路由/校验配置单测。
 */
#include "capability_matrix.h"
#include "config.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_tmp_cfg(const char *path, const char *content) {
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  fputs(content, f);
  fclose(f);
  return 0;
}

int main(void) {
  const char *p_ok = "tests/fixtures/_multi_model_ok.json5";
  const char *p_bad_role = "tests/fixtures/_multi_model_bad_role.json5";
  const char *p_bad_step = "tests/fixtures/_multi_model_bad_step.json5";
  const char *p_bad_drv = "tests/fixtures/_multi_model_bad_drv.json5";
  agent_config_t c;
  const model_config_t *m;
  const dag_t *wf;
  const neo_role_t *r;

  /* 1. 完整多模型池 + default_model + driver + role.model + DAG 节点门禁与升级 */
  if (write_tmp_cfg(
          p_ok,
          "{\n"
          "  default_model: \"worker\",\n"
          "  models: {\n"
          "    worker: {\n"
          "      provider: \"ollama\",\n"
          "      base_url: \"http://127.0.0.1:11434/v1\",\n"
          "      name: \"qwen3:8b\",\n"
          "      tier: 2,\n"
          "      driver: {\n"
          "        prompt_style: \"scaffolded\",\n"
          "        tool_mode: \"compact\",\n"
          "        edit_mode: \"edit_file\",\n"
          "        max_tools_per_turn: 2,\n"
          "        context_chars: 24576,\n"
          "      },\n"
          "    },\n"
          "    planner: {\n"
          "      provider: \"openrouter\",\n"
          "      base_url: \"https://example.invalid/v1\",\n"
          "      name: \"frontier-model\",\n"
          "      api_key: \"k-test\",\n"
          "      tier: 4,\n"
          "      driver: { prompt_style: \"concise\", tool_mode: \"native\", edit_mode: \"patch\" },\n"
          "    },\n"
          "  },\n"
          "  roles: {\n"
          "    architect: { description: \"规划\", model: \"planner\", prompt: \"只出设计。\" },\n"
          "    coder: { model: \"worker\", prompt: \"只改最小代码。\" },\n"
          "  },\n"
          "  capability_matrix: { enabled: true, root: \".\", shell_enabled: false },\n"
          "  dags: [\n"
          "    {\n"
          "      name: \"mm_pipe\",\n"
          "      description: \"multi-model pipe\",\n"
          "      steps: [\n"
          "        {\n"
          "          id: \"s1\",\n"
          "          type: \"llm\",\n"
          "          tools: \"off\",\n"
          "          role: \"coder\",\n"
          "          model: \"worker\",\n"
          "          min_tier: 2,\n"
          "          escalate_to: \"planner\",\n"
          "          retry: { max: 2 },\n"
          "          validate: { json: true, contains: [\"status\", \"ok\"] },\n"
          "          prompt: \"emit json\",\n"
          "        },\n"
          "      ],\n"
          "    },\n"
          "  ],\n"
          "}\n") != 0) {
    fprintf(stderr, "write p_ok failed\n");
    return 1;
  }

  config_init(&c);
  if (config_load_file(&c, p_ok) != 0) {
    fprintf(stderr, "load p_ok failed\n");
    return 1;
  }
  if (c.model_count != 2 || !c.model.alias || strcmp(c.model.alias, "worker") != 0 ||
      !c.model.name || strcmp(c.model.name, "qwen3:8b") != 0 || c.model.tier != 2) {
    fprintf(stderr, "default_model resolution failed\n");
    config_free(&c);
    return 1;
  }
  if (!c.model.driver.prompt_style || strcmp(c.model.driver.prompt_style, "scaffolded") != 0 ||
      !c.model.driver.tool_mode || strcmp(c.model.driver.tool_mode, "compact") != 0 ||
      c.model.driver.max_tools_per_turn != 2 || c.model.driver.context_chars != 24576) {
    fprintf(stderr, "driver fields mismatch\n");
    config_free(&c);
    return 1;
  }

  /* 测试按 tier 查表：>=3 应命中 planner(L4)，>=2 应选最低达标 worker(L2) */
  m = config_find_model_by_tier(&c, 3, NULL);
  if (!m || strcmp(m->alias, "planner") != 0) {
    fprintf(stderr, "tier >=3 lookup failed\n");
    config_free(&c);
    return 1;
  }
  m = config_find_model_by_tier(&c, 2, NULL);
  if (!m || strcmp(m->alias, "worker") != 0) {
    fprintf(stderr, "tier >=2 lowest lookup failed\n");
    config_free(&c);
    return 1;
  }
  m = config_find_model_by_tier(&c, 2, "planner");
  if (!m || strcmp(m->alias, "planner") != 0) {
    fprintf(stderr, "tier >=2 prefer_alias lookup failed\n");
    config_free(&c);
    return 1;
  }

  /* 角色绑定模型与 DAG 节点字段 */
  r = config_find_role(&c, "architect");
  if (!r || !r->model || strcmp(r->model, "planner") != 0) {
    fprintf(stderr, "role model binding failed\n");
    config_free(&c);
    return 1;
  }
  wf = config_find_dag(&c, "mm_pipe");
  if (!wf || wf->step_count != 1 || strcmp(wf->steps[0].model, "worker") != 0 ||
      strcmp(wf->steps[0].escalate_to, "planner") != 0 || wf->steps[0].min_tier != 2 ||
      wf->steps[0].retry_max != 2 || !wf->steps[0].validate_json ||
      wf->steps[0].validate_contains_count != 2) {
    fprintf(stderr, "dag step multi-model fields mismatch\n");
    config_free(&c);
    return 1;
  }

  /* 测试 capability_matrix_tools_json_for_task 的 max_tools_per_turn 截断与任务相关性 Top-K 预筛 */
  {
    capability_matrix_t mx;
    char *tjson;
    yyjson_doc *doc;
    capability_matrix_init(&mx);
    if (capability_matrix_build_from_config(&mx, &c) != 0) {
      fprintf(stderr, "matrix build failed\n");
      capability_matrix_free(&mx);
      config_free(&c);
      return 1;
    }
    tjson = capability_matrix_tools_json_for_driver(&mx, &c.model.driver);
    if (!tjson) {
      fprintf(stderr, "tools_json_for_driver failed\n");
      capability_matrix_free(&mx);
      config_free(&c);
      return 1;
    }
    doc = yyjson_read(tjson, strlen(tjson), 0);
    free(tjson);
    if (!doc || !yyjson_is_arr(yyjson_doc_get_root(doc)) ||
        yyjson_arr_size(yyjson_doc_get_root(doc)) != 2) {
      fprintf(stderr, "max_tools_per_turn=2 not applied\n");
      if (doc) yyjson_doc_free(doc);
      capability_matrix_free(&mx);
      config_free(&c);
      return 1;
    }
    yyjson_doc_free(doc);

    /* 相关性预筛：请求明确提到 apply_patch / read_document 时，即使排在后面也应进入 Top-2 */
    tjson = capability_matrix_tools_json_for_task(&mx, &c.model.driver,
                                                  "please call apply_patch and read_document");
    capability_matrix_free(&mx);
    if (!tjson || !strstr(tjson, "apply_patch") || !strstr(tjson, "read_document")) {
      fprintf(stderr, "top-k task prefilter did not surface relevant tools: %s\n",
              tjson ? tjson : "NULL");
      free(tjson);
      config_free(&c);
      return 1;
    }
    free(tjson);
  }

  /* 测试 config_apply_model_override：命中别名切整条；未命中别名仅改 name */
  if (config_apply_model_override(&c, "planner") != 0 || !c.model.alias ||
      strcmp(c.model.alias, "planner") != 0 || strcmp(c.model.name, "frontier-model") != 0 ||
      c.model.tier != 4) {
    fprintf(stderr, "override by alias failed\n");
    config_free(&c);
    return 1;
  }
  if (config_apply_model_override(&c, "custom/raw-name") != 0 ||
      strcmp(c.model.name, "custom/raw-name") != 0) {
    fprintf(stderr, "override by raw name failed\n");
    config_free(&c);
    return 1;
  }
  config_free(&c);

  /* 2. 校验：roles 引用不存在的模型别名必须拒绝 */
  write_tmp_cfg(p_bad_role,
                "{ models: { a: { name: \"m1\" } }, roles: { r: { model: \"nope\", prompt: \"hi\" } } }\n");
  config_init(&c);
  if (config_load_file(&c, p_bad_role) == 0) {
    fprintf(stderr, "expected bad role.model to fail\n");
    config_free(&c);
    return 1;
  }
  config_free(&c);

  /* 3. 校验：DAG 步引用不存在的 escalate_to 必须拒绝 */
  write_tmp_cfg(
      p_bad_step,
      "{ models: { a: { name: \"m1\" } }, dags: [{ name: \"d\", steps: [{ id: \"s\", type: \"llm\", escalate_to: \"ghost\", prompt: \"hi\" }] }] }\n");
  config_init(&c);
  if (config_load_file(&c, p_bad_step) == 0) {
    fprintf(stderr, "expected bad step escalate_to to fail\n");
    config_free(&c);
    return 1;
  }
  config_free(&c);

  /* 4. 校验：非法 driver.prompt_style 必须拒绝 */
  write_tmp_cfg(p_bad_drv,
                "{ models: { a: { name: \"m1\", driver: { prompt_style: \"weird\" } } } }\n");
  config_init(&c);
  if (config_load_file(&c, p_bad_drv) == 0) {
    fprintf(stderr, "expected bad driver prompt_style to fail\n");
    config_free(&c);
    return 1;
  }
  config_free(&c);

  /* 5. 校验：出厂基线参考表 config/baseline_reference.json5 为合法 JSON5 */
  {
    yyjson_read_err err;
    yyjson_doc *bdoc =
        yyjson_read_file("config/baseline_reference.json5", YYJSON_READ_JSON5, NULL, &err);
    if (!bdoc || !yyjson_is_obj(yyjson_doc_get_root(bdoc))) {
      fprintf(stderr, "baseline_reference.json5 parse failed: %s\n", err.msg ? err.msg : "?");
      if (bdoc) yyjson_doc_free(bdoc);
      return 1;
    }
    yyjson_doc_free(bdoc);
  }

  remove(p_ok);
  remove(p_bad_role);
  remove(p_bad_step);
  remove(p_bad_drv);
  printf("ok\n");
  return 0;
}
