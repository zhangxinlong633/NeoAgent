#!/usr/bin/env python3
"""apply_diff：应用 unified diff。任一 hunk 对不上就整份放弃，不写半成品。"""

import json
import os
import sys


def fail(msg):
    print("ERROR: " + msg)
    sys.exit(0)


def safe_rel(path):
    if not path or path.startswith("/") or path.startswith("~"):
        return False
    path = path.replace("\\", "/")
    if path.startswith("a/") or path.startswith("b/"):
        path = path[2:]
    return path not in ("", ".", "..") and ".." not in path.split("/")


def strip_prefix(path):
    path = path.strip()
    if path.startswith("a/") or path.startswith("b/"):
        return path[2:]
    return path


def parse_diff(text):
    files = []
    current = None
    hunk = None
    for raw in text.splitlines():
        if raw.startswith("diff --git "):
            continue
        if raw.startswith("--- "):
            current = {"old": raw[4:].strip(), "new": None, "hunks": []}
            files.append(current)
            hunk = None
            continue
        if raw.startswith("+++ ") and current is not None:
            current["new"] = raw[4:].strip()
            continue
        if raw.startswith("@@ ") and current is not None:
            hunk = {"lines": []}
            current["hunks"].append(hunk)
            continue
        if hunk is None:
            continue
        if raw.startswith("\\"):
            continue
        if raw[:1] in (" ", "+", "-"):
            hunk["lines"].append(raw)
        elif raw == "":
            hunk["lines"].append(" ")
    return files


def apply_hunks(original, hunks):
    src = original.splitlines()
    out = []
    cursor = 0
    for hunk in hunks:
        old_lines = [line[1:] for line in hunk["lines"] if line[:1] in (" ", "-")]
        new_lines = [line[1:] for line in hunk["lines"] if line[:1] in (" ", "+")]
        found = -1
        for start in range(cursor, len(src) - len(old_lines) + 1):
            if src[start:start + len(old_lines)] == old_lines:
                found = start
                break
        if found < 0:
            return None
        out.extend(src[cursor:found])
        out.extend(new_lines)
        cursor = found + len(old_lines)
    out.extend(src[cursor:])
    text = "\n".join(out)
    if original.endswith("\n") or not original:
        text += "\n"
    return text


def main():
    try:
        args = json.loads(os.environ.get("NEO_TOOL_ARGS") or "{}")
    except json.JSONDecodeError:
        fail("bad NEO_TOOL_ARGS JSON")
    diff = args.get("diff") if isinstance(args, dict) else None
    if not isinstance(diff, str) or not diff.strip():
        fail("missing diff")
    files = parse_diff(diff)
    if not files:
        fail("no file hunks found")
    planned = []
    for item in files:
        new_path = item["new"] or ""
        old_path = item["old"] or ""
        if new_path == "/dev/null":
            rel = strip_prefix(old_path)
            if not safe_rel(rel):
                fail("path not allowed: " + rel)
            planned.append(("delete", rel, None))
            continue
        rel = strip_prefix(new_path if new_path != "/dev/null" else old_path)
        if not safe_rel(rel):
            fail("path not allowed: " + rel)
        if old_path == "/dev/null":
            original = ""
        else:
            try:
                with open(rel, encoding="utf-8") as handle:
                    original = handle.read()
            except FileNotFoundError:
                fail("file not found: " + rel)
        updated = apply_hunks(original, item["hunks"])
        if updated is None:
            fail("hunk did not match: " + rel)
        planned.append(("write", rel, updated))
    for action, rel, body in planned:
        if action == "delete":
            if os.path.isfile(rel):
                os.remove(rel)
            continue
        parent = os.path.dirname(rel)
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(rel, "w", encoding="utf-8") as handle:
            handle.write(body)
    print("ok files=%d" % len(planned))


if __name__ == "__main__":
    main()
