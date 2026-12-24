#ifndef NEO_EVENTS_H
#define NEO_EVENTS_H

/*
 * 结构化运行事件（JSONL）。默认关闭；NEO_EVENTS=1 开启。
 * 输出：NEO_EVENTS_PATH 指定文件（追加），否则 stderr。
 * 每行：{"v":1,"ts":unix,"run_id":"hex","name":"...","ok":0|1,"ms":N,"detail":"..."}
 */

/* 1 表示已开启（环境变量 NEO_EVENTS=1/true/yes/on）。 */
int neo_events_enabled(void);

/* 绑定当前进程运行的 release_id，供事件、dag.record_dir 与 Telemetry 统一追溯。 */
void neo_events_set_release_id(const char *rel_id);
const char *neo_events_release_id(void);

/*
 * 写一行事件。name 必填；detail 可空（会截断并 JSON 转义）。
 * ok：1 成功 / 0 失败；ms：耗时毫秒（未知可传 0）。
 */
void neo_events_emit(const char *name, int ok, long ms, const char *detail);

/*
 * DAG 节点事件：在通用事件字段之外附带 dag/step/step_type/tool。
 * phase 由调用方给出（dag_step_start / dag_step_end），供实体运行时不解析自由文本。
 */
void neo_events_emit_step(const char *name, const char *dag, const char *step,
                          const char *step_type, const char *tool, int ok, long ms);

/* 粗粒度毫秒时钟，供调用方算耗时（未开启事件时也可调用）。 */
long neo_events_now_ms(void);

/*
 * 一次运行一份 JSONL（与 NEO_EVENTS 无关）。dir 为空则关闭。
 * 不写工具参数和文件正文，只记谁、何时、哪项能力、副作用类别、成败与耗时。
 * dag 名与步骤名由调用方设置；capability 行在分发时追加。
 */
void neo_run_record_begin(const char *dir, const char *dag_name);
void neo_run_record_set_step(const char *step_id);
void neo_run_record_capability(const char *capability, const char *effect, int ok, long ms);
void neo_run_record_end(int ok);

#endif
