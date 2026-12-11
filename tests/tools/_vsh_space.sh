#!/bin/sh
set -u
cd /build || exit 1
RC=/opt/ps3dk/ps3dev/ppu/bin/ppu-readelf
F=ida_work/dec/vsh.self.elf
echo "== 文件"
ls -l "$F"
echo "== 程序头（段）"
$RC -lW "$F" 2>/dev/null | sed -n '/Program Headers/,$p' | head -20
echo "== 段头（最后一屏）"
$RC -SW "$F" 2>/dev/null | awk '$0 ~ /^ *\[ *[0-9]+\]/ { print $2, $3, $5, $7 }' | tail -12
echo "== 镜像范围（最高 vaddr+memsz 与总 memsz）"
$RC -lW "$F" 2>/dev/null | awk '
    $1=="LOAD" {
        v=strtonum($3); m=strtonum($6);
        if (v+m > max) max=v+m;
        tot += m; n++
    }
    END { printf "  LOAD 段数=%d  最高末地址=0x%x  总 memsz=0x%x (%d KB)\n", n, max, tot, tot/1024 }' 2>/dev/null || \
$RC -lW "$F" 2>/dev/null | grep LOAD | sed 's/^/  /'
