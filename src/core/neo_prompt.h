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

#endif
