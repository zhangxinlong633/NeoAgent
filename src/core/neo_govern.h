#ifndef NEO_GOVERN_H
#define NEO_GOVERN_H

/*
 * 白盒治理与自我迭代模块（Phase 4）：
 * - release_id 与版本快照（release.manifest.json5）：脱敏锚定模型池、能力矩阵、DAG 与规则；
 * - 提案门禁检查（neo verify-proposal）：校验 JSON5、Policy 边界、选型元数据与 requires，
 *   产出人类与异构 AI 共可读的 Evidence Card；
 * - 白盒晋升（neo promote）：先过门禁再复制至正式目录，落盘 .neo/promotions.jsonl 追溯链；
 * - 黑匣子事故快照（.neo/incidents/）：DAG 失败时采集脱敏现场包与实时智能水位。
 */

#include "config.h"
#include <stdio.h>

/* 计算当前配置资产（能力、DAG、规则、角色、脱敏模型池）的确定性 16 位 hex release_id。 */
void neo_govern_compute_release_id(const agent_config_t *conf, char *out, size_t cap);

/* 生成脱敏发布清单 release.manifest（绝不含 api_key）；out_path 非空时同时写文件。 */
int neo_govern_emit_release_manifest(const agent_config_t *conf, const char *tag,
                                     const char *out_path, FILE *fp);

/*
 * 对 capabilities/proposed/ 或 dags/proposed/ 下的提案文件执行静态与门禁验证，
 * 输出人类或 JSON 格式的 Evidence Card。通过返回 0，不通过返回 -1。
 */
int neo_govern_verify_proposal(const agent_config_t *conf, const char *proposal_path,
                               int as_json, FILE *out);

/*
 * 将通过门禁的提案晋升至正式目录（能力默认 capabilities/extensions，DAG 默认 dags/workspace），
 * 并在 .neo/promotions.jsonl 追加变更轨迹。force=0 时拒绝覆盖已有同名正式资产。
 */
int neo_govern_promote_proposal(const agent_config_t *conf, const char *proposal_path,
                                const char *target_dir, const char *reason, int force, FILE *out);

/*
 * DAG 节点失败时写出脱敏黑匣子事故快照（绝不含 api_key）。
 * 目录优先取环境变量 NEO_INCIDENT_DIR，否则 ".neo/incidents"。成功返回 0。
 */
int neo_govern_record_incident(const agent_config_t *conf, const char *dag_name,
                               const char *step_id, const char *step_type,
                               const model_config_t *m, const char *reason,
                               char *out_path, size_t out_cap);

/*
 * 回滚最近一次白盒晋升（从 .neo/promotions.jsonl 定位目标）：
 * - 若晋升时覆盖了旧文件，自动从 backup 恢复；否则删除新晋升文件；
 * - 向 .neo/promotions.jsonl 追加 action="rollback" 审计记录。
 */
int neo_govern_rollback_promotion(const agent_config_t *conf, const char *name_filter,
                                  int as_json, FILE *out);

/*
 * 影子对比（Shadow Run）：对同一 DAG 顺序执行 baseline 与 candidate 两组模型配置，
 * 比较成败、耗时、输出摘要与首处行差异，产出 verdict（parity_ok / candidate_better /
 * diverged_review / candidate_regression / both_failed），并追加记录至 .neo/shadow_runs.jsonl。
 * candidate 未发生回退且成功时返回 0，否则返回 -1（可直接作为 CI / 灰度门禁）。
 */
int neo_govern_shadow_run(const agent_config_t *conf, const char *dag_name,
                          const char *baseline_alias, const char *candidate_alias,
                          int verbose, int as_json, const char *out_path, FILE *fp);

/*
 * 零 Token 一站式系统体检（neo doctor [-j]）：
 * 核查 release_id、模型池与实时水位降级告警、Capability Matrix 与 Policy 边界、
 * 全量 DAG requires 预检、出厂参考表、待审提案数与黑匣子事故数。无硬错返回 0。
 */
int neo_govern_doctor(const agent_config_t *conf, int as_json, FILE *out);

#endif
