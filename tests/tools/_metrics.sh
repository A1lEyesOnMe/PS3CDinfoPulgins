#!/bin/sh
set -u
cd /build || exit 1
echo "== import 记录数"
grep -c "^    @" /dev/null 2>/dev/null || true
grep -A3 '  imports ' /tmp/build.log | tail -4
echo "== 段体积（segment 1 = .data/.bss）"
grep 'segment 1' /tmp/build.log | tail -1
echo "== 导出/导入符号面"
grep -E 'exports 1 record|imports [0-9]+ record' /tmp/build.log | tail -2
echo "== 重定位数"
grep 'relocations' /tmp/build.log | tail -1
