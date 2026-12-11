#!/bin/sh
set -u
cd /build || exit 1
echo "== 探针构建日志里的 prx-gen 段信息"
grep -E 'segment|filesz|memsz|prx-gen' /tmp/p.log | head -12
echo "== 完整构建日志里的段信息"
grep -E 'segment|filesz|memsz|prx-gen' /tmp/f.log | head -12
echo "== 探针 module.prx 结构前 256 字节（看头部与填充）"
od -A d -t x1 -N 96 module.prx 2>/dev/null
echo "== 探针 module.prx 里 0x00 占比"
total=$(stat -c %s module.prx)
zero=$(tr -d '\000' < module.prx | wc -c)
echo "  total=$total 非零=$zero 零字节=$((total - zero))"
