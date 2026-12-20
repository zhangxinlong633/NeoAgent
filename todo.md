# TODO

基准测试之后要补的 Neo 能力。默认 Policy 不变：`shell_enabled` 仍关闭，不把搜索和任意抓取默认打开。

## 已完成

- [x] `-S` 会话保留上一轮工具结果摘要，避免跨 turn 丢失付款 ID 这类工具输出。

## 待实现

- [x] `web_search`：按查询词返回标题、链接和摘要。仅当 `capability_matrix.web_search_enabled: true` 时注册。
- [x] `web_fetch`：抓取一个 https 页面正文。仅当 `capability_matrix.web_fetch_enabled: true` 时注册；拒绝非 https、回环和内网地址。
- [x] `read_document`：读取工作区内的 PDF、xlsx、csv 和纯文本，抽出可读文字；图片只报告格式和尺寸，不假装看见图中内容。
- [x] 文档与测试：`docs/tool.md`、配置示例、能力矩阵单测、`make test`。
- [ ] 本机实测 `web_search`：当前环境解析 `html.duckduckgo.com` 超时，搜索请求没有拿到结果页。

## 常用与扩展能力

- [x] 默认装载：`calc`、`json_query`、`file_sha256`、`git_diff_stat`。
- [x] 扩展包 `capabilities/extensions/`：`csv_preview`、`text_diff`。默认不装载，把 `extensions` 加入 `manifest.load` 后重启即可。

## Coding agent 缺口

已有读、改、补丁、检索和结构大纲。还缺不打开 shell 也能完成的文件操作和验证：

- [x] `delete_file` / `copy_file` / `move_file`：只在工作区内操作普通文件，目标已存在则失败。
- [x] `git_diff`：输出指定路径或整个仓库的补丁，不只是统计。
- [x] `run_pytest`：只跑工作区内的相对测试路径，不开放任意命令。
- [x] 文档与测试。

不做全仓索引，也不做多文件补丁界面。`shell_enabled` 仍默认关闭。

## 编码助手方向

- [x] `find_symbol` / `find_references`：按符号找定义和整词引用。
- [x] `apply_diff`：应用 unified diff，失败则不改文件。
- [x] `todo_read` / `todo_write`：多步任务清单。
- [x] `git_blame`、`run_make`：看行归属，并运行一个 make 目标。

## 明确不做

- 不为演示默认打开 `shell_enabled`。
- 不做通用浏览器点击，也不做图片 / 音频理解。当前模型链路只收文本。
