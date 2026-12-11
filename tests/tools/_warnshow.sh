#!/bin/sh
set -u
for f in boundaries pipeline_mb mb_reentrancy redirect_uninit; do
    echo "== $f"
    grep -E 'warning:' "/tmp/b_$f.log" 2>/dev/null | sed 's/^/   /' | head -6
done
