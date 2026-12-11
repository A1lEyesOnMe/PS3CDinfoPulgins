#!/bin/sh
# 构建"关看门狗"变体：make ENABLE_WATCHDOG=0（环境同 _preflight.sh）
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1
make -B ENABLE_WATCHDOG=0 > /tmp/make_nowd.log 2>&1
rc=$?
echo "make rc=$rc"
grep -B3 -A10 'error' /tmp/make_nowd.log | head -60
ls -la ps3_cd_info_plugin.sprx
echo "wd-strings(expect 0):"
strings ps3_cd_info_plugin.sprx | grep -cE 'cdinfo_nowd|cdinfo_wd_boots|cdinfo-wd'
echo "probe-strings(expect present):"
strings ps3_cd_info_plugin.sprx | grep -E 'after boot_gate|Cache initialized'
