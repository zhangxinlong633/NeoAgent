#ifndef NEO_CONFIG_H
#define NEO_CONFIG_H

#include <stddef.h>

typedef struct yyjson_val yyjson_val;

/*
 * 模型交互驱动配置（Model Driver）：将不同模型的交互习性抽象为正交参数，
 * 避免对强推理模型与本地轻量模型使用同一套上下文窗口与工具暴露规模。
 */
typedef struct {
  char *prompt_style;     /* "default" | "concise" | "scaffolded" */
  char *tool_mode;        /* "native" | "compact" */
  char *edit_mode;        /* "default" | "patch" | "edit_file" | "block" */
  int max_tools_per_turn; /* 0 = 不限制；>0 时按顺序裁剪送入模型的工具数 */
  int context_chars;      /* 0 = 沿用 capability_matrix.context_chars */
} model_driver_t;

typedef struct {
  char *alias;            /* 多模型池中的别名；单 model 兼容时可为 NULL */
  char *provider;
  char *base_url;
  char *name;
  char *api_key;
  int max_tokens;
  double temperature;
  int tier;               /* 自声明基线档位 0..4（L0..L4）；-1 表示未声明 */
  model_driver_t driver;
} model_config_t;

typedef struct {
  char **paths;
  int path_count;
  int max_chars_per_file;
} bootstrap_config_t;

typedef struct {
  char *path;
  int max_chars;
  /* vector.*：本地检索增强；默认关闭，行为与仅截断 path 一致 */
  int vector_enabled;
  char *vector_store;
  int vector_top_k;
  int vector_dims;
  /* vector.auto_store：对话启发式写入；默认关 */
  int auto_store_enabled;
  int auto_store_max_chars;
} memory_config_t;

/* OpenClaw-style persona file (injected before bootstrap as ## Soul) */
typedef struct {
  char *path;
  int max_chars;
} soul_config_t;

/* Project rules / constraints (like Cursor rules; injected after bootstrap) */
typedef struct {
  char **paths;
  int path_count;
  int max_chars_per_file;
} rules_config_t;

/* 会话内角色：--role 切换；prompt 注入 ## Role；可选绑定 models 中的模型别名 */
typedef struct {
  char *name;
  char *description; /* 可选 */
  char *model;       /* 可选：引用顶层 models 别名 */
  char *prompt;      /* 必填 */
} neo_role_t;

/* Anchor prompts to the process working directory (run neo from repo root). */
typedef struct {
  int prompt_cwd; /* 1: append cwd to system prompt */
} workspace_config_t;

/* Declared external command (capability_matrix.commands). pass_args: 0=stdin_json, 1=env */
typedef struct {
  char *name;
  char *description;
  char *when;     /* LLM 选型：适用场景（字符串或 JSON 数组文本） */
  char *when_not; /* LLM 选型：不适用场景 */
  char *tags;     /* 可选标签 */
  char *outcome;  /* 可选：成功时可见结果 */
  char **argv;
  int argv_count;
  int timeout_sec;
  int max_output_bytes;
  int pass_args;
  char *parameters_json; /* optional JSON Schema object; NULL → default {"type":"object"} */
} tool_command_t;

typedef struct {
  char *name;
  char *command;
  char **args;
  int args_count;
  char *url; /* reserved; nonempty → warn and skip in v1 */
  int enabled; /* default 1 */
} mcp_server_config_t;

/*
 * Capability Matrix + Policy 旋钮，来自 JSON 键 "capability_matrix"（旧别名 "tools"）。
 * 结构体字段仍叫 tools 以保持历史命名；对外文档与错误路径用 /capability_matrix/...。
 * 见 AGENTS.md。
 */
typedef struct {
  int enabled;       /* 0 关，1 开（root 下路径类 builtin） */
  char *root;        /* 沙箱根目录（默认 "."） */
  int max_rounds;    /* tool API 最大轮次（默认 1600） */
  int max_read_bytes; /* 单次 read_file 上限（默认 262144） */
  int list_dir_max_entries; /* list_dir 返回名数量上限 */
  int offload_bytes;        /* 工具结果超过则卸到 .neo/offload；0 关闭。默认 16384 */
  int context_chars;        /* 工具循环历史超过则卸走前半；0 关闭。默认 98304 */
  int http_fetch_enabled;   /* 0：不注册 http_get */
  char *http_allow_hosts;   /* 逗号分隔主机名白名单 */
  int http_fetch_max_bytes; /* 响应体上限 */
  int web_search_enabled;   /* 0：不注册 web_search */
  int web_fetch_enabled;    /* 0：不注册 web_fetch */
  int shell_enabled;        /* 0：不注册 run_command */
  int universal;            /* 1：答不上来时问模型要一条新能力并再问一次。0 关闭 */
  char *directory;          /* 可选：能力文件包目录（一文件一能力） */
  tool_command_t *commands;
  int command_count;
  mcp_server_config_t *mcp_servers;
  int mcp_server_count;
} tools_config_t;

typedef enum {
  DAG_STEP_TOOL = 0,
  DAG_STEP_LLM = 1,
  DAG_STEP_LOOP = 2,
  DAG_STEP_ROUTE = 3
} dag_step_type_t;

#define DAG_MAX_ROUTE_CASES 16

/* 多路 route 的一支；match 为空表示默认支。 */
typedef struct {
  char *match;
  char **then_ids;
  int then_count;
} dag_route_case_t;

typedef struct {
  char *id;
  dag_step_type_t type;
  char *tool;
  char *args_json;
  char *prompt;
  int tools_on; /* llm step JSON "tools":"on"|"off" — NOT the capability_matrix key */
  char **over_ids;
  int over_count;
  int max_iters;
  char **depends_on;
  int depends_count;
  /* route: expand `on`；无 cases 时用 match/then/else；有 cases 时忽略三者分支语义 */
  char *route_on;
  char *route_match;
  char **route_then;
  int route_then_count;
  char **route_else;
  int route_else_count;
  dag_route_case_t *route_cases;
  int route_case_count;
  int retry_max;   /* tool 或 llm：首次失败/校验不通过后的额外尝试次数，0..3 */
  int timeout_sec; /* 仅 tool：0=不覆盖矩阵；1..600 覆盖本次墙钟 */
  /* 仅 llm：节点级异构模型路由、角色注入、升级与确定性校验门禁 */
  char *model;              /* 可选：显式引用 models 池别名（优先于 role.model） */
  char *role;               /* 可选：引用 roles 池角色名 */
  int min_tier;             /* 可选：0..4 能力档位门槛；-1 表示未设置 */
  char *escalate_to;        /* 可选：重试耗尽或失败时升级到的模型别名 */
  int validate_json;        /* 1：要求输出为合法 JSON（兼容 Markdown 围栏） */
  char **validate_contains; /* 可选：输出必须包含的子串（最多 8 项） */
  int validate_contains_count;
  char *validate_tool;      /* 可选：矩阵内校验能力名，将本步输出传参校验 */
} dag_step_t;

typedef struct {
  char *name;
  char *description;
  char *when;     /* LLM 选型：适用场景 */
  char *when_not; /* LLM 选型：不适用场景 */
  char *tags;
  char *requires; /* 依赖的能力名；执行/materialize 前预检矩阵 */
  char *outcome;  /* 成功时可见结果 */
  dag_step_t *steps;
  int step_count;
} dag_t;

typedef struct {
  int target_steps; /* 0 = unset; soft preference for planner */
  int catalog_only; /* 1：仅允许 {"use":...}，禁止现编 dags；默认 0 */
} plan_config_t;

/* DAG 运行时策略（顶层键 "dag"，与 "dags" 数组不同）。 */
typedef struct {
  int on_tool_fail_llm;       /* 0：关（默认）；1：本地 retry 耗尽后问 LLM */
  int on_tool_fail_max_calls; /* 每步最多问几次；0..2，默认 1 */
  int approve;                /* 1：write/exec/network 执行前要确认；默认 0 */
  int resume;                 /* 1：同名 DAG 跳过检查点里已成功的步骤；默认 0 */
  char *record_dir;           /* 非空则每次运行写一份 JSONL，并为 resume 放检查点 */
} dag_runtime_config_t;

/* 实时认知 Telemetry 配置（顶层键 "telemetry"）。后台轮转微探针默认关闭（0）。 */
typedef struct {
  int enabled;            /* 1（默认）：启用水位表读写与被动信号记录；0：关闭 */
  char *path;             /* JSONL 路径，默认 ".neo/telemetry.jsonl" */
  int ttl_sec;            /* 实时水位有效窗口（秒），默认 3600 */
  int probe_interval_sec; /* daemon 轮转微探针周期（秒），0=关，建议 60 */
  double ewma_alpha;      /* EWMA 平滑权重 (0,1]，默认 0.25 */
  double hysteresis;      /* 升档滞回分差，默认 4.0（防抖动） */
} telemetry_config_t;

typedef struct {
  model_config_t model;
  char *default_model;    /* 可选：顶层 models{} 默认选用的别名 */
  model_config_t *models; /* 可选：顶层 models{} 多模型池 */
  int model_count;
  bootstrap_config_t bootstrap;
  soul_config_t soul;
  rules_config_t rules;
  workspace_config_t workspace;
  memory_config_t memory;
  tools_config_t tools;
  plan_config_t plan;
  dag_runtime_config_t dag_runtime;
  telemetry_config_t telemetry;
  char *dag_directory; /* optional DAG pack dir (one workflow per file) */
  dag_t *dags;
  int dag_count;
  int session_max_turns;
  neo_role_t *roles;
  int role_count;
} agent_config_t;

void config_init(agent_config_t *c);
void config_free(agent_config_t *c);
int config_load_file(agent_config_t *c, const char *path);
void config_apply_env(agent_config_t *c);
const dag_t *config_find_dag(const agent_config_t *c, const char *name);
const neo_role_t *config_find_role(const agent_config_t *c, const char *name);
const model_config_t *config_find_model(const agent_config_t *c, const char *alias);
/* 按最低档位 min_tier 从模型池挑选达标模型；优先 prefer_alias，否则取达标中 tier 最低者。 */
const model_config_t *config_find_model_by_tier(const agent_config_t *c, int min_tier,
                                                const char *prefer_alias);
/* 覆盖默认模型：若 name_or_alias 命中 models 池别名则整条切过去，否则仅覆写 model.name。 */
int config_apply_model_override(agent_config_t *c, const char *name_or_alias);
/* 构造临时只读配置视图，将 active model 替换为 m；禁止对 dst_view 调用 config_free。 */
void config_view_with_model(agent_config_t *dst_view, const agent_config_t *src,
                            const model_config_t *m);
/* 将 Model Driver 的交互提示（concise/scaffolded/edit_mode）追加到系统提示缓冲。 */
void config_append_driver_hint(char *buf, size_t cap, const model_driver_t *drv);

/*
 * 解析资产路径（能力目录 / DAG 目录 / 脚本）。
 * 先按给定路径（相对当前目录或绝对）解析；失败且设了 NEO_HOME 时，
 * 再按 "$NEO_HOME/<path>" 试一次。这样 `make install` 之后，配置里
 * 仍可写相对名 capabilities / dags / ./scripts/tools/x.sh。
 * 成功返回 0 并把 realpath 写进 out。
 */
int config_resolve_asset(const char *path, char *out, size_t out_sz);

/* 记录配置文件所在目录，供相对资产路径回退（`neo -C` 换目录时用）。 */
void config_set_config_dir(const char *config_path);

/* 追加单个 workflow 对象（内联数组或目录文件共用）。err_ctx 用于错误路径文案。 */
int config_append_dag_val(agent_config_t *c, yyjson_val *wobj, const char *err_ctx);

/* 校验单条 DAG 的步骤、依赖、路由、循环及对 conf 中模型/角色的引用合法性。成功返回 0。 */
int config_validate_one_dag(const agent_config_t *c, const dag_t *wf);

#endif
