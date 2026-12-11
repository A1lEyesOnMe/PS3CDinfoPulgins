#!/bin/sh
# 把所有 shell 脚本的 CR 去掉（CRLF 会让参数尾部带上 \r，比较永远不等）
set -u
cd /build || exit 1
n=0
for f in $(find . -type f -name '*.sh'); do
    if grep -q "$(printf '\r')" "$f"; then
        sed -i "s/$(printf '\r')\$//" "$f"
        echo "  fixed $f"
        n=$((n + 1))
    fi
done
echo "fixed=$n"
