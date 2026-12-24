#ifndef NEO_BENCH_H
#define NEO_BENCH_H

/*
 * 内置轻量智能基线（neo bench）：
 * - 4 个正交原子维度微探针：契约遵循(schema) / 能力选型(routing) / 状态保持(state) / 归因止损(recovery)；
 * - 支持 --ref-only 零 Token 打印出厂标定表（config/baseline_reference.json5）；
 * - 支持 --runs N 测连续稳定度（pass^k）、本地缓存（.neo/bench_cache.json）与自动写入 Telemetry；
 * - 暴露单维轮转微探针接口供 daemon 周期探测。
 */

#include "config.h"
#include <stdio.h>

/* 打印出厂参考标定表 config/baseline_reference.json5（零 LLM 调用）。成功返回 0。 */
int neo_bench_print_reference(FILE *fp, int as_json);

/*
 * 运行内置 4 维微探针并输出报告（默认与出厂参考表并排对照）。
 * runs：每项重复次数 1..5（测 pass^k 稳定度）；use_cache：1 启用本地缓存；as_json：机读输出。
 */
int neo_bench_run(const agent_config_t *conf, int runs, int use_cache, int as_json, FILE *out);

/* 一键标定 models{} 池内全部模型，写入各自 Telemetry 水位并输出横向对照表（neo bench --all）。 */
int neo_bench_run_all(const agent_config_t *conf, int runs, int use_cache, int as_json, FILE *out);

/* 自动对比 concise vs scaffolded 驱动在当前模型上的得分与耗时，推荐最优 driver（neo bench --tune-driver）。 */
int neo_bench_tune_driver(const agent_config_t *conf, int runs, int as_json, FILE *out);

/*
 * 运行单个维度的轻量微探针（dim_idx: 0=schema 1=routing 2=state 3=recovery），
 * 并将结果经 EWMA 融合写入实时 Telemetry。供 daemon 定时轮转探测使用。
 */
int neo_bench_run_one_probe(const agent_config_t *conf, int dim_idx, int verbose);

#endif
