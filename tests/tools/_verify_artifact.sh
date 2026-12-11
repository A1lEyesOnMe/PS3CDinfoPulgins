#!/bin/sh
# 确认构建产物干净：warning 行数、prx-gen check 结果、SPRX 体积。
set -u
cd /build || exit 1
echo "warning+error 行数: $(grep -cE 'warning:|error:' /tmp/build.log || true)"
echo "--- prx-gen check 结果"
grep -E 'CHECK|OK$|DONE|SPRX' /tmp/build.log | tail -5
echo "--- 产物"
ls -l ps3_cd_info_plugin.sprx ps3_cd_info_plugin.elf 2>&1
echo "--- 导出/导入段（prx-gen check 摘要）"
grep -A3 'exports ' /tmp/build.log | head -6
