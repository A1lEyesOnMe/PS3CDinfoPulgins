#!/bin/sh
# run.sh —— 在 ps3dk-build 容器里编译并运行 hook 链路仿真（qemu-ppc64 用户态）。
#
# 用法（宿主机）：
#   docker exec ps3dk-build sh /build/tests/sim_hook/run.sh
#
# 三组构建：
#   baseline  期望 result=10, exit=0
#   NEG_TOC   故意不装回目标 TOC，期望 result=-1, exit=2
#   NEG_SP    故意少弹 16 字节栈帧，期望 result=-2, exit=2
# 负向对照用来证明这套判据真的会失败，而不是恒真。
set -e
cd "$(dirname "$0")"

CC=powerpc64-linux-gnu-gcc
QEMU=qemu-ppc64-static
# -mabi=elfv1 是硬要求：PS3 是 ELFv1，函数指针＝.opd 描述符。
# 用默认 ELFv2 编译时 &fn 直接是代码地址，整个仿真失去意义。
CFLAGS="-O1 -no-pie -fno-pic -static -mabi=elfv1"

run_one() {
    name="$1"; extra="$2"; want="$3"
    rm -f ".out.$name"
    $CC $CFLAGS $extra -o ".out.$name" sim_main.c hook_sim.S 2>/dev/null
    out=$($QEMU ".out.$name" 2>&1) && rc=0 || rc=$?
    line=$(printf '%s\n' "$out" | grep 'SIM result=')
    printf '%-8s rc=%d  %s\n' "$name" "$rc" "$line"
    if [ "$rc" != "$want" ]; then
        printf '  !! expected rc=%s\n' "$want"
        return 1
    fi
}

fail=0
run_one baseline "" 0        || fail=1
run_one NEG_TOC  "-DNEG_TOC" 2 || fail=1
run_one NEG_SP   "-DNEG_SP"  2 || fail=1

if [ "$fail" = 0 ]; then
    echo "ALL PASS"
else
    echo "SOME FAILED"
    exit 1
fi
