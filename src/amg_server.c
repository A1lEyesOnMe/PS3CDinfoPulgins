#include <stdint.h>
#include <string.h>
#include <stdio.h>

/* PSL1GHT 的 syscall 宏在严格 C99 下仍使用 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include "ps3dk_compat.h"
#include <net/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ppu-lv2.h>
#include <sys/thread.h>

#include "amg_server.h"
#include "amg_patch.h"
#include "toc_reader.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "formatter.h"
#include "debug.h"

/* ------------------------------------------------------------------ */
/* 常量与缓冲                                                            */
/* ------------------------------------------------------------------ */

#define AMG_LISTEN_PORT       8790   /* 与 amg_patch_port 写入的端口一致 */
#define AMG_XMB_SETTLE_US     (15ULL * 1000 * 1000)  /* 开机后先等 XMB 稳定 */
#define AMG_PATCH_TRIES       2      /* 自检通过后仍失败时的重试次数（避免反复调 syscall） */
#define AMG_RETRY_US          (2ULL * 1000 * 1000)
#define AMG_LISTEN_RETRIES    30
#define AMG_REQUEST_MAX       2048

/* 打补丁的显式开关：不存在时只做写原语自检 + 起监听，绝不碰 vsh */
#define AMG_PATCH_FLAG        "/dev_hdd0/tmp/cdinfo_patch"
/* 测试用开关：存在时监听 0.0.0.0（局域网），否则只监听回环 */
#define AMG_LAN_FLAG          "/dev_hdd0/tmp/cdinfo_lan"
/* 二分开关：跳过写原语自检 / 跳过监听 */
#define AMG_NOSELFTEST_FLAG   "/dev_hdd0/tmp/cdinfo_noselftest"
#define AMG_NOLISTEN_FLAG     "/dev_hdd0/tmp/cdinfo_nolisten"

/* 休眠用裸 syscall 141（与 musicbrainz.c 的 mb_sleep_us 一致），
 * 避免依赖 <sys/timer.h> 在 VSH 裸线程下的实现。 */
#define AMG_SLEEP_SYSCALL     141

/* 构建缓冲全部静态：监听线程栈只有 64KB，AMG 构建的 arena 峰值可达 256KB */
static unsigned char amg_scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char amg_body[AMG_RECOMMENDED_BUF_SIZE];
static AmgTrack      amg_tracks[AMG_MAX_TRACKS];

/* ------------------------------------------------------------------ */
/* 工具函数                                                              */
/* ------------------------------------------------------------------ */

static void amg_sleep_us(uint64_t us) {
    lv2syscall1(AMG_SLEEP_SYSCALL, us);
}

static int amg_contains(const char *buf, int len, const char *needle) {
    int n = (int)strlen(needle);
    int i;

    if (n <= 0 || len < n) return 0;
    for (i = 0; i + n <= len; i++) {
        if (memcmp(buf + i, needle, (size_t)n) == 0) return 1;
    }
    return 0;
}

/* 客户端 socket 设为非阻塞，发送同样要轮询（EAGAIN 时小睡重试）。 */
static void amg_send_all(int fd, const void *data, int len) {
    const char *p = (const char *)data;
    int off = 0;
    int spins = 0;

    while (off < len && spins < 200) {
        ssize_t sent = send(fd, p + off, (size_t)(len - off), 0);

        if (sent > 0) {
            off += (int)sent;
            spins = 0;
            continue;
        }
        if (sent == 0) break;
        amg_sleep_us(10 * 1000);
        spins++;
    }
}

/* ------------------------------------------------------------------ */
/* 响应构建                                                              */
/* ------------------------------------------------------------------ */

/*
 * 现场构建 AMG 响应体：读盘 TOC -> discid/fuzzy 查询串 -> MusicBrainz
 * -> 本项目逆向出的槽位映射。首测固定 coverRefId=0，不触发 XMB 的
 * BIN 取图链路（参考项目确认 10/16/17/24 写入非图像容器会锁机）。
 * 成功返回响应体长度（写入 amg_body），失败返回 -1。
 */
static int amg_build_live_response(void) {
    CdromToc toc;
    CDInfo   info;
    AmgAlbum album;
    char     discid[9];
    char     query[1024];
    int      body_len;

    if (toc_read(&toc) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: toc_read failed");
        return -1;
    }

    toc_discid_str(&toc, discid);
    if (toc_format_query(&toc, query, sizeof query) < 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: toc_format_query failed");
        return -1;
    }

    if (mb_query(discid, query, &info) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: MB query failed for %s", discid);
        return -1;
    }

    cdinfo_to_amg_album(&info, &album, amg_tracks);
    album.coverRefId = 0;

    body_len = buildAmgResponse(&album, amg_scratch, (int)sizeof amg_scratch,
                                amg_body, (int)sizeof amg_body);
    if (body_len <= 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: AMG build failed (%s)",
                  discid);
        return -1;
    }

    debug_log(DEBUG_LEVEL_INFO, "amg_server: %s -> %s - %s (%d tracks, %d bytes)",
              discid, info.artist, info.album, info.track_count, body_len);
    return body_len;
}

static void amg_handle_client(int client) {
    static const char empty_ok[] =
        "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
    char request[AMG_REQUEST_MAX];
    int  request_len = 0;
    int  body_len;
    int  header_len;
    char header[AMG_HTTP_HEADER_MAX];
    int  nbio = 1;
    int  idle;

    /*
     * 不依赖 SO_RCVTIMEO：实测在这台机器的 vsh 里 500ms 超时会被解析成 0
     * （永久阻塞），accept 得到的连接永远读不完。改用项目里已验证的
     * SO_NBIO 轮询：每 10ms 试读一次，最多 1 秒，够收完一个回环请求。
     */
    if (setsockopt(client, SOL_SOCKET, SO_NBIO, &nbio, sizeof nbio) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: SO_NBIO failed");
    }

    for (idle = 0; idle < 100 && request_len < AMG_REQUEST_MAX; idle++) {
        ssize_t got = recv(client, request + request_len,
                           (size_t)(AMG_REQUEST_MAX - request_len), 0);

        if (got > 0) {
            request_len += (int)got;
            idle = 0;   /* 有数据就重新计时 */
            /* 请求行里已经能判定是 CD 查询时立刻停止读取 */
            if (amg_contains(request, request_len, "sdkrequest")) break;
            continue;
        }
        if (got == 0) break;    /* 对端关闭 */
        amg_sleep_us(10 * 1000);
    }

    /* 只有 CD 查询拿到我们构造的专辑；其余 XMB 后台请求一律空 200，
     * 这样应答专辑永远不会污染其他请求。 */
    debug_log(DEBUG_LEVEL_INFO, "amg_server: connection, %d bytes", request_len);

    if (amg_contains(request, request_len, "sdkrequest")) {
        body_len = amg_build_live_response();
        if (body_len > 0) {
            header_len = snprintf(header, sizeof header,
                                  "HTTP/1.1 200 OK\r\n"
                                  "Content-Type: application/octet-stream\r\n"
                                  "Content-Length: %d\r\n"
                                  "Connection: close\r\n\r\n",
                                  body_len);
            if (header_len > 0 && header_len < (int)sizeof header) {
                amg_send_all(client, header, header_len);
                amg_send_all(client, amg_body, body_len);
            } else {
                body_len = 0;
            }
        }
        if (body_len <= 0) {
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_server: sdkrequest (%d bytes) -> empty 200",
                      request_len);
            amg_send_all(client, empty_ok, (int)sizeof empty_ok - 1);
        }
    } else {
        debug_log(DEBUG_LEVEL_VERBOSE,
                  "amg_server: other request (%d bytes) -> empty 200",
                  request_len);
        amg_send_all(client, empty_ok, (int)sizeof empty_ok - 1);
    }

    shutdown(client, SHUT_RDWR);
    close(client);
}

/* ------------------------------------------------------------------ */
/* 监听                                                                */
/* ------------------------------------------------------------------ */

/* 开关文件是否存在（0 字节即可）；不存在返回 0。 */
static int amg_flag_exists(const char *path) {
    s32 fd = -1;

    if (sysFsOpen(path, SYS_O_RDONLY, &fd, 0, 0) != 0) return 0;
    sysFsClose(fd);
    return 1;
}

/*
 * 只绑回环：固件经 127.0.0.1 过来，没有理由接受局域网连接。
 * any=1 时绑 0.0.0.0，仅用于从 PC 直接验证应答链路（/dev_hdd0/tmp/cdinfo_lan）。
 */
static int amg_open_listener(uint16_t port, int any) {
    int fd;
    int reuse = 1;
    struct sockaddr_in address;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);

    memset(&address, 0, sizeof address);
    address.sin_family      = AF_INET;
    address.sin_port        = htons(port);
    address.sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK);

    if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void amg_serve_thread(void *arg) {
    int listen_fd = -1;
    int port_rc = AMG_MODULE_NOT_LOADED;
    int host_rc = AMG_MODULE_NOT_LOADED;
    int can_write;

    (void)arg;

    /*
     * 1) 等 XMB 启动稳定后再动任何内存。
     *    真机教训：开机早期调用写入 syscall（尤其是无 PS3MAPI 时的
     *    syscall8）会让整机卡死，所以先把时间窗拉开。
     */
    amg_sleep_us(AMG_XMB_SETTLE_US);

    /* 2) 写原语自检：只在插件自己的 .text canary 上验证，失败就绝不碰 vsh。
     *    cdinfo_noselftest 用于二分：完全跳过任何 syscall 写。 */
    if (!amg_flag_exists(AMG_NOSELFTEST_FLAG)) {
        can_write = amg_mem_selftest();
        if (!can_write) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: write primitive unavailable, vsh untouched");
        }
    } else {
        can_write = 0;
        debug_log(DEBUG_LEVEL_INFO, "amg_server: self-test skipped (%s)",
                  AMG_NOSELFTEST_FLAG);
    }

    /*
     * 3) 先绑定监听，再打补丁。
     *    顺序不能反：补丁一落地，固件随时可能发起查询；若此刻端口还没
     *    bind，它会拿到 connection refused——这份 2010 年代的 HTTP 客户端
     *    对"连接被拒"没有可靠处理（实测整机卡死，且日志里没有任何请求）。
     */
    if (amg_flag_exists(AMG_NOLISTEN_FLAG)) {
        debug_log(DEBUG_LEVEL_INFO, "amg_server: listener skipped (%s)",
                  AMG_NOLISTEN_FLAG);
    } else {
        int any = amg_flag_exists(AMG_LAN_FLAG);

        for (int retry = 0; retry < AMG_LISTEN_RETRIES; retry++) {
            listen_fd = amg_open_listener(AMG_LISTEN_PORT, any);
            if (listen_fd >= 0) break;
            debug_log(DEBUG_LEVEL_ERROR, "amg_server: listen failed, retrying");
            amg_sleep_us(AMG_RETRY_US);
        }
        if (listen_fd < 0) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: port %d unavailable, giving up",
                      AMG_LISTEN_PORT);
            return;
        }
        debug_log(DEBUG_LEVEL_INFO, "amg_server: listening on %s:%d",
                  any ? "0.0.0.0" : "127.0.0.1", AMG_LISTEN_PORT);
    }

    /* 4) 自检通过、监听在跑、且显式开启补丁：先端口，再主机名 */
    if (!can_write) {
        /* 什么都不做：没有可靠写原语时，绝不能动 vsh */
    } else if (listen_fd < 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_server: patch skipped, no listener to answer");
    } else if (!amg_flag_exists(AMG_PATCH_FLAG)) {
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: patch disabled (create %s to enable)",
                  AMG_PATCH_FLAG);
    } else {
        for (int retry = 0; retry < AMG_PATCH_TRIES; retry++) {
            port_rc = amg_patch_port(AMG_LISTEN_PORT);
            if (port_rc == AMG_WRITE_FAILED || port_rc == AMG_MODULE_NOT_LOADED) {
                amg_sleep_us(AMG_RETRY_US);
                continue;
            }
            break;
        }
        if (port_rc >= 0) {
            host_rc = amg_patch_host();
        }
        debug_log(DEBUG_LEVEL_INFO, "amg_server: port patch rc=%d, host rc=%d",
                  port_rc, host_rc);
        if (port_rc < 0 || host_rc < 0) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: patch incomplete, lookup may stay on port 80");
        }
    }

    if (listen_fd < 0) {
        /* 不监听时线程无事可做，直接退出（模块仍由 worker 常驻） */
        return;
    }

    /* 5) 常驻 accept：同一时刻只处理一个连接（固件一次只发一个查询） */
    for (;;) {
        struct sockaddr_in remote;
        socklen_t remote_len = sizeof remote;
        int client = accept(listen_fd, (struct sockaddr *)&remote, &remote_len);

        if (client < 0) {
            amg_sleep_us(100 * 1000);
            continue;
        }
        amg_handle_client(client);
    }
}

int amg_server_start(void) {
    sys_ppu_thread_t tid;

    if (sysThreadCreate(&tid, amg_serve_thread, NULL,
                        1500, 64 * 1024, 0, "cdinfo-amg") != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: thread create failed");
        return -1;
    }
    sysThreadDetach(tid);
    return 0;
}
