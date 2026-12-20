#!/usr/bin/env python3
"""τ²-bench adapter tool: forward one Neo tool call to the adapter's shadow environment."""

import json
import os
import sys
import urllib.request


def main() -> int:
    if len(sys.argv) != 2:
        print("ERROR: bridge url required", file=sys.stderr)
        return 2
    try:
        arguments = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}"))
    except json.JSONDecodeError as error:
        print(f"ERROR: invalid tool arguments: {error}")
        return 0
    payload = json.dumps({"name": os.environ.get("NEO_TOOL_NAME", ""), "arguments": arguments}).encode()
    request = urllib.request.Request(sys.argv[1], data=payload, headers={"Content-Type": "application/json"})
    # The bridge listens on 127.0.0.1; never route it through an HTTP proxy from the environment.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(request, timeout=60) as response:
        sys.stdout.write(json.loads(response.read().decode())["content"] or "")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
