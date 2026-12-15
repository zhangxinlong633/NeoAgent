/*
 * tool_guard：同一次任务里的重复调用护栏。
 *
 * 背景：模型在宽泛仓库里会反复 list_dir / read_file 同一处，把轮次全花在
 * 摸仓库上，正经文件反而没写。offload 之后它还会再去读那个 offload 文件，
 * 形成循环。抓取类同理：目标站点挂验证码时，它会换 UA / 换子域反复重试。
 * 这里拦「完全相同的只读调用」与「整轮抓取总量」，写操作一律放行。
 */
#ifndef NEO_TOOL_GUARD_H
#define NEO_TOOL_GUARD_H

#define NEO_GUARD_MAX 64

/* 每次任务开始时清零。 */
void neo_guard_reset(void);

/*
 * 检查一次调用。返回 NULL 表示放行；
 * 返回非 NULL 表示应当拦下，内容是要回给模型的说明文字（静态字符串，勿释放）。
 */
const char *neo_guard_check(const char *tool_name, const char *args_json);

/* 已记录的调用数，供测试与诊断。 */
int neo_guard_count(void);

/* 成功写入一次后调用：重启「写后浏览预算」。 */
void neo_guard_note_write(void);

#endif
