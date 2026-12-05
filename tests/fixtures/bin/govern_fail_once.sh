#!/bin/sh
# 第一次非零退出并留下旗标；第二次追加一行。供续跑测试使用。
FLAG=tests/fixtures/govern.flag
OUT=tests/fixtures/govern.out
if [ ! -f "$FLAG" ]; then
  touch "$FLAG"
  exit 1
fi
echo resumed >> "$OUT"
echo resumed
exit 0
