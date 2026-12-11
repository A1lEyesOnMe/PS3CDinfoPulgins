#!/bin/sh
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1
NM=/opt/ps3dk/ps3dev/ppu/bin/ppu-nm

rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B >/tmp/a.log 2>&1 && cp module.elf /tmp/full.elf
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B ENABLE_PROBE_LEVEL=1 >/tmp/b.log 2>&1 && cp module.elf /tmp/probe.elf

$NM /tmp/full.elf 2>/dev/null | awk '{print $3}' | sort -u > /tmp/s_full.txt
$NM /tmp/probe.elf 2>/dev/null | awk '{print $3}' | sort -u > /tmp/s_probe.txt
echo "符号数 full=$(wc -l < /tmp/s_full.txt)  probe=$(wc -l < /tmp/s_probe.txt)"
echo "仅在 full 里出现的符号数: $(comm -23 /tmp/s_full.txt /tmp/s_probe.txt | wc -l)"

echo "== 仅在完整构建里出现的前 20 个符号 =="
comm -23 /tmp/s_full.txt /tmp/s_probe.txt | grep -vE '^(\.|_|$)' | head -20
echo "== 其中 PolarSSL 相关计数 =="
comm -23 /tmp/s_full.txt /tmp/s_probe.txt | grep -cE '^(ssl|tls|mpi|x509|rsa|sha|cipher|aes|gcm|ctr_drbg|entropy)_' || true

echo "== 段大小对比（text/data/rodata）=="
/opt/ps3dk/ps3dev/ppu/bin/ppu-size /tmp/full.elf 2>/dev/null | tail -2
/opt/ps3dk/ps3dev/ppu/bin/ppu-size /tmp/probe.elf 2>/dev/null | tail -2
