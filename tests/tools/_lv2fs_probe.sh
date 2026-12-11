#!/bin/sh
set -u
INC=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64/ppu/include/sys/file.h
grep -nE 'sysLv2Fs(Open|Read|Write|Close|Fsync|Rename|Unlink|GetStat|Stat)\s*\(' $INC | head -20
echo "--- O_ 标志 ---"
grep -nE '#define SYS_O_' $INC | head -12
