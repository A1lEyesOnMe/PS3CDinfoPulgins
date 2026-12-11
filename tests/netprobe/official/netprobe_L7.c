/*
 * netprobe L7 — 官方 SDK 4.75 版（与 netprobe_off.c 同一套兼容层）
 *
 * 目的：把 12-09 那份 L7 探针用官方工具链重写一遍，验证三件事：
 *   1. XMB 就绪之后，裸 socket 原语（socket/socketclose/UDP connect/
 *      getsockname/setsockopt/bind/listen）在 VSH 里是否都可返回；
 *   2. 回环 8790 上自建的监听器能不能 accept 到东西；
 *   3. cellHttp 全链路（CreateClient → ParseUri → CreateTransaction →
 *      AddHeader → SendRequest → RecvResponse）在官方构建下能不能跑通。
 *
 * 官方工具链会在链接期自动补 TOC 保存/恢复，所以这里不再需要
 * NP_R2_SAVE / NP_R2_RESTORED 那种手写保护——这本身就是要验证的东西。
 *
 * 日志：/dev_hdd0/tmp/netprobe.log（cellFs 直写，不经 stdio）
 */

#include <stdint.h>
#include <string.h>

#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/prx.h>
#include <sys/select.h>
#include <sys/fs_external.h>
#include <cell/fs/cell_fs_file_api.h>

#include <netex/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <cell/http.h>

#ifndef TARGET_IP
#define TARGET_IP   "192.168.1.1"
#endif
#ifndef TARGET_PORT
#define TARGET_PORT 80
#endif

#define LOG_PATH        "/dev_hdd0/tmp/netprobe.log"
#define LISTEN_PORT     8790
#define LEG_TIMEOUT_US  (10ULL * 1000 * 1000)

/* ------------------------------------------------------------------ */
/* 日志                                                                */
/* ------------------------------------------------------------------ */
unsigned int np_parse_ip(const char *s);   /* 定义在文件末尾 */

static void np_log(const char *msg)
{
    int fd;
    uint64_t written = 0;
    if (cellFsOpen(LOG_PATH, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_APPEND,
                   &fd, NULL, 0) == 0) {
        cellFsWrite(fd, msg, strlen(msg), &written);
        cellFsFsync(fd);
        cellFsClose(fd);
    }
}

static void np_log_u32(const char *prefix, unsigned int v, const char *suffix)
{
    char buf[64];
    char tmp[16];
    int i = 0, j = 0;
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    if (v == 0) {
        buf[i++] = '0';
    } else {
        while (v > 0) { tmp[j++] = (char)('0' + (v % 10)); v /= 10; }
        while (j > 0) { buf[i++] = tmp[--j]; }
    }
    if (suffix) { j = 0; while (suffix[j] && i < 60) { buf[i++] = suffix[j++]; } }
    buf[i] = 0;
    np_log(buf);
}

static void np_log_hex(const char *prefix, unsigned int v, const char *suffix)
{
    static const char hex[] = "0123456789abcdef";
    char buf[64];
    int i = 0, shift;
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    buf[i++] = '0'; buf[i++] = 'x';
    for (shift = 28; shift >= 0; shift -= 4) buf[i++] = hex[(v >> shift) & 0xF];
    if (suffix) { int j = 0; while (suffix[j] && i < 60) buf[i++] = suffix[j++]; }
    buf[i] = 0;
    np_log(buf);
}

static void np_pause(void) { sys_timer_usleep(200000); }

/* ------------------------------------------------------------------ */
/* 回环监听线程：accept 一次，回 "LOOPBACK-OK"                          */
/* ------------------------------------------------------------------ */
static volatile int g_listener_fd = -1;

static void np_listen_thread(uint64_t arg)
{
    (void)arg;
    for (;;) {
        int client;
        if (g_listener_fd < 0) { sys_timer_usleep(200000); continue; }
        client = accept(g_listener_fd, NULL, NULL);
        if (client < 0) { sys_timer_usleep(100000); continue; }
        np_log("S11: accept ok\n");
        {
            static const char body[] = "LOOPBACK-OK";
            char resp[128];
            int n = 0;
            const char *p = "HTTP/1.0 200 OK\r\nContent-Length: 11\r\n\r\n";
            while (*p) resp[n++] = *p++;
            p = body; while (*p) resp[n++] = *p++;
            send(client, resp, n, 0);
        }
        socketclose(client);
    }
}

/* ------------------------------------------------------------------ */
/* cellHttp 一条腿                                                      */
/* ------------------------------------------------------------------ */
static int np_http_get(const char *url, unsigned int *status_out,
                       unsigned int *bytes_out)
{
    CellHttpClientId client = 0;
    CellHttpTransId  trans  = 0;
    CellHttpUri      uri;
    char             uriPool[1024];
    size_t           poolSize = 0;
    size_t           sent     = 0;
    int              rc, code = 0;
    int              total = 0;
    char             buf[512];

    *status_out = 0;
    *bytes_out  = 0;

    rc = cellHttpCreateClient(&client);
    if (rc < 0 || !client) { np_log_u32("L7: CreateClient rc=", (unsigned int)rc, "\n"); return -1; }

    cellHttpClientSetConnTimeout(client, 10 * 1000 * 1000);
    cellHttpClientSetRecvTimeout(client, 10 * 1000 * 1000);

    rc = cellHttpUtilParseUri(NULL, url, NULL, 0, &poolSize);
    if (rc < 0 || poolSize > sizeof uriPool) { np_log("L7: ParseUri(pool) fail\n"); goto done; }
    rc = cellHttpUtilParseUri(&uri, url, uriPool, poolSize, NULL);
    if (rc < 0) { np_log("L7: ParseUri fail\n"); goto done; }

    rc = cellHttpCreateTransaction(&trans, client, CELL_HTTP_METHOD_GET, &uri);
    if (rc < 0) { trans = 0; np_log_u32("L7: CreateTransaction rc=", (unsigned int)rc, "\n"); goto done; }

    {
        CellHttpHeader agent = { "User-Agent", "ps3-netprobe-l7" };
        cellHttpRequestAddHeader(trans, &agent);
    }

    rc = cellHttpSendRequest(trans, NULL, 0, &sent);
    if (rc < 0) { np_log_u32("L7: SendRequest rc=", (unsigned int)rc, "\n"); goto done; }

    rc = cellHttpResponseGetStatusCode(trans, &code);
    if (rc < 0) { np_log_u32("L7: GetStatusCode rc=", (unsigned int)rc, "\n"); goto done; }
    *status_out = (unsigned int)code;

    for (;;) {
        size_t got = 0;
        rc = cellHttpRecvResponse(trans, buf, sizeof buf, &got);
        if (rc < 0) { np_log_u32("L7: RecvResponse rc=", (unsigned int)rc, "\n"); break; }
        if (got == 0) break;
        total += (int)got;
        if (total > 4096) break;
    }
    *bytes_out = (unsigned int)total;

done:
    if (trans)  cellHttpDestroyTransaction(trans);
    if (client) cellHttpDestroyClient(client);
    return (*status_out || *bytes_out) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* 探针主体                                                            */
/* ------------------------------------------------------------------ */
static void np_run_leg(const char *name, const char *url)
{
    unsigned int status = 0, bytes = 0;
    int rc = np_http_get(url, &status, &bytes);
    np_log("L7: ");
    np_log(name);
    np_log(rc == 0 ? " OK" : " FAIL");
    np_log_u32(" status=", status, "");
    np_log_u32(" bytes=", bytes, "\n");
}

static void np_worker(uint64_t arg)
{
    (void)arg;

    np_log("=== netprobe L7 (official SDK 4.75) ===\n");

    /* S0: r13 打点 + 等网栈就绪（用 socket 返回值合法性做判据） */
    {
        unsigned long tp;
        int tries, fd = -1;
        __asm__ __volatile__("mr %0, 13" : "=r"(tp));
        np_log_hex("S0: r13=", (unsigned int)tp, "\n");
        for (tries = 0; tries < 40; tries++) {
            fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd >= 0) { socketclose(fd); break; }
            sys_timer_usleep(1000000);
        }
        np_log_u32("S0: wait done tries=", (unsigned int)tries, "\n");
    }

    /* S1/S2: socket + socketclose */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        np_log_u32("S1: fd=", (unsigned int)fd, "\n");
        if (fd >= 0) { socketclose(fd); np_log("S2: socketclose returned\n"); }
    }

    /* S3~S5: UDP connect + getsockname（照抄上游 getLocalIpv4） */
    {
        int udp = socket(AF_INET, SOCK_DGRAM, 0);
        np_log_u32("S3: udp fd=", (unsigned int)udp, "\n");
        if (udp >= 0) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port   = htons(9);
            to.sin_addr.s_addr = np_parse_ip("127.0.0.1");
            np_log("S4: udp connect ...\n");
            np_log_u32("S4: connect ret=", (unsigned int)connect(udp, (struct sockaddr *)&to, sizeof to), "\n");
            {
                struct sockaddr_in me;
                socklen_t len = sizeof me;
                int rc = getsockname(udp, (struct sockaddr *)&me, &len);
                np_log_u32("S5: getsockname ret=", (unsigned int)rc, "\n");
                if (rc == 0) np_log_hex("S5: local ip=", (unsigned int)me.sin_addr.s_addr, "\n");
            }
            socketclose(udp);
            np_log("S5: udp probe closed\n");
        }
    }

    /* S6~S10: 回环监听器 */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in me;
        int on = 1;
        np_log_u32("S6: listener socket fd=", (unsigned int)fd, "\n");
        if (fd >= 0) {
            memset(&me, 0, sizeof me);
            me.sin_family = AF_INET;
            me.sin_port   = htons(LISTEN_PORT);
            me.sin_addr.s_addr = np_parse_ip("127.0.0.1");

            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
            np_log("S7: setsockopt returned\n");
            np_log_u32("S8: bind ret=", (unsigned int)bind(fd, (struct sockaddr *)&me, sizeof me), "\n");
            np_log_u32("S9: listen ret=", (unsigned int)listen(fd, 4), "\n");
            g_listener_fd = fd;
            np_log("S10: bound on 127.0.0.1:8790\n");
        }
    }

    /* S11: 起监听线程 */
    {
        sys_ppu_thread_t tid;
        int rc = sys_ppu_thread_create(&tid, np_listen_thread, 0, 0x400, 0x4000, 0, "np-listen");
        np_log_u32("S11: listen thread create rc=", (unsigned int)rc, "\n");
    }
    sys_timer_usleep(1000000);

    /* L7: cellHttp 七条腿
     *   1 回环：验证自建监听 + cellHttp 全链路
     *   2 网关：局域网控制组
     *   3 本机 80
     *   4 Mac 192.168.1.7:8080 —— 部署测试机（需在跑 http.server）
     *   5 114.114.114.114 —— 公网 IP 字面量，绕开 DNS
     *   6 musicbrainz.org 明文 —— 预期 301，证明 TCP+DNS+HTTP 通
     *   7 musicbrainz.org https —— 真目标；固件 TLS 能不能过，就看这一条
     */
    np_run_leg("leg1 loopback",   "http://127.0.0.1:8790/");
    np_run_leg("leg2 gateway",    "http://" TARGET_IP ":" "80" "/");
    np_run_leg("leg3 self80",     "http://127.0.0.1/");
    np_run_leg("leg4 mac",        "http://192.168.1.7:8080/");
    np_run_leg("leg5 public-ip",  "http://114.114.114.114/");
    np_run_leg("leg6 mb-plain",   "http://musicbrainz.org/");
    np_run_leg("leg7 mb-https",   "https://musicbrainz.org/ws/2/discid/XnSg7QZdBq2WNqE3nQkE1j.bYSM-?fmt=json");

    np_log("PROBE DONE\n");
    for (;;) sys_timer_usleep(1000000);
}

/* 纯整数点分十进制解析（官方 SDK 也有 inet_addr，但这里保持与 netprobe 一致） */
unsigned int np_parse_ip(const char *s)
{
    unsigned int parts[4] = {0, 0, 0, 0};
    int idx = 0;
    while (*s && idx < 4) {
        if (*s >= '0' && *s <= '9') { parts[idx] = parts[idx] * 10 + (unsigned int)(*s - '0'); }
        else if (*s == '.') { idx++; }
        s++;
    }
    return (parts[0]) | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
}

/* ------------------------------------------------------------------ */
/* 模块入口                                                            */
/* ------------------------------------------------------------------ */
SYS_MODULE_INFO( netprobe_l7, 0, 1, 1 );
SYS_MODULE_START( module_start );

int module_start(uint64_t arg)
{
    sys_ppu_thread_t tid;
    (void)arg;
    np_log("netprobe L7: module_start entered\n");
    {
        int rc = sys_ppu_thread_create(&tid, np_worker, 0, 0x400, 0x4000, 0, "np-worker");
        np_log_u32("netprobe L7: worker create rc=", (unsigned int)rc, "\n");
    }
    sys_ppu_thread_exit(0);
    return 0;
}
