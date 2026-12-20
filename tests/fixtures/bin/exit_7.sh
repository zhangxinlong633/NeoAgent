#!/bin/sh
# 固定非零退出，供命令工具核对 EXIT: 前缀，避免把失败误判成成功。
echo failing
exit 7
