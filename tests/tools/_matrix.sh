#!/bin/sh
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

run() {
    label="$1"; shift
    echo "===== $label"
    rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
    make -B "$@" > /tmp/mx.log 2>&1
    rc=$?
    n=$(grep -cE 'warning:|error:' /tmp/mx.log || true)
    echo "  rc=$rc  warning+error=$n"
    grep -E 'error:|warning:|Error [0-9]' /tmp/mx.log | head -6 | sed 's/^/    /'
}

run "default"
run "safe mode"      ENABLE_SAFE_MODE=1
run "probe L2"       ENABLE_PROBE_LEVEL=2
run "probe L3"       ENABLE_PROBE_LEVEL=3
run "probe L4"       ENABLE_PROBE_LEVEL=4
run "probe L5"       ENABLE_PROBE_LEVEL=5
run "probe_only"     ENABLE_PROBE_ONLY=1
