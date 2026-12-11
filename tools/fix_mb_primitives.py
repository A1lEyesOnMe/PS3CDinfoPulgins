#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把两处已被真机证伪的原语从 src/musicbrainz.c 里替换掉：
   1) mb_wait_for_socket() 里的 sys_net_if_ctl 门控 → 用 socket() 合法性轮询
   2) mb_sleep_us() 里的 select(0,...) 延迟 → sys_timer_usleep
   只改这两处，其余不动。"""
import io, re, sys

PATH = r"D:\PS3CDinfoPulgins\src\musicbrainz.c"
text = io.open(PATH, encoding="utf-8").read()
orig = text

# ---------- 1. mb_sleep_us ----------
old_sleep = """    struct timeval tv;
    tv.tv_sec  = (long)(us / 1000000ULL);
    tv.tv_usec = (long)(us % 1000000ULL);
    select(0, NULL, NULL, NULL, &tv);"""
new_sleep = """    /* 2026-12-08 真机实证：select(0,...) 在 VSH loader 线程里直接卡死
     * （netprobe 第一版 L0/L1/L2 全部只写出一行）。sys_timer_usleep 同轮实测可用。 */
    sys_timer_usleep(us);"""

if old_sleep not in text:
    print("FAIL: mb_sleep_us body not found", file=sys.stderr); sys.exit(1)
text = text.replace(old_sleep, new_sleep, 1)

# ---------- 2. mb_wait_for_socket ----------
start_marker = "static int mb_wait_for_socket(void) {"
i = text.find(start_marker)
if i < 0:
    print("FAIL: mb_wait_for_socket not found", file=sys.stderr); sys.exit(1)

# 找函数结尾（花括号配平）
j = text.find("{", i)
depth = 0
k = j
while k < len(text):
    if text[k] == "{":
        depth += 1
    elif text[k] == "}":
        depth -= 1
        if depth == 0:
            break
    k += 1
if depth != 0:
    print("FAIL: brace match failed", file=sys.stderr); sys.exit(1)

new_func = """static int mb_wait_for_socket(void) {
    int tries;

    /* 2026-12-08 真机双对照结论：sys_net_if_ctl(GET_MEMORY_FREE_CURRENT) 在
     * VSH 裸线程里必挂（15s/60s 延时、先建 socket、先初始化网络四种变体全挂），
     * 而且这个门控并非必要——移除后 socket() 立刻返回合法 fd 0x40000000。
     * 改成用 socket() 返回值合法性做就绪判据，与 netprobe L7 的 S0 段一致。 */
    for (tries = 0; tries < MB_SOCK_MAX_TRIES; tries++) {
        int probe = socket(AF_INET, SOCK_STREAM, 0);
        if (probe >= 0) {
            socketclose(probe);
            return 0;
        }
        amg_drain_pending();          /* 等待期解 VSH 持锁，别让它干等 */
        sys_timer_usleep(MB_SOCK_RETRY_US);
    }
    debug_log(DEBUG_LEVEL_ERROR, "mb: net stack not ready after %d tries", tries);
    return -1;
}"""

text = text[:i] + new_func + text[k+1:]

io.open(PATH, "w", encoding="utf-8").write(text)
print("patched:", PATH)
print("delta bytes:", len(text) - len(orig))
