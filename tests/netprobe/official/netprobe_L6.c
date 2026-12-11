/*
 * netprobe L6 鈥斺€?瀹樻柟 SDK 4.75 鐗堬紙澶氳吙 cellHttp 鎺㈤拡锛? *
 * 绾у埆閲嶆帓鍚庣殑鏈€楂樹竴绾э紙鍘?L7锛夈€傝鐩栵細
 *   S0        璇?r13 鎵撶偣 + 杞 socket() 绛夌綉鏍堝氨缁? *   S1/S2     socket() + socketclose()
 *   S3~S5     UDP socket + connect + getsockname
 *   S6~S11    TCP socket / setsockopt / bind / listen / accept 绾跨▼
 *   鑵?1~7    cellHttp 涓冩潯鑵匡紙鍥炵幆 / 缃戝叧 / 鏈満 / Mac / 鍏綉 IP / MB 鏄庢枃 / MB https锛? *
 * 2026-12-09 淇鐨勭己闄凤細
 *   - bind/listen 杩斿洖鍊肩幇鍦ㄥ垽鏂紝澶辫触涓嶅啀鎵撳嵃 "bound on ..." 鍋囨垚鍔? *   - 鑵跨殑鍒ゆ嵁鏀逛负 status != 0锛堝師鏉?404 涔熺畻 OK锛? *   - leg2/leg4 鐢?TARGET_PORT 鑰屼笉鏄啓姝?"80"
 *   - 鏃ュ織棣栨鎵撳紑鐢?TRUNC锛堟瘡杞鐩栵級锛屼笉鍐嶇疮绉? *   - np_http_get 鎵€鏈夐€€鍑鸿矾寰勯兘閿€姣?client锛涙帴鏀跺惊鐜妸 body 璇诲共鍑€
 *   - 琛?SYS_MODULE_STOP锛堝師鏉ュ彧鏈?START锛屾ā鍧楁案杩滃仠鍦?stopping锛屽嵏涓嶆帀锛? *   - socket 閿欒鏀圭敤 sys_net_errno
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
#include <errno.h>

#include <cell/http.h>

#ifndef TARGET_IP
#define TARGET_IP   "192.168.1.1"
#endif
#ifndef TARGET_PORT
#define TARGET_PORT 80
#endif

#define NP_STR2(x) #x
#define NP_STR(x)  NP_STR2(x)

#define LOG_PATH        "/dev_hdd0/tmp/netprobe.log"
#define LISTEN_PORT     8790
#define BODY_CAP        8192        /* 鍙暀澶撮儴鍒よ锛岃秴杩囧氨涓㈠純 */

unsigned int np_parse_ip(const char *s);

static volatile int g_stop;
static volatile int g_listener_fd = -1;

/* ------------------------------------------------------------------ */
/* 鏃ュ織锛氶琛屾埅鏂棫鏂囦欢锛屼箣鍚庤拷鍔?                                      */
/* ------------------------------------------------------------------ */
static void np_log_raw(const char *msg, uint64_t flags)
{
    int fd;
    uint64_t written = 0;
    if (cellFsOpen(LOG_PATH, flags, &fd, NULL, 0) == 0) {
        cellFsWrite(fd, msg, strlen(msg), &written);
        cellFsFsync(fd);
        cellFsClose(fd);
    }
}

static void np_log(const char *msg)          { np_log_raw(msg, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_APPEND); }
static void np_log_reset(const char *msg)    { np_log_raw(msg, CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC); }

static void np_log_u32(const char *prefix, unsigned int v, const char *suffix)
{
    char buf[64], tmp[16];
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

static void np_log_hex32(const char *prefix, unsigned int v, const char *suffix)
{
    static const char hex[] = "0123456789abcdef";
    char buf[64];
    int i = 0, shift, j;
    while (prefix && prefix[i] && i < 40) { buf[i] = prefix[i]; i++; }
    buf[i++] = '0'; buf[i++] = 'x';
    for (shift = 28; shift >= 0; shift -= 4) buf[i++] = hex[(v >> shift) & 0xF];
    if (suffix) { j = 0; while (suffix[j] && i < 60) { buf[i++] = suffix[j++]; } }
    buf[i] = 0;
    np_log(buf);
}

static void np_pause(void) { sys_timer_usleep(200000); }

/* ------------------------------------------------------------------ */
/* 鍥炵幆鐩戝惉绾跨▼                                                         */
/* ------------------------------------------------------------------ */
static void np_listen_thread(uint64_t arg)
{
    (void)arg;
    while (!g_stop) {
        int client;
        if (g_listener_fd < 0) { sys_timer_usleep(200000); continue; }
        client = accept(g_listener_fd, NULL, NULL);
        if (client < 0) { sys_timer_usleep(100000); continue; }
        np_log("S12: accept ok\n");
        {
            static const char head[] = "HTTP/1.0 200 OK\r\nContent-Length: 11\r\n\r\n";
            static const char body[] = "LOOPBACK-OK";
            int n = 0, rc;
            char resp[128];
            while (head[n]) { resp[n] = head[n]; n++; }
            {
                int k = 0;
                while (body[k]) { resp[n++] = body[k++]; }
            }
            rc = (int)send(client, resp, n, 0);
            np_log_u32("S12: reply send rc=", (unsigned int)rc, "\n");
        }
        socketclose(client);
    }
}

/* ------------------------------------------------------------------ */
/* cellHttp 涓€鏉¤吙                                                      */
/* ------------------------------------------------------------------ */
static int np_http_get(const char *url, unsigned int *status_out, unsigned int *bytes_out)
{
    CellHttpClientId client = 0;
    CellHttpTransId  trans  = 0;
    CellHttpUri      uri;
    char             uriPool[1024];
    size_t           poolSize = 0, sent = 0, got = 0;
    int              rc, code = 0, total = 0, ok = 0;
    char             buf[512];

    *status_out = 0;
    *bytes_out  = 0;

    rc = cellHttpCreateClient(&client);
    if (rc < 0 || !client) {
        np_log_u32("    CreateClient rc=", (unsigned int)rc, "\n");
        return -1;
    }

    cellHttpClientSetConnTimeout(client, 10 * 1000 * 1000);
    cellHttpClientSetRecvTimeout(client, 10 * 1000 * 1000);

    rc = cellHttpUtilParseUri(NULL, url, NULL, 0, &poolSize);
    if (rc < 0 || poolSize == 0 || poolSize > sizeof uriPool) {
        np_log_u32("    ParseUri(pool) rc=", (unsigned int)rc, "\n");
        goto done;
    }
    rc = cellHttpUtilParseUri(&uri, url, uriPool, poolSize, NULL);
    if (rc < 0) {
        np_log_u32("    ParseUri rc=", (unsigned int)rc, "\n");
        goto done;
    }

    rc = cellHttpCreateTransaction(&trans, client, CELL_HTTP_METHOD_GET, &uri);
    if (rc < 0) {
        trans = 0;
        np_log_u32("    CreateTransaction rc=", (unsigned int)rc, "\n");
        goto done;
    }

    {
        CellHttpHeader agent = { "User-Agent", "ps3-netprobe/1.0" };
        cellHttpRequestAddHeader(trans, &agent);
    }

    rc = cellHttpSendRequest(trans, NULL, 0, &sent);
    if (rc < 0) {
        np_log_u32("    SendRequest rc=", (unsigned int)rc, "\n");
        goto done;
    }

    rc = cellHttpResponseGetStatusCode(trans, &code);
    if (rc < 0) {
        np_log_u32("    GetStatusCode rc=", (unsigned int)rc, "\n");
        goto done;
    }
    *status_out = (unsigned int)code;

    /* 鎶?body 璇诲共鍑€锛氳秴杩?BODY_CAP 鐨勯儴鍒嗕涪寮冿紝閬垮厤娈嬬暀鏁版嵁姹℃煋杩炴帴姹?*/
    for (;;) {
        got = 0;
        rc = cellHttpRecvResponse(trans, buf, sizeof buf, &got);
        if (rc < 0) {
            np_log_u32("    RecvResponse rc=", (unsigned int)rc, "\n");
            break;
        }
        if (got == 0) break;                 /* body 缁撴潫 */
        if (total < BODY_CAP) total += (int)got;
    }
    *bytes_out = (unsigned int)total;
    ok = 1;

done:
    if (trans)  cellHttpDestroyTransaction(trans);
    if (client) cellHttpDestroyClient(client);
    return ok ? 0 : -1;
}

static void np_run_leg(const char *name, const char *url)
{
    unsigned int status = 0, bytes = 0;
    int rc = np_http_get(url, &status, &bytes);

    np_log("鑵?");
    np_log(name);
    np_log(rc == 0 ? " 杩斿洖浜? : " 浼犺緭澶辫触");
    np_log_u32("  status=", status, "");
    np_log_u32("  bytes=", bytes, "");
    np_log(status != 0 ? "  [鏈夌姸鎬佽]\n" : "  [鏃犵姸鎬佽]\n");
}

/* ------------------------------------------------------------------ */
/* 鎺㈤拡涓讳綋                                                            */
/* ------------------------------------------------------------------ */
static void np_worker(uint64_t arg)
{
    (void)arg;

    np_log_reset("=== netprobe L6 (official SDK 4.75, 澶氳吙 cellHttp) ===\n");

    /* S0锛歳13 鎵撶偣 + 绛夌綉鏍堝氨缁?*/
    {
        unsigned long tp;
        int tries, fd = -1;
        __asm__ __volatile__("mr %0, 13" : "=r"(tp));
        np_log_hex32("S0: r13(low32)=", (unsigned int)tp, "\n");
        for (tries = 0; tries < 40 && !g_stop; tries++) {
            fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd >= 0) { socketclose(fd); break; }
            sys_timer_usleep(1000000);
        }
        if (fd < 0) {
            np_log("S0: 缃戞爤 40 绉掑唴鏈氨缁紝缁堟\n");
            return;
        }
        np_log_u32("S0: 缃戞爤灏辩华 tries=", (unsigned int)tries, "\n");
    }
    if (g_stop) return;

    /* S1/S2锛歴ocket + socketclose */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        np_log_u32("S1: fd=", (unsigned int)fd, "\n");
        if (fd >= 0) {
            np_log_u32("S2: socketclose ret=", (unsigned int)socketclose(fd), "\n");
        }
    }
    np_pause();

    /* S3~S5锛歎DP connect + getsockname */
    {
        int udp = socket(AF_INET, SOCK_DGRAM, 0);
        np_log_u32("S3: udp fd=", (unsigned int)udp, "\n");
        if (udp >= 0) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port   = htons(9);
            to.sin_addr.s_addr = np_parse_ip("127.0.0.1");
            np_log_u32("S4: udp connect ret=",
                       (unsigned int)connect(udp, (struct sockaddr *)&to, sizeof to), "\n");
            {
                struct sockaddr_in me;
                socklen_t len = sizeof me;
                int rc = getsockname(udp, (struct sockaddr *)&me, &len);
                np_log_u32("S5: getsockname ret=", (unsigned int)rc, "\n");
                if (rc == 0) np_log_hex32("S5: local ip=", (unsigned int)me.sin_addr.s_addr, "\n");
            }
            socketclose(udp);
        }
    }
    np_pause();

    /* S6~S11锛氬洖鐜洃鍚櫒锛坆ind/listen 鐨勮繑鍥炲€煎繀椤诲垽鏂級 */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        int bindRc = -1, listenRc = -1;
        np_log_u32("S6: listener socket fd=", (unsigned int)fd, "\n");
        if (fd >= 0) {
            struct sockaddr_in me;
            int on = 1;
            memset(&me, 0, sizeof me);
            me.sin_family = AF_INET;
            me.sin_port   = htons(LISTEN_PORT);
            me.sin_addr.s_addr = np_parse_ip("127.0.0.1");

            np_log_u32("S7: setsockopt ret=",
                       (unsigned int)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on), "\n");
            bindRc = bind(fd, (struct sockaddr *)&me, sizeof me);
            np_log_u32("S8: bind ret=", (unsigned int)bindRc, "");
            if (bindRc < 0) np_log_u32(" net_errno=", (unsigned int)sys_net_errno, "");
            np_log("\n");
            if (bindRc == 0) {
                listenRc = listen(fd, 4);
                np_log_u32("S9: listen ret=", (unsigned int)listenRc, "");
                if (listenRc < 0) np_log_u32(" net_errno=", (unsigned int)sys_net_errno, "");
                np_log("\n");
            }
            if (bindRc == 0 && listenRc == 0) {
                g_listener_fd = fd;
                np_log_u32("S10: 宸茬洃鍚?127.0.0.1:", LISTEN_PORT, "\n");
            } else {
                np_log("S10: 鐩戝惉鍣ㄥ缓绔嬪け璐ワ紙鍚庣画鑵?1 蹇呯劧澶辫触锛塡n");
                socketclose(fd);
                fd = -1;
            }
        }
    }

    /* S11锛氱洃鍚嚎绋?*/
    if (g_listener_fd >= 0) {
        sys_ppu_thread_t tid;
        int rc = sys_ppu_thread_create(&tid, np_listen_thread, 0, 0x400, 0x4000, 0, "np-listen");
        np_log_u32("S11: listen thread create rc=", (unsigned int)rc, "\n");
        sys_timer_usleep(1000000);
    }

    /* 涓冩潯鑵?*/
    np_run_leg("1 loopback",  "http://127.0.0.1:" NP_STR(LISTEN_PORT) "/");
    np_run_leg("2 gateway",   "http://" TARGET_IP ":" NP_STR(TARGET_PORT) "/");
    np_run_leg("3 self80",    "http://127.0.0.1/");
    np_run_leg("4 mac",       "http://192.168.1.7:8080/");
    np_run_leg("5 public-ip", "http://114.114.114.114/");
    np_run_leg("6 mb-plain",  "http://musicbrainz.org/");
    np_run_leg("7 mb-https",  "https://musicbrainz.org/ws/2/discid/XnSg7QZdBq2WNqE3nQkE1j.bYSM-?fmt=json");

    np_log("PROBE DONE\n");

    while (!g_stop) sys_timer_usleep(200000);
    np_log("worker: stop seen, exit\n");
}

/* 鐐瑰垎鍗佽繘鍒?鈫?缃戠粶搴忥紙VSH 閲?inet_addr 鑷韩浼氭寕锛?*/
unsigned int np_parse_ip(const char *s)
{
    unsigned int parts[4] = {0, 0, 0, 0};
    int idx = 0;
    while (*s && idx < 4) {
        if (*s >= '0' && *s <= '9') parts[idx] = parts[idx] * 10 + (unsigned int)(*s - '0');
        else if (*s == '.') idx++;
        s++;
    }
    return parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
}

/* ------------------------------------------------------------------ */
/* 妯″潡鍏ュ彛 / 鍑哄彛                                                     */
/* ------------------------------------------------------------------ */
static sys_ppu_thread_t g_worker;

int module_start(uint64_t arg)
{
    int rc;
    (void)arg;
    g_stop = 0;
    np_log_reset("netprobe L6: module_start entered\n");
    rc = sys_ppu_thread_create(&g_worker, np_worker, 0, 0x400, 0x4000,
                               SYS_PPU_THREAD_CREATE_JOINABLE, "np-worker");
    np_log_u32("netprobe L6: worker create rc=", (unsigned int)rc, "\n");
    sys_ppu_thread_exit(0);
    return 0;
}

int module_stop(uint64_t arg)
{
    (void)arg;
    g_stop = 1;
    np_log("netprobe L6: module_stop entered\n");
    {
        u64 wexit = 0;
        int rc = sys_ppu_thread_join(g_worker, &wexit);
        np_log_u32("netprobe L6: join rc=", (unsigned int)rc, "\n");
    }
    return 0;
}

SYS_MODULE_INFO( netprobe_l6, 0, 1, 1 );
SYS_MODULE_START( module_start );
SYS_MODULE_STOP( module_stop );

