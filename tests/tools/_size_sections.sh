#!/bin/sh
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
RC=/opt/ps3dk/ps3dev/ppu/bin/ppu-readelf
cd /build || exit 1

# -W = 每段一行：[Nr] Name Type Addr Offset Size EntSize Flags...
sections() { $RC -SW "$1" 2>/dev/null | awk '$0 ~ /^ *\[ *[0-9]+\]/ { print $3, $7 }'; }

show() {
    echo "== $1"
    sections "$2" | while read -r name hex; do
        case "$hex" in ''|*[!0-9a-f]*) continue ;; esac
        printf '%10d  %s\n' "$(( 0x$hex ))" "$name"
    done | sort -rn | head -10
}

rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B ENABLE_PROBE_LEVEL=1 >/tmp/p.log 2>&1
cp module.elf /tmp/probe.elf
show "探针构建（不含 MB/TLS）段占用 top10" /tmp/probe.elf
echo "  prx=$(ls -l module.prx | awk '{print $5}')  sprx=$(ls -l ps3_cd_info_plugin.sprx | awk '{print $5}')"

rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B >/tmp/f.log 2>&1
cp module.elf /tmp/full.elf
show "完整构建段占用 top10" /tmp/full.elf
echo "  prx=$(ls -l module.prx | awk '{print $5}')  sprx=$(ls -l ps3_cd_info_plugin.sprx | awk '{print $5}')"

echo "== 量级对照：libc / polarssl / 业务 各自 text 贡献 =="
echo -n "  libc.text 之和: "
/opt/ps3dk/ps3dev/ppu/bin/ppu-nm -S --defined-only /tmp/full.elf 2>/dev/null | grep -c ' T ' | sed 's/$/ 个全局函数/'
echo -n "  是否含 vsnprintf/printf 等 libc 实现: "
/opt/ps3dk/ps3dev/ppu/bin/ppu-nm /tmp/full.elf 2>/dev/null | grep -cE ' (T|t) (_?printf|_?vfprintf|_?snprintf|_?malloc)$' | sed 's/$/ 处/'

echo "== 恢复默认 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B > /tmp/build.log 2>&1; echo "  rc=$?"
