#!/bin/sh
set -u
cd /build/tests || exit 1
for n in boundaries track99 amg_cover amg_slots amg_ext pipeline_mb mb_reentrancy redirect_uninit; do
    if [ -x "/tmp/t_$n" ]; then
        "/tmp/t_$n" >/dev/null 2>&1
        rc=$?
        echo "  $n rc=$rc"
    else
        echo "  $n 未编译"
    fi
done
