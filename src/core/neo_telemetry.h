#ifndef NEO_TELEMETRY_H
#define NEO_TELEMETRY_H

/*
 * 实时认知 Telemetry 模块：
 * - 将内置真实任务基线（neo bench）、daemon 轮转微探针与 DAG 被动校验信号统一落盘为 JSONL；
 * - 使用 EWMA 平滑与升档滞回（Hysteresis）将无上限真实任务能力分（0..1000+）映射为 L0..L5 实时能力等级；
 * - 为 DAG 节点 min_tier 准入门控与认知熔断切流提供实时水位查询。
 */

#include "config.h"
#include <stdio.h>

typedef struct {
  long ts;
  char release_id[32];
  char model_alias[64];
  char model_name[128];
  char driver[32];
  char source[32]; /* "bench" | "passive" | "probe" | "hybrid" */
  double score;
  double score_schema;
  double score_routing;
  double score_state;
  double score_recovery;
  double consistency;
  double avg_steps;
  int tier;    /* 0..5 (L0..L5，无上限开放分制) */
  int samples; /* 累计融合样本数 */
  long model_ms;
  long tool_ms;
} neo_telemetry_record_t;

/* 开放式真实任务能力分（0..1000+）→ L0..L5（无滞回基准映射）。 */
int neo_score_to_tier(double score);

/* 带升档滞回的等级映射：降级立即生效，升档需超过目标门槛 + hysteresis，防抖动。 */
int neo_score_to_tier_hysteresis(double score, int prev_tier, double hysteresis);

/* 追加写入一条结构化 Telemetry JSONL 记录；自动创建父目录。成功返回 0。 */
int neo_telemetry_append(const agent_config_t *conf, const neo_telemetry_record_t *rec);

/* 查询指定模型别名（或模型名回退）在 TTL 窗口内的最新实时记录；命中返回 0，未命中返回 -1。 */
int neo_telemetry_latest(const agent_config_t *conf, const char *model_alias,
                         const char *model_name, neo_telemetry_record_t *out);

/*
 * 获取模型此刻的有效能力等级：
 * 优先读取 TTL 内实时 Telemetry 等级（out_from_live=1）；无实时数据时回退到静态 m->tier。
 */
int neo_telemetry_effective_tier(const agent_config_t *conf, const model_config_t *m,
                                 double *out_score, int *out_from_live);

/*
 * 按实时有效等级从 models 池挑选满足 min_tier 的模型：
 * 优先 prefer_alias；否则选所有达标模型中有效等级最低者（够用优先）。
 */
const model_config_t *neo_telemetry_pick_model_by_tier(const agent_config_t *conf, int min_tier,
                                                       const char *prefer_alias, int *out_tier);

/* 被动遥测融合：DAG 节点执行完成后，用成败与耗时通过 EWMA 更新实时水位表。 */
int neo_telemetry_record_passive(const agent_config_t *conf, const model_config_t *m,
                                 int ok, int steps, long model_ms, long tool_ms);

/* 轮转单维微探针融合：dim_idx 0=schema 1=routing 2=state 3=recovery。 */
int neo_telemetry_record_probe_dim(const agent_config_t *conf, const model_config_t *m,
                                   int dim_idx, double dim_score, long model_ms);

/* 面向 CLI（neo telemetry）输出各模型最新实时智能水位摘要。 */
int neo_telemetry_print_summary(const agent_config_t *conf, FILE *fp, int as_json);

/* 以 Prometheus text exposition 格式输出各模型最新实时智能指标（neo telemetry --prom）。 */
int neo_telemetry_print_prometheus(const agent_config_t *conf, FILE *fp);

#endif
