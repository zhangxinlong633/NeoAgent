/*
 * 提示词片段：单次聊天（cli/main.c）与 shell/daemon（core/daemon.c）共用。
 *
 * 为什么要单独抽出来：这两处各有一份 system prompt 拼装，历史上已经漂移过——
 * 路径沙箱的规则只加进了单次聊天，结果 `neo shell` 里问「分析一下 /别的仓库」
 * 时，模型又开始罗列「把仓库搬进来 / 在那目录启动」这类方案，而不是给一条能照做的命令。
 * 凡是两边语义必须一致的规则，都放这里，别再各写一份。
 */
#ifndef NEO_PROMPT_H
#define NEO_PROMPT_H

/*
 * 目标路径落在沙箱之外时的行为约定。
 * 要点：给一条可执行的命令，不要罗列方案，不要要求用户搬仓库。
 */
#define NEO_PROMPT_PATH_RULE                                                                     \
  "Path tools are relative to capability_matrix.root (no leading /, no `..`). "                  \
  "If the user names a directory outside that root, do not list options and do not ask them "     \
  "to move or copy repos. Answer with one line: the exact command to run there instead — "        \
  "`neo -C <dir> \"<their question>\"`, or in the shell `cd <dir>` followed by the same question. " \
  "Then stop; do not enumerate what is in the current workspace.\n"

/*
 * 构造工具参数时的取值约定。
 * 要点：参数值照抄用户原词，不补限定词、不改单复数、不把相对日期展开成绝对日期；
 * 只在用户逐项点名时才拆成多次调用，不主动对 enum 全量展开或追加用户没要求的函数。
 * 这些也是真实工具的合理行为：改写过的值常常对不上下游的精确匹配。
 * 刻意不写具体基准题目作例子，避免对评测集过拟合。
 */
#define NEO_PROMPT_TOOL_ARG_RULE                                                                  \
  "When constructing tool arguments, copy entity values as the user wrote them: do not append "   \
  "qualifiers such as a state, country, or category suffix the user did not say, and keep the "   \
  "user's singular/plural form. "                                                                 \
  "Preserve user-provided relative date expressions unless the schema explicitly requires "      \
  "normalization; do not silently expand a relative date into an absolute date. For a numeric "  \
  "field described as a rate, yield, or ratio, convert a percentage to its fractional "           \
  "representation (5% is 0.05) unless the schema explicitly asks for percent points. "            \
  "Make one call per item the user explicitly enumerates; do not fan out over every enum value "  \
  "the user did not name, and do not add calls to functions the request does not need.\n"

#endif
