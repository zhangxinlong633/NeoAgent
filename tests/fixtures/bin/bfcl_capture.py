#!/usr/bin/env python3
"""BFCL adapter tool: record the model's arguments without calling a real API."""

import json
import os
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print("ERROR: capture path required", file=sys.stderr)
        return 2
    try:
        arguments = json.loads(os.environ.get("NEO_TOOL_ARGS", "{}"))
    except json.JSONDecodeError as error:
        print(f"ERROR: invalid tool arguments: {error}", file=sys.stderr)
        return 2
    record = {
        "name": os.environ.get("NEO_TOOL_NAME", ""),
        "arguments": arguments,
    }
    with open(sys.argv[1], "a", encoding="utf-8") as handle:
        handle.write(json.dumps(record, ensure_ascii=False) + "\n")
    print(json.dumps({"ok": True, "captured": record["name"]}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
