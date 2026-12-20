#!/usr/bin/env python3
"""todo_read / todo_write：把当前任务清单存在工作区 .neo/todos.json。"""

import json
import os
import sys

STORE = os.path.join(".neo", "todos.json")


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def load():
    if not os.path.exists(STORE):
        return []
    try:
        with open(STORE, encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, json.JSONDecodeError):
        fail("cannot read todo store")
    return data if isinstance(data, list) else []


def main():
    action = sys.argv[1] if len(sys.argv) > 1 else "read"
    if action == "read":
        items = load()
        if not items:
            print("(empty)")
            return
        for item in items:
            print("%s\t%s\t%s" % (item.get("status", "pending"), item.get("id", ""), item.get("content", "")))
        return
    if action != "write":
        fail("unknown action")
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    items = args.get("items") if isinstance(args, dict) else None
    if not isinstance(items, list) or len(items) > 40:
        fail("items must be an array of at most 40 tasks")
    cleaned = []
    for item in items:
        if not isinstance(item, dict):
            fail("each item must be an object")
        ident = str(item.get("id") or "").strip()
        content = str(item.get("content") or "").strip()
        status = str(item.get("status") or "pending").strip()
        if not ident or not content:
            fail("each item needs id and content")
        if status not in ("pending", "in_progress", "completed", "cancelled"):
            fail("status must be pending, in_progress, completed, or cancelled")
        cleaned.append({"id": ident, "content": content, "status": status})
    os.makedirs(".neo", exist_ok=True)
    with open(STORE, "w", encoding="utf-8") as handle:
        json.dump(cleaned, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    print("ok items=%d" % len(cleaned))


if __name__ == "__main__":
    main()
