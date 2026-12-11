#!/bin/sh
# 三段式规格的三种构建都必须 0 warning 且能出 SPRX。
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

one() {
    label="$1"; shift
    rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
    make -B "$@" > /tmp/spec.log 2>&1
    rc=$?
    warn=$(grep -cE 'warning:|error:' /tmp/spec.log || true)
    ok=$(grep -c 'prx-gen check: .*' /tmp/spec.log || true)
    sz=$(ls -l ps3_cd_info_plugin.sprx 2>/dev/null | awk '{print $5}')
    printf '  %-42s rc=%s warn=%s sprx=%s\n' "$label" "$rc" "$warn" "${sz:-缺失}"
    [ "$rc" = 0 ] || grep -E 'error:|Error [0-9]' /tmp/spec.log | head -5
}

echo "== 三阶段规格构建 =="
one "阶段1 默认（严格 sci 形态）"
one "阶段2 +COVER（图像引用槽）"        AMG_ENABLE_COVER=1
one "阶段3 +EXTRA_SLOTS（日期/时长）"   AMG_ENABLE_EXTRA_SLOTS=1
one "全开（COVER+EXTRA）"              AMG_ENABLE_COVER=1 AMG_ENABLE_EXTRA_SLOTS=1

echo "== 恢复默认构建 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B > /tmp/build.log 2>&1
echo "  rc=$?  warn=$(grep -cE 'warning:|error:' /tmp/build.log || true)"
