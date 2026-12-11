#!/bin/sh
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

echo "== 探针构建：应出现告警 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B ENABLE_PROBE_LEVEL=1 2>&1 | grep -E '探针|SPRX ' 
sz=$(ls -l ps3_cd_info_plugin.sprx | awk '{print $5}')
echo "  size=$sz"

echo "== 默认构建：不应出现告警 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
out=$(make -B 2>&1)
echo "$out" | grep -c '探针' | sed 's/^/  探针告警行数=/'
echo "$out" | grep -E 'SPRX |DONE'
sz2=$(ls -l ps3_cd_info_plugin.sprx | awk '{print $5}')
echo "  size=$sz2   warn=$(echo "$out" | grep -cE 'warning:|error:' || true)"
