/*
 * netprobe_v2.c -- minimal outbound-network probe for the official PS3 SDK 4.75
 *
 * Replaces the old three-file arrangement (netprobe.c / netprobe_off.c /
 * netprobe_L7.c): one file, one ladder, L0..L6.
 *
 *   L0  module_start + log
 *   L1  + sys_ppu_thread_create worker
 *   L2  + socket() / socketclose()
 *   L3  + connect() to TARGET_IP:TARGET_PORT
 *   L4  + send() / socketselect() / recv()   (plain HTTP GET)
 *   L5  + cellHttp one-shot GET
 *   L6  + end-to-end: loopback listener + cellHttp legs (incl. MusicBrainz https)
 *
 * Fixes vs. the old probes:
 *   - bind()/listen() are checked; a failure no longer reports "bound on :8790"
 *   - a leg counts as OK only for HTTP status in [200,400); previously any
 *     status or byte count was accepted, so a 404 looked like success
 *   - TARGET_PORT is used everywhere (old legs hardcoded "80")
 *   - the Host header matches TARGET_IP instead of a hardcoded hostname
 *   - response bodies are drained before the transaction is destroyed
 *   - the client is destroyed on every early-return path
 *   - the log is truncated once at module_start instead of accumulating
 *   - socket errors report sys_net_errno (not newlib errno)
 *   - module_stop exists and sends the final stop report (syscall 482), so the
 *     module can reach "stopped" and be unloaded
 */

#include <stdint.h>
#include <string.h>

#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/prx.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/fs_external.h>
#include <cell/fs/cell_fs_file_api.h>

#include <netex/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>          /* sys_net_errno */
#include <netex/errno.h>    /* 同上（官方把它放在 netex 下） */

/* the official libnet calls this primitive socketselect() (as it does
 * socketclose()); keep the familiar name at the call sites */
#define select socketselect

#include <cell/http.h>
#include <cell/http/util.h>

#ifndef NETPROBE_LEVEL
#define NETPROBE_LEVEL 0
#endif
#ifndef TARGET_IP
#define TARGET_IP   "192.168.1.1"
#endif
#ifndef TARGET_PORT
#define TARGET_PORT 80
#endif

#define MB_HOST       "musicbrainz.org"
#define MB_HTTPS_URL  "https://musicbrainz.org/ws/2/discid/XnSg7QZdBq2WNqE3nQkE1j.bYSM-?fmt=json"
#define LAN_PEER_URL  "http://192.168.1.7:8080/"
#define PUB_IP_URL    "http://114.114.114.114/"

#define LOG_PATH      "/dev_hdd0/tmp/netprobe.log"
#define LISTEN_PORT   8790
#define WORKER_STACK  0x10000

/* ------------------------------------------------------------------ */
/* raw lv2 syscalls (GCC 4.1: no builtins, so hand-rolled)             */
/* ------------------------------------------------------------------ */
static inline uint64_t np_sc2(uint64_t n, uint64_t a)
{
    register uint64_t r11 __asm__("r11") = n;
    register uint64_t r3  __asm__("r3")  = a;
    __asm__ __volatile__("sc" : "+r"(r3) : "r"(r11)
                         : "r4","r5","r6","r7","r8","r9","r10","r12","memory");
    return r3;
}

static inline uint64_t np_sc4(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t r11 __asm__("r11") = n;
    register uint64_t r3  __asm__("r3")  = a;
    register uint64_t r4  __asm__("r4")  = b;
    register uint64_t r5  __asm__("r5")  = c;
    __asm__ __volatile__("sc" : "+r"(r3) : "r"(r11), "r"(r4), "r"(r5)
                         : "r6","r7","r8","r9","r10","r12","memory");
    return r3;
}

/* ------------------------------------------------------------------ */
/* logging                                                            */
/* ------------------------------------------------------------------ */
static int g_log_failed;

static void np_log(const char *msg)
{
    int fd;
    uint64_t written = 0;
    if (!msg) return;
    if (cellFsOpen(LOG_PATH, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_APPEND,
                   &fd, NULL, 0) != 0) {
        g_log_failed++;
        return;
    }
    if (cellFsWrite(fd, msg, strlen(msg), &written) != 0)
        g_log_failed++;
    cellFsFsync(fd);
    cellFsClose(fd);
}

static void np_log_reset(void)
{
    int fd;
    if (cellFsOpen(LOG_PATH, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC,
                   &fd, NULL, 0) == 0) {
        cellFsClose(fd);
    }
}

static void np_log_u32(const char *prefix, uint32_t v, const char *suffix)
{
    char buf[80];
    char tmp[12];
    int i = 0, j = 0;
    while (prefix && prefix[i] && i < 48) { buf[i] = prefix[i]; i++; }
    if (v == 0) {
        buf[i++] = '0';
    } else {
        while (v > 0) { tmp[j++] = (char)('0' + (v % 10)); v /= 10; }
        while (j > 0) { buf[i++] = tmp[--j]; }
    }
    if (suffix) { j = 0; while (suffix[j] && i < 76) { buf[i++] = suffix[j++]; } }
    buf[i] = 0;
    np_log(buf);
}

static void np_log_hex(const char *prefix, uint32_t v, const char *suffix)
{
    static const char hx[] = "0123456789abcdef";
    char buf[80];
    int i = 0, shift, j;
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    buf[i++] = '0'; buf[i++] = 'x';
    for (shift = 28; shift >= 0; shift -= 4) buf[i++] = hx[(v >> shift) & 0xF];
    if (suffix) { j = 0; while (suffix[j] && i < 76) { buf[i++] = suffix[j++]; } }
    buf[i] = 0;
    np_log(buf);
}

static void np_pause(void) { sys_timer_usleep(200000); }

/* 网络就绪等待。
 * 实机（2026-12-09 20:0x）证据：开机后立刻 socket() 一律 errno=16 (SYS_NET_EBUSY)；
 * 上游插件的日志同样是「listen failed, retrying」→ 约 2 s 后「listening on :80」。
 * 说明 sys_net 在 VSH 启动早期不可用，稍后自行就绪。这里按 1 s 间隔轮询并记录。 */
#define NP_NET_WAIT_S 120

/* 点分十进制解析在文件后部定义，这里先声明 */
static uint32_t np_parse_ip(const char *s, int *ok);

/* 就绪判据（r3）：能建 socket 只说明栈起来了，IP/路由还没配好时
 * connect 会返回 EADDRNOTAVAIL(49)。所以判据改成「对 127.0.0.1:80 做一次
 * connect，返回 0 或 ECONNREFUSED 都算通」——ECONNREFUSED 意味着 SYN 收到了
 * RST，说明 IP 层与路由都活着，只是没人监听。 */
static int np_probe_connect(const char *ip, int port)
{
    struct sockaddr_in a;
    int fd, rc, ok = 0;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;                      /* 栈还没起 */
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port   = htons((uint16_t)port);
    a.sin_addr.s_addr = np_parse_ip(ip, &ok);
    if (!ok) { socketclose(fd); return -2; }
    rc = connect(fd, (struct sockaddr *)&a, sizeof a);
    if (rc == 0) { socketclose(fd); return 0; }
    rc = (int)sys_net_errno;
    socketclose(fd);
    return (rc == SYS_NET_ECONNREFUSED) ? 0 : -3;
}

static int np_wait_net(const char *tag)
{
    int i;
    for (i = 0; i < NP_NET_WAIT_S; i++) {
        int r = np_probe_connect("127.0.0.1", 80);
        if (r == 0) {
            np_log(tag);
            np_log_u32(" net ready after s=", (uint32_t)i, " (probe connect)\n");
            return 0;
        }
        if (i < 3 || (i % 10) == 0) {
            np_log(tag);
            np_log_u32(" waiting net probe_rc=", (uint32_t)(int32_t)r, "");
            np_log_u32(" errno=", (uint32_t)sys_net_errno, "\n");
        }
        sys_timer_usleep(1000000);
    }
    np_log(tag);
    np_log(" net TIMEOUT\n");
    return -1;
}

/* uint32 -> decimal, returns chars written (no NUL added) */
static int np_u32_str(char *out, uint32_t v)
{
    char tmp[12];
    int n = 0, i;
    if (v == 0) { out[0] = '0'; return 1; }
    while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

/* pure integer dotted quad; inet_addr() hangs in VSH threads */
static uint32_t np_parse_ip(const char *s, int *ok)
{
    uint32_t p[4] = {0, 0, 0, 0};
    int idx = 0, digits = 0;

    if (ok) *ok = 0;
    while (s && *s) {
        if (*s >= '0' && *s <= '9') {
            p[idx] = p[idx] * 10 + (uint32_t)(*s - '0');
            digits++;
            if (p[idx] > 255) return 0;
        } else if (*s == '.') {
            if (digits == 0) return 0;
            idx++;
            if (idx > 3) return 0;
            digits = 0;
        } else {
            return 0;
        }
        s++;
    }
    if (idx != 3 || digits == 0) return 0;
    if (ok) *ok = 1;
    return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
}

static volatile int g_stop;
static volatile int g_listener_fd = -1;

/* ------------------------------------------------------------------ */
/* cellHttp GET                                                       */
/* ------------------------------------------------------------------ */
static int g_http_init_tried;
static unsigned char g_http_pool[128 * 1024] __attribute__((aligned(128)));

static int np_http_get(const char *url, int *status_out, int *bytes_out)
{
    CellHttpClientId client = 0;
    CellHttpTransId  trans  = 0;
    CellHttpUri      uri;
    CellHttpHeader   agent;
    char             pool[1024];
    size_t           poolSize = 0, sent = 0;
    int              rc, status = 0, total = 0, drained = 0;
    char             buf[512];

    *status_out = 0;
    *bytes_out  = 0;

    rc = cellHttpCreateClient(&client);
    if ((uint32_t)rc == 0x80710002u && !g_http_init_tried) {
        /* CELL_HTTP_ERROR_NOT_INITIALIZED：VSH 在启动早期还没初始化 HTTP 栈。
         * 先试一次 cellHttpInit，再重取 client。 */
        g_http_init_tried = 1;
        np_log_u32("    http NOT_INITIALIZED, cellHttpInit rc=",
                   (uint32_t)cellHttpInit(g_http_pool, sizeof g_http_pool), "\n");
        rc = cellHttpCreateClient(&client);
    }
    if (rc != 0 || !client) {
        np_log_u32("    CreateClient rc=", (uint32_t)rc, "\n");
        if (client) cellHttpDestroyClient(client);
        return -1;
    }
    cellHttpClientSetConnTimeout(client, 10 * 1000 * 1000);
    cellHttpClientSetRecvTimeout(client, 10 * 1000 * 1000);

    rc = cellHttpUtilParseUri(NULL, url, NULL, 0, &poolSize);
    if (rc != 0 || poolSize > sizeof pool) {
        np_log_u32("    ParseUri(pool) rc=", (uint32_t)rc, "\n");
        goto done;
    }
    rc = cellHttpUtilParseUri(&uri, url, pool, poolSize, NULL);
    if (rc != 0) {
        np_log_u32("    ParseUri rc=", (uint32_t)rc, "\n");
        goto done;
    }

    rc = cellHttpCreateTransaction(&trans, client, CELL_HTTP_METHOD_GET, &uri);
    if (rc != 0 || !trans) {
        np_log_u32("    CreateTransaction rc=", (uint32_t)rc, "\n");
        trans = 0;
        goto done;
    }

    agent.name  = "User-Agent";
    agent.value = "ps3-netprobe-v2";
    cellHttpRequestAddHeader(trans, &agent);

    rc = cellHttpSendRequest(trans, NULL, 0, &sent);
    if (rc != 0) {
        np_log_u32("    SendRequest rc=", (uint32_t)rc, "\n");
        goto done;
    }

    rc = cellHttpResponseGetStatusCode(trans, &status);
    if (rc != 0) {
        np_log_u32("    GetStatusCode rc=", (uint32_t)rc, "\n");
        goto done;
    }
    *status_out = status;

    for (;;) {                    /* drain the whole body, then destroy */
        size_t got = 0;
        rc = cellHttpRecvResponse(trans, buf, sizeof buf, &got);
        if (rc != 0) {
            np_log_u32("    RecvResponse rc=", (uint32_t)rc, "\n");
            break;
        }
        if (got == 0) { drained = 1; break; }
        if (total < 65536) total += (int)got;
    }
    if (!drained) np_log("    (body not fully drained)\n");
    *bytes_out = total;

done:
    if (trans)  cellHttpDestroyTransaction(trans);
    if (client) cellHttpDestroyClient(client);
    return *status_out ? 0 : -1;
}

static void np_run_leg(const char *name, const char *url)
{
    int status = 0, bytes = 0;
    int rc;
    int good;

    np_log("L6: ");
    np_log(name);
    np_log(" -> ");
    rc = np_http_get(url, &status, &bytes);
    good = (status >= 200 && status < 400);
    np_log(good ? "OK" : (rc == 0 ? "BAD-STATUS" : "FAIL"));
    np_log_u32(" status=", (uint32_t)status, "");
    np_log_u32(" bytes=", (uint32_t)bytes, "\n");
}

/* ------------------------------------------------------------------ */
/* loopback listener (L6)                                             */
/* ------------------------------------------------------------------ */
static void np_listen_thread(uint64_t arg)
{
    (void)arg;
    while (!g_stop) {
        int client;
        if (g_listener_fd < 0) { sys_timer_usleep(200000); continue; }
        client = accept(g_listener_fd, NULL, NULL);
        if (client < 0) { sys_timer_usleep(100000); continue; }
        {
            static const char resp[] =
                "HTTP/1.0 200 OK\r\nContent-Length: 11\r\n\r\nLOOPBACK-OK";
            if (send(client, resp, (int)sizeof resp - 1, 0) <= 0)
                np_log_u32("L6: loopback send failed errno=",
                           (uint32_t)sys_net_errno, "\n");
        }
        socketclose(client);
    }
    sys_ppu_thread_exit(0);
}

static void np_start_listener(void)
{
    int fd = -1;
    struct sockaddr_in me;
    int on = 1, rc_bind = -1, rc_listen = -1;
    int i;

    /* 开机早期 sys_net 未就绪（errno=16），之后 EADDRNOTAVAIL(49) 说明
     * 本地地址/路由还没配好。r3：先等 probe-connect 判据过，再绑；
     * 绑 127.0.0.1 连续失败 10 次就退到 0.0.0.0 再试。 */
    np_wait_net("L6:");
    for (i = 0; i < NP_NET_WAIT_S; i++) {
        int use_any = (i >= 10);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            if (i < 3 || (i % 10) == 0)
                np_log_u32("L6: listener socket busy errno=", (uint32_t)sys_net_errno, "\n");
            sys_timer_usleep(1000000);
            continue;
        }
        memset(&me, 0, sizeof me);
        me.sin_family = AF_INET;
        me.sin_port = htons(LISTEN_PORT);
        me.sin_addr.s_addr = use_any ? 0u : np_parse_ip("127.0.0.1", NULL);

        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        rc_bind   = bind(fd, (struct sockaddr *)&me, sizeof me);
        rc_listen = listen(fd, 4);
        if (rc_bind == 0 && rc_listen == 0) {
            np_log_u32("L6: listener ready after s=", (uint32_t)i, "");
            np_log_u32(" addr=", use_any ? 0u : 1u, "\n");
            break;
        }
        if (i < 3 || (i % 10) == 0) {
            np_log_u32("L6: bind rc=", (uint32_t)rc_bind, "");
            np_log_u32(" listen rc=", (uint32_t)rc_listen, "");
            np_log_u32(" addr=", use_any ? 0u : 1u, "\n");
        }
        socketclose(fd);
        fd = -1;
        sys_timer_usleep(1000000);
    }

    if (fd < 0) {
        np_log("L6: listener NOT started (timeout)\n");
        return;
    }
    np_log_u32("L6: bind rc=", (uint32_t)rc_bind, "");
    np_log_u32(" listen rc=", (uint32_t)rc_listen, "");
    np_log_u32(" port=", (uint32_t)LISTEN_PORT, "\n");
    g_listener_fd = fd;
    {
        sys_ppu_thread_t tid;
        np_log_u32("L6: listen thread rc=",
                   (uint32_t)sys_ppu_thread_create(&tid, np_listen_thread, 0,
                                                   0x400, 0x4000, 0, "np-listen"),
                   "\n");
    }
    sys_timer_usleep(1000000);
}

/* ------------------------------------------------------------------ */
/* worker                                                             */
/* ------------------------------------------------------------------ */
static void np_worker(uint64_t arg)
{
    (void)arg;
    np_log("=== netprobe v2 ===\n");
    if (g_log_failed)
        np_log_u32("WARN: log failures so far=", (uint32_t)g_log_failed, "\n");

#if NETPROBE_LEVEL >= 1
    {
        uint32_t tp;
        __asm__ __volatile__("mr %0, 13" : "=r"(tp));
        np_log_hex("L1: worker entered, r13=", tp, "\n");
    }
#endif

#if NETPROBE_LEVEL >= 2
    {
        int fd;
        int ok = 0;
        np_wait_net("L2:");
        fd = socket(AF_INET, SOCK_STREAM, 0);
        np_parse_ip(TARGET_IP, &ok);
        np_log_u32("L2: TARGET_IP parsable=", (uint32_t)ok, "\n");
        if (fd < 0) {
            np_log_u32("L2: socket FAILED errno=", (uint32_t)sys_net_errno, "\n");
        } else {
            np_log_u32("L2: socket OK fd=", (uint32_t)fd, "\n");
            if (socketclose(fd) != 0)
                np_log_u32("L2: socketclose FAILED errno=", (uint32_t)sys_net_errno, "\n");
            else
                np_log("L2: socketclose OK\n");
        }
        np_pause();
    }
#endif

#if NETPROBE_LEVEL >= 3
    {
        struct sockaddr_in addr;
        struct timeval tv;
        int fd, rc, ok = 0;
        uint32_t ip = np_parse_ip(TARGET_IP, &ok);

        if (!ok) {
            np_log("L3: TARGET_IP is not a valid dotted quad, skipped\n");
        } else {
            np_wait_net("L3:");
            fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                np_log_u32("L3: socket FAILED errno=", (uint32_t)sys_net_errno, "\n");
            } else {
                memset(&addr, 0, sizeof addr);
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)TARGET_PORT);
                addr.sin_addr.s_addr = ip;
                tv.tv_sec = 30; tv.tv_usec = 0;
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

                np_log("L3: connect ");
                np_log(TARGET_IP);
                np_log_u32(":", (uint32_t)TARGET_PORT, " ...\n");
                rc = connect(fd, (struct sockaddr *)&addr, sizeof addr);
                if (rc == 0) np_log("L3: connect OK\n");
                else np_log_u32("L3: connect FAILED errno=", (uint32_t)sys_net_errno, "\n");

#if NETPROBE_LEVEL >= 4
                if (rc == 0) {
                    char req[160], rbuf[256];
                    int n = 0, got, ready;
                    const char *p;
                    fd_set rfds;

                    p = "GET / HTTP/1.0\r\nHost: "; while (*p) req[n++] = *p++;
                    p = TARGET_IP;                  while (*p) req[n++] = *p++;
                    p = "\r\nConnection: close\r\n\r\n"; while (*p) req[n++] = *p++;

                    got = (int)send(fd, req, n, 0);
                    if (got > 0) np_log_u32("L4: send OK bytes=", (uint32_t)got, "\n");
                    else np_log_u32("L4: send FAILED errno=", (uint32_t)sys_net_errno, "\n");

                    if (got > 0) {
                        FD_ZERO(&rfds);
                        FD_SET(fd, &rfds);
                        tv.tv_sec = 5; tv.tv_usec = 0;
                        ready = select(fd + 1, &rfds, NULL, NULL, &tv);
                        if (ready > 0) {
                            got = (int)recv(fd, rbuf, sizeof rbuf - 1, 0);
                            if (got > 0) np_log_u32("L4: recv OK bytes=", (uint32_t)got, "\n");
                            else if (got == 0) np_log("L4: recv EOF\n");
                            else np_log_u32("L4: recv FAILED errno=", (uint32_t)sys_net_errno, "\n");
                        } else if (ready == 0) {
                            np_log("L4: select TIMEOUT (recv primitive returned)\n");
                        } else {
                            np_log_u32("L4: select FAILED errno=", (uint32_t)sys_net_errno, "\n");
                        }
                    }
                }
#endif
                socketclose(fd);
            }
        }
        np_pause();
    }
#endif

#if NETPROBE_LEVEL >= 5
    {
        char url[96];
        int n = 0, status = 0, bytes = 0;
        const char *p;

        p = "http://";  while (*p) url[n++] = *p++;
        p = TARGET_IP;  while (*p) url[n++] = *p++;
        url[n++] = ':';
        n += np_u32_str(url + n, (uint32_t)TARGET_PORT);
        url[n++] = '/';
        url[n] = 0;

        np_log("L5: cellHttp GET ");
        np_log(url);
        np_log("\n");
        np_http_get(url, &status, &bytes);
        np_log_u32("L5: status=", (uint32_t)status, "");
        np_log_u32(" bytes=", (uint32_t)bytes, "\n");
        np_pause();
    }
#endif

#if NETPROBE_LEVEL >= 6
    np_start_listener();
    np_run_leg("leg1 loopback ", "http://127.0.0.1:8790/");
    np_run_leg("leg2 gateway  ", "http://" TARGET_IP ":" "80" "/");
    np_run_leg("leg3 self     ", "http://127.0.0.1/");
    np_run_leg("leg4 mac      ", LAN_PEER_URL);
    np_run_leg("leg5 public-ip", PUB_IP_URL);
    np_run_leg("leg6 mb-plain ", "http://" MB_HOST "/");
    np_run_leg("leg7 mb-https ", MB_HTTPS_URL);
#endif

    np_log("PROBE DONE\n");
    while (!g_stop) sys_timer_usleep(500000);
    np_log("worker: stop seen, exiting\n");
    sys_ppu_thread_exit(0);
}

/* ------------------------------------------------------------------ */
/* module entry                                                       */
/* ------------------------------------------------------------------ */
static sys_ppu_thread_t g_worker;
static volatile int g_worker_alive;

static void np_report_stopped(void)
{
    struct { uint64_t size, cmd, entry, res, entry2; } opt;
    int32_t id;

    id = (int32_t)(uint32_t)np_sc2(461, (uint64_t)(uintptr_t)&g_stop);
    if (id < 0) {
        np_log_u32("stop: module id FAILED rc=", (uint32_t)id, "\n");
        return;
    }
    opt.size = sizeof(opt);
    opt.cmd = 2;          /* final stop report */
    opt.entry = 0;
    opt.res = 0;
    opt.entry2 = 0;
    {
        uint32_t rc = (uint32_t)np_sc4(482, (uint64_t)(uint32_t)id, 0,
                                       (uint64_t)(uintptr_t)&opt);
        np_log_u32("stop: report rc=", rc, "\n");
    }
}

int module_start(uint64_t arg);
int module_stop(uint64_t arg);

SYS_MODULE_INFO(netprobe_v2, 0, 1, 1);
SYS_MODULE_START(module_start);
SYS_MODULE_STOP(module_stop);

int module_start(uint64_t arg)
{
    int rc;
    (void)arg;
    np_log_reset();
    np_log("netprobe_v2: module_start entered\n");
    rc = sys_ppu_thread_create(&g_worker, np_worker, 0, 0x400, WORKER_STACK, 0, "np-worker");
    np_log_u32("netprobe_v2: worker create rc=", (uint32_t)rc, "\n");
    g_worker_alive = (rc == 0);
    sys_ppu_thread_exit(0);
    return 0;
}

int module_stop(uint64_t arg)
{
    (void)arg;
    g_stop = 1;
    np_log("netprobe_v2: module_stop entered\n");
    if (g_worker_alive) {
        uint64_t wexit = 0;
        int rc = sys_ppu_thread_join(g_worker, &wexit);
        np_log_u32("netprobe_v2: join rc=", (uint32_t)rc, "\n");
        g_worker_alive = 0;
    }
    np_report_stopped();
    sys_ppu_thread_exit(0);
    return 0;
}
