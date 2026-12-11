#!/bin/sh
# 部署前自检（只针对"轮 4 完整产物"）：构建干净、非裁剪、开关全默认、体积在区间内。
# 轮 1~3 的二分产物（探针 / 安全模式 / 查询档位 1|2）故意会挂在这里，那是预期。
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

fail=0
say() { printf '%s\n' "$1"; }

rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
# PF_MAKE_ARGS 可透传开关，用来验证"二分产物应当被判死"这件事
# 用法： PF_MAKE_ARGS="AMG_LOOKUP_MODE=2" sh _preflight.sh
# shellcheck disable=SC2086
make -B ${PF_MAKE_ARGS:-} > /tmp/pre.log 2>&1
rc=$?
warn=$(grep -cE 'warning:|error:' /tmp/pre.log || true)

[ "$rc" = 0 ]   && say "  [OK]   构建 rc=0"            || { say "  [FAIL] 构建 rc=$rc"; fail=1; }
[ "$warn" = 0 ] && say "  [OK]   warning/error=0"      || { say "  [FAIL] warning/error=$warn"; fail=1; }

if grep -q '!!' /tmp/pre.log; then
    say "  [FAIL] 构建自报是二分/裁剪产物："
    grep '!!' /tmp/pre.log | sed 's/^/           /'
    fail=1
else
    say "  [OK]   非二分/裁剪产物"
fi

cfg=$(grep '  CFG  ' /tmp/pre.log | tail -1)
say "  配置： ${cfg:-（未打印 CFG，检查 makefile）}"
echo "$cfg" | grep -qE 'cover=\[[1-9]' && { say "  [FAIL] cover 非默认"; fail=1; }
echo "$cfg" | grep -qE 'extra=\[[1-9]' && { say "  [FAIL] extra 非默认"; fail=1; }
echo "$cfg" | grep -qE 'lookup=\[[1-9]' && { say "  [FAIL] lookup 非 0"; fail=1; }

sz=$(ls -l ps3_cd_info_plugin.sprx 2>/dev/null | awk '{print $5}')
if [ -z "${sz:-}" ]; then say "  [FAIL] 无产物"; fail=1
elif [ "$sz" -lt 700000 ]; then say "  [FAIL] 体积 $sz 偏小（完整构建应 ~730K）"; fail=1
else say "  [OK]   体积 $sz"; fi

grep -q 'prx-gen check: module.prx' /tmp/pre.log && grep -q '^  OK$' /tmp/pre.log \
    && say "  [OK]   prx-gen check 通过" || { say "  [FAIL] prx-gen check 未通过"; fail=1; }

imp=$(grep -o 'imports *[0-9]* record' /tmp/pre.log | tail -1 | awk '{print $2}')
[ "${imp:-0}" = 2 ] && say "  [OK]   导入 $imp 条（sys_net / sysPrxForUser）" \
                    || say "  [WARN] 导入 ${imp:-?} 条，与预期 2 不同"

echo
if [ "$fail" = 0 ]; then echo "PREFLIGHT PASS — 产物可用于轮 4"; exit 0; fi
echo "PREFLIGHT FAIL — 不要部署"; exit 1
