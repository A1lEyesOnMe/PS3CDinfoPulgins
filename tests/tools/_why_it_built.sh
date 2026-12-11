#!/bin/sh
set -u
SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64/ppu/include
echo "== lv2syscall1 / return_to_user_prog 定义在哪 =="
grep -rn 'define lv2syscall1' $SDK 2>/dev/null | head -3
grep -rn 'return_to_user_prog' $SDK/ppu-asm.h $SDK/ppu-lv2.h 2>/dev/null | head -3
echo
echo "== sysThreadCreate 的完整原型 =="
sed -n '45,70p' $SDK/sys/thread.h
echo
echo "== sysFsOpen 原生原型 vs sysLv2FsOpen 原型 =="
sed -n '18,30p' $SDK/sys/file.h
sed -n '80,92p' $SDK/lv2/sysfs.h
