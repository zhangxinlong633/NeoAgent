#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
OUT=$(mktemp)
trap 'rm -f "$OUT"' EXIT HUP INT TERM

printf 'help\nhelp shell\nhelp matrix\nhelp dag\nhelp project\nhelp ai\ncommands\ncommands 2\ncommands project\ncommands read\ndags\ndags dev\ndags 2\ncap project_list {}\nexit\n' |
  NEO_HOME="$ROOT" "$ROOT/neo" -c "$ROOT/config/config.json5" shell >"$OUT" 2>&1

grep -q 'Neo AI Shell — help' "$OUT"
grep -q 'help matrix' "$OUT"
grep -q 'commands \[过滤\] \[页\]' "$OUT"
grep -q 'build · test' "$OUT"
grep -q '下一级帮助' "$OUT"
grep -q 'Neo AI Shell — 本地内建与路由' "$OUT"
grep -q 'enabled' "$OUT"
grep -q 'project_list' "$OUT"
grep -q 'project_read' "$OUT"
grep -q 'project_write' "$OUT"
grep -q 'cap <能力名> \[JSON参数\]' "$OUT"
grep -q 'dev_requirements' "$OUT"
grep -q 'Capability Matrix 概览' "$OUT"
grep -q 'DAG catalog 帮助' "$OUT"
grep -q '常用能力入口' "$OUT"
grep -q 'Capability Matrix — project' "$OUT"
grep -q 'Capability Matrix — read' "$OUT"
grep -q 'DAG catalog — dev' "$OUT"
grep -q '敏捷项目材料帮助' "$OUT"
grep -q 'AI Shell 路由帮助' "$OUT"
grep -q '下一页: commands 2' "$OUT"
grep -q '下一页: dags 2' "$OUT"
grep -q '每页 10 条' "$OUT"
grep -q '^|' "$OUT"
grep -q '"projects"' "$OUT"

echo "ok"
