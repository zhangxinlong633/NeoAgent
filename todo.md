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

## 明确不做

- 不为演示默认打开 `shell_enabled`。
- 不做通用浏览器点击，也不做图片 / 音频理解。当前模型链路只收文本。
