#!/bin/sh
# 全套宿主机用例。每个用例独立编译到 /tmp，红了立即反映在汇总里。
# 注：sim_hook（qemu PPC 汇编仿真）随 hook 一起移除，不再有这一项。
set -u
cd /build/tests || exit 1
CC=gcc
CF="-std=c99 -O1 -g -Wall -Wextra -DHOST_TEST -I../include"

total_fail=0

build_and_run() {
    name="$1"; srcs="$2"; want_pass="$3"; extra="${4:-}"
    rm -f "/tmp/t_$name"
    # shellcheck disable=SC2086
    $CC $CF $extra -o "/tmp/t_$name" $srcs >"/tmp/b_$name.log" 2>&1
    brc=$?
    if [ $brc -ne 0 ]; then
        echo "  [BUILD FAIL] $name (rc=$brc)"
        grep -E 'error:|warning:' "/tmp/b_$name.log" | head -8 | sed 's/^/      /'
        total_fail=$((total_fail + 1))
        return
    fi
    warn=$(grep -cE 'warning:' "/tmp/b_$name.log" || true)
    /tmp/t_$name >"/tmp/r_$name.log" 2>&1
    rrc=$?
    line=$(grep -E 'RESULT:|ALL |ALL PASS|ALL TESTS' "/tmp/r_$name.log" | tail -1)
    printf '  %-22s rc=%d warn=%s  %s\n' "$name" "$rrc" "$warn" "${line:-（无汇总行）}"
    if [ "$rrc" != "$want_pass" ]; then
        sed 's/^/      /' "/tmp/r_$name.log" | tail -12
        total_fail=$((total_fail + 1))
    fi
}

echo "===== 1) AMG 编码器"
build_and_run boundaries   "test_boundaries.c ../src/amg_response.c ../src/toc_reader.c ../src/musicbrainz.c" 0
build_and_run track99      "test_99track.c ../src/amg_response.c" 0
build_and_run amg_cover    "test_amg_cover.c ../src/amg_response.c" 0
build_and_run amg_slots    "test_amg_slots.c ../src/amg_response.c" 0
build_and_run amg_fixture  "test_amg_fixture.c ../src/amg_response.c" 0
# 扩展规格：同一份源码用 -DAMG_ENABLE_EXTRA_SLOTS=1 编
build_and_run amg_ext      "test_amg_ext.c ../src/amg_response.c" 0 "-DAMG_ENABLE_EXTRA_SLOTS=1"

echo "===== 2) MusicBrainz 链路（真实解析器）"
build_and_run mb_discid    "test_mb_discid.c ../src/toc_reader.c" 0
build_and_run rgid         "test_rgid.c ../src/musicbrainz.c ../src/amg_response.c ../src/toc_reader.c" 0
build_and_run pipeline_mb  "test_pipeline_mb.c ../src/musicbrainz.c ../src/amg_response.c ../src/toc_reader.c" 0

echo "===== 3) 并发与未初始化"
build_and_run mb_reentrancy "test_mb_reentrancy.c ../src/musicbrainz.c" 0
build_and_run redirect_uninit "test_redirect_uninit.c ../src/musicbrainz.c" 0
# 套件碟数/碟号解析：单文件（内部 #include musicbrainz.c 访问 static 解析函数）
build_and_run disc_info  "test_disc_info.c" 0

echo
if [ "$total_fail" = 0 ]; then
    echo "ALL SUITES PASSED"
    exit 0
else
    echo "FAILED SUITES: $total_fail"
    exit 1
fi
