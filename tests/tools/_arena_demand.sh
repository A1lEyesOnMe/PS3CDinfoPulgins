#!/bin/sh
set -u
cd /build/tests || exit 1
CC=gcc
$CC -std=c99 -O1 -Wall -Wextra -I../include -o /tmp/arena_demand \
    test_arena_demand.c ../src/amg_response.c 2>&1 | grep -E 'warning:|error:' 
/tmp/arena_demand
echo "== 对照：amg_response.h 里的容量常量 =="
grep -nE 'AMG_MIN_SCRATCH_SIZE|AMG_RECOMMENDED_BUF_SIZE|AMG_IMAGE_BUF_SIZE' ../include/amg_response.h
