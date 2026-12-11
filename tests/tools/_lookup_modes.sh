#!/bin/sh
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

for m in 1 2; do
    echo "== AMG_LOOKUP_MODE=$m"
    rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
    make -B AMG_LOOKUP_MODE=$m > /tmp/mode$m.log 2>&1
    echo "  rc=$?  warn=$(grep -cE 'warning:|error:' /tmp/mode$m.log || true)"
    grep -E 'CFG|!!' /tmp/mode$m.log | sed 's/^/    /'
    grep -E 'warning:|error:' /tmp/mode$m.log | head -5 | sed 's/^/    /'
    ls -l ps3_cd_info_plugin.sprx 2>/dev/null | awk '{print "  sprx="$5}'
done

echo "== 二分产物应被自检判死（期望 rc=1）"
PF_MAKE_ARGS="AMG_LOOKUP_MODE=2" sh /build/tests/tools/_preflight.sh > /tmp/pf_mode.log 2>&1
echo "  preflight(MODE=2) rc=$?"
grep -E 'FAIL' /tmp/pf_mode.log | sed 's/^/    /'

echo "== 默认产物应通过（期望 rc=0）"
sh /build/tests/tools/_preflight.sh > /tmp/pf_ok.log 2>&1
echo "  preflight(默认) rc=$?"

echo "== 恢复默认"
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B > /tmp/build.log 2>&1
echo "  rc=$?  warn=$(grep -cE 'warning:|error:' /tmp/build.log || true)"
