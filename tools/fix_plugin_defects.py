#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""cdinfo 插件缺陷修复（不含日志轮转，用户明确暂不处理）。

1) amg_open_listener 用 close() 关 socket -> socketclose()
2) amg_build_head() 对非正 body_len 输出 "0"
3) amg_dump_request() 限制 dump 总量（512 字节后打一行 truncated）
4) 两个线程在开关缺失时静默 return -> 补一行 debug_log
5) request 缓冲 2KB -> 4KB
6) httpprobe 不再 cellHttpInit/cellHttpsInit，末尾 Destroy trans/client
7) mb_bio_recv: recv()==0 返回 0（干净 EOF），错误才 CONN_RESET
8) mb_http_get 读循环区分 EOF(0) 与错误(<0)
9) mb_http_get cleanup: socketclose(fd) 取代"永不关闭"
"""
import io, sys

SRV = r"D:\PS3CDinfoPulgins\src\amg_server.c"
MB  = r"D:\PS3CDinfoPulgins\src\musicbrainz.c"

def patch(path, pairs):
    text = io.open(path, encoding="utf-8").read()
    for old, new in pairs:
        if old not in text:
            print(f"FAIL in {path}:\n{old[:90]}", file=sys.stderr)
            sys.exit(1)
        if text.count(old) != 1:
            print(f"AMBIGUOUS in {path}: {old[:60]}", file=sys.stderr)
            sys.exit(1)
        text = text.replace(old, new, 1)
    io.open(path, "w", encoding="utf-8").write(text)
    print("patched", path)

patch(SRV, [
    # 1) close -> socketclose
    ("""    if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        close(fd);
        return -1;""",
     """    if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        socketclose(fd);          /* close() 在 VSH 里会挂住调用线程（M3 实证） */
        return -1;"""),
    ("""    if (listen(fd, 4) < 0) {
        close(fd);
        return -1;""",
     """    if (listen(fd, 4) < 0) {
        socketclose(fd);
        return -1;"""),

    # 2) build_head 非正长度
    ("""    if (v == 0) digits[i++] = '0';
    while (v > 0)""",
     """    if (v <= 0) digits[i++] = '0';   /* 非正长度也要给出一个数字 */
    while (v > 0)"""),

    # 3) dump 上限
    ("""    for (off = 0; off < len; off += 40) {
        int n = len - off;
        int i, w;
        if (n > 40) n = 40;""",
     """    for (off = 0; off < len; off += 40) {
        int n = len - off;
        int i, w;
        if (off >= 512) {                 /* 只 dump 前 512 字节，防刷屏 */
            debug_log(DEBUG_LEVEL_INFO, "amg_server: req ... (%d bytes total)", len);
            break;
        }
        if (n > 40) n = 40;"""),

    # 4) 静默 return 补日志（watch）
    ("""    (void)arg;
    if (!amg_flag_exists(CDINFO_ENABLE_FLAG)) return;   /* 总开关缺失：惰性退出 */
    amg_sleep_us(AMG_XMB_SETTLE_US);""",
     """    (void)arg;
    if (!amg_flag_exists(CDINFO_ENABLE_FLAG)) {         /* 总开关缺失：惰性退出 */
        debug_log(DEBUG_LEVEL_INFO, "amg_watch: disabled (no %s)", CDINFO_ENABLE_FLAG);
        return;
    }
    amg_sleep_us(AMG_XMB_SETTLE_US);"""),

    # 4b) 静默 return 补日志（serve）
    ("""    (void)arg;
    if (!amg_flag_exists(CDINFO_ENABLE_FLAG)) return;   /* 总开关缺失：惰性退出 */""",
     """    (void)arg;
    if (!amg_flag_exists(CDINFO_ENABLE_FLAG)) {         /* 总开关缺失：惰性退出 */
        debug_log(DEBUG_LEVEL_INFO, "amg_serve: disabled (no %s)", CDINFO_ENABLE_FLAG);
        return;
    }"""),

    # 5) request 缓冲 2KB -> 4KB
    ("#define AMG_REQUEST_MAX       2048",
     "#define AMG_REQUEST_MAX       4096   /* 2KB 曾把落在 2KB 之后的 BIN magic 截掉 */"),

    # 6) httpprobe: 不再 init（VSH 已初始化 HTTP 栈），并回收 trans/client
    ("""        debug_log(DEBUG_LEVEL_INFO, "httpprobe: init begin");
        rc = cellHttpInit(hp_pool, sizeof hp_pool);
        debug_log(DEBUG_LEVEL_INFO, "httpprobe: cellHttpInit rc=0x%x", rc);
        if (rc == 0) {
            rc = cellHttpsInit(0, NULL);
            debug_log(DEBUG_LEVEL_INFO, "httpprobe: cellHttpsInit rc=0x%x", rc);
        }
        if (rc == 0) {""",
     """        /* 不再调 cellHttpInit/cellHttpsInit：VSH 已经初始化过 HTTP 栈
         * （上游 simple-cd-info 全程不 init，musicbrainz.c 同策略）。两套假设
         * 同时存在是上一轮的隐患。hp_pool 保留只为对齐历史日志。 */
        (void)hp_pool;
        debug_log(DEBUG_LEVEL_INFO, "httpprobe: using vsh http stack (no init)");
        rc = 0;
        if (rc == 0) {"""),

    ("""            cellHttpResponseGetStatusCode(trans_id, &status);
            debug_log(DEBUG_LEVEL_INFO, "httpprobe: done status=%d got=%u",
                      (int)status, (unsigned)got_total);
        }""",
     """            cellHttpResponseGetStatusCode(trans_id, &status);
            debug_log(DEBUG_LEVEL_INFO, "httpprobe: done status=%d got=%u",
                      (int)status, (unsigned)got_total);
        }
        /* 探针也要收尾，别把 client/transaction 挂在那里 */
        if (trans_id)  cellHttpDestroyTransaction(trans_id);
        if (client_id) cellHttpDestroyClient(client_id);
        debug_log(DEBUG_LEVEL_INFO, "httpprobe: destroyed");"""),
])

patch(MB, [
    # 7) recv()==0 是干净 EOF
    ("""    n = (int)recv(fd, buf, len, 0);
    if (n < 0) return POLARSSL_ERR_NET_CONN_RESET;
    if (n == 0) return POLARSSL_ERR_NET_CONN_RESET;  /* EOF=对端关闭 */
    return n;""",
     """    n = (int)recv(fd, buf, len, 0);
    if (n < 0) return POLARSSL_ERR_NET_CONN_RESET;   /* 真错误 */
    if (n == 0) return 0;                            /* 干净 EOF：ssl_read 会返回 0 */
    return n;"""),

    # 8) 读循环区分 EOF 与错误
    ("""        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if (mb_now_us() > deadline) break;
            continue;
        }
        if (ret <= 0) break;   /* EOF（Connection: close）*/""",
     """        if (ret == POLARSSL_ERR_NET_WANT_READ ||
            ret == POLARSSL_ERR_NET_WANT_WRITE) {
            if (mb_now_us() > deadline) break;
            continue;
        }
        if (ret == 0) break;                       /* EOF（Connection: close） */
        if (ret < 0) {                             /* 真错误：记下来再走 */
            debug_log(DEBUG_LEVEL_ERROR, "mb: ssl_read err 0x%x", (unsigned)ret);
            break;
        }"""),

    # 9) cleanup 关闭 socket
    ("""cleanup:
    /* 绝不 close(fd)——M3 实证必挂，故意泄漏（见头注） */
    ssl_free(&mb_ssl);""",
     """cleanup:
    /* 用 socketclose 收尾（M3 的挂死是对 newlib close() 的实证，不是 socketclose）；
     * 失败路径上 socket 已不可用时直接跳过。 */
    if (fd >= 0) { socketclose(fd); fd = -1; }
    ssl_free(&mb_ssl);"""),
])
print("done")
