#!/bin/sh
# 规范交叉构建：设好 PS3DK 五件套 env，make -B，打印 warning 计数与告警明细。
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"

echo "== portlibs/lib"
ls -1 "$PS3DEV/portlibs/ppu/lib" || true
echo "== gcc version"
"$PS3DEV/ppu/bin/ppu-gcc" --version | head -1
echo "== prx-gen"
"$PS3DK_TOOLBIN/prx-gen" --version 2>&1 | head -2

cd /build || exit 1
echo "== clean build"
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx module.elf module.prx
make -B > /tmp/build.log 2>&1
rc=$?
echo "== make rc=$rc"
echo "== warnings/errors"
grep -nE "warning:|error:|Error|undefined reference" /tmp/build.log | head -60
echo "== log tail"
tail -20 /tmp/build.log
echo "== artifacts"
ls -l ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx module.prx 2>&1
exit $rc
