#!/bin/sh
# 最终残留扫描：源码 / 头文件 / 构建文件里不应再有 PSL1GHT 的任何 API 或路径。
set -u
cd /build || exit 1

echo "== 代码与构建文件"
grep -rn --include='*.c' --include='*.h' --include=makefile \
     -e 'PSL1GHT' -e 'ps3dk_compat' \
     -e 'sysFsOpen' -e 'sysFsRead' -e 'sysFsWrite' -e 'sysFsClose' -e 'sysFsStat' \
     -e 'sysThreadCreate' -e 'sysThreadDetach' \
     -e 'sprxlinker' -e 'lv2-sprx' -e '\-llv2' \
     src include makefile 2>/dev/null | sed 's/^/  /'
echo "  （以上为空即无残留）"

echo
echo "== 文档/CI 里的 PSL1GHT（说明性文字与 portlib 构建仍需要，属预期）"
grep -rn -e 'PSL1GHT' README.md Dockerfile .github portlibs/scripts 2>/dev/null \
    | grep -v '^portlibs/scripts/polarssl' | sed 's/^/  /' | head -20

echo
echo "== 源码统计"
wc -l src/*.c | tail -1
