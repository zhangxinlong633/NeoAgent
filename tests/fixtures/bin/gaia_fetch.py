#!/usr/bin/env python3
"""GAIA adapter tool: fetch one https URL and return truncated text.

NEO_TOOL_ARGS carries {"url": "https://..."}.
只允许 https，避免 file:// 与内网明文探测；正文截断，防止把整页塞进工具循环。
不做主机白名单：GAIA 题目事先不知道要访问哪些站点。这是基准专用命令，不改变 Neo 默认 Policy。
"""

import json
import os
import ssl
import sys
import urllib.error
import urllib.request

MAX_BYTES = 200_000
TIMEOUT_SEC = 25


def main() -> int:
    try:
        url = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}")).get("url", "").strip()
    except json.JSONDecodeError as error:
        print(f"ERROR: invalid tool arguments: {error}")
        return 0
    if not url.startswith("https://"):
        print("ERROR: url must start with https://")
        return 0
    request = urllib.request.Request(url, headers={"User-Agent": "neo-gaia-adapter/1.0"})
    try:
        with urllib.request.urlopen(request, timeout=TIMEOUT_SEC, context=ssl.create_default_context()) as response:
            raw = response.read(MAX_BYTES + 1)
            final = response.geturl()
            content_type = response.headers.get("Content-Type", "")
    except urllib.error.HTTPError as error:
        print(f"ERROR: HTTP {error.code} for {url}")
        return 0
    except Exception as error:  # noqa: BLE001 — 网络错误原样回给模型，不让工具进程失败
        print(f"ERROR: {type(error).__name__}: {error}")
        return 0
    truncated = len(raw) > MAX_BYTES
    text = raw[:MAX_BYTES].decode("utf-8", "replace")
    print(f"url={final}\ncontent_type={content_type}\ntruncated={str(truncated).lower()}\n\n{text}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
