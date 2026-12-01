#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* PSL1GHT 的 syscall 头在严格 C99 下仍使用 GNU asm 拼写。 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

#include "ps3dk_compat.h"   /* PS3DK 原生 API 映射 */
#include <net/socket.h>
#include <net/net.h>
#include <netdb.h>
#include <lv2/memory.h>
#include <lv2/syscalls.h>
#include <lv2/systime.h>
#include <ppu-lv2.h>
#include <sys/process.h>
#include <sys/thread.h>      /* sysThreadCreate (prefetch worker) */
#include "hook_net.h"
#include "toc_reader.h"
#include "musicbrainz.h"
#include "formatter.h"
#include "amg_response.h"
#include "debug.h"

/* ------------------------------------------------------------------ */
/* 全局状态                                                              */
/* ------------------------------------------------------------------ */

typedef ssize_t (*recv_func_t)(int sock, void *buf, size_t len, int flags);
typedef ssize_t (*send_func_t)(int sock, const void *buf, size_t len, int flags);

/*
 * PPU 使用 ELFv1 函数描述符。普通 C 函数指针指向 OPD，而不是直接指向
 * 指令地址；sys_net 的导入桩则保存一个 32 位 OPD 地址。
 */
typedef struct {
    uint64_t entry;
    uint64_t toc;
    uint64_t environment;
} FunctionDescriptor;

typedef struct {
    uint32_t entry;
    uint32_t toc;
} FunctionDescriptor32;

/* sys_net 导入桩符号：PSL1GHT 用 *_stub 后缀，PS3DK 用裸名。
 * 这里用宏统一，构建时按工具链选择。 */
#ifdef PS3DK_BUILD
/* PS3DK libnet.a 的导入桩符号（小写，无 net 前缀） */
extern uint32_t recv_stub;
extern uint32_t send_stub;
extern uint32_t gethostbyname_stub;
#define netRecv_stub          recv_stub
#define netSend_stub          send_stub
#define netGetHostByName_stub gethostbyname_stub
#else
extern uint32_t netRecv_stub;
extern uint32_t netSend_stub;
extern uint32_t netGetHostByName_stub;
#endif

#define SYSCALL8_OPCODE_PS3MAPI        0x7777
#define PS3MAPI_OPCODE_SET_PROCESS_MEM 0x0032
#define PS3MAPI_OPCODE_GET_PROCESS_MEM 0x0031

static void *original_recv_entry = NULL;
static void *original_send_entry = NULL;
static void *original_ghbn_entry = NULL;

/*
 * Trampoline 必须位于可执行段；用汇编预留空间可以明确生成 AX 段，
 * 避免把普通可写数组错误地映射进不可执行数据页。
 */
__asm__(
    ".pushsection .text.trampoline,\"ax\",@progbits\n"
    ".balign 16\n"
    "recv_trampoline:\n"
    ".space 64\n"
    ".balign 16\n"
    "send_trampoline:\n"
    ".space 64\n"
    ".balign 16\n"
    "ghbn_trampoline:\n"
    ".space 64\n"
    ".popsection\n"
);
extern uint32_t recv_trampoline[16];
extern uint32_t send_trampoline[16];
extern uint32_t ghbn_trampoline[16];

static uint32_t recv_original_instructions[6];
static FunctionDescriptor recv_trampoline_descriptor;

static uint32_t send_original_instructions[6];
static FunctionDescriptor send_trampoline_descriptor;

static uint32_t ghbn_original_instructions[6];
static FunctionDescriptor ghbn_trampoline_descriptor;
static int      dns_hook_active = 0;   /* DNS hook 是可选增强，失败不致命 */

/* 当前disc ID（从CDDB请求中提取） */
static char     current_discid[9] = {0};
static char     current_toc[1024] = {0};
static uint8_t  discid_loaded = 0;
static int      current_cddb_socket = -1;

/* ------------------------------------------------------------------ */
/* 异步预取：MusicBrainz 查询移出 XMB 的 recv 路径                        */
/* ------------------------------------------------------------------ */

/*
 * 旧行为是在 hooked_recv 里同步调用 mb_query（DNS+TCP+TLS+HTTP，
 * 真机可达数秒），XMB 的 recv 线程被整体卡住。
 * 现在：send hook 拿到 discid 时立即起后台 worker 线程发起查询，
 * worker 完成后把"替换响应"写入 prepared 缓冲并发布；
 * recv hook 只做 memcpy 级替换，未就绪时有界等待（轮询 20ms）。
 */

#define PREFETCH_MAX_WAIT_MS 12000   /* recv 内最长等待，超时放行原始响应 */

static char          worker_discid[9]  = {0};
static char          worker_toc[1024]  = {0};
static volatile int  worker_running    = 0;   /* 单实例保护 */
static volatile int  respawn_pending   = 0;   /* worker 结束后需要补查新碟 */

/* 预取结果（worker 是唯一写者，recv hook 是唯一读者，用 sync 屏障发布） */
static char           prepared_buf[AMG_RECOMMENDED_BUF_SIZE];
static volatile int   prepared_len  = 0;    /* >0: 可注入的响应长度 */
static volatile uint64_t prepared_seq = 0;  /* 结果所属的查询序号 */
static volatile uint64_t query_seq    = 0;  /* 每次新查询递增 */
static volatile int   prepared_state = 0;   /* 0=进行中 1=成功 2=失败 */

/* ------------------------------------------------------------------ */
/* AMG BIN 请求状态机（封面链路）                                          */
/* ------------------------------------------------------------------ */

/*
 * IDA 逆向结论（x3_amgsdk，见 ida_work/解包成果说明.md）：
 *  - XMB 拿到专辑记录的图像引用（槽位 10/16/17/24）后，向
 *    dmr.allmusic.com 发 "POST http://dmr.allmusic.com/sdkrequest"，
 *    请求体 "BIN " magic + 52 字节头（+0x2F=ID +0x31=类型码）+ TLV。
 *  - dmr.allmusic.com 早已停运：DNS hook 把它重定向到一个仍在线的
 *    HTTP 服务器，连接建立后由 recv hook 流式回放伪造响应。
 *  - 图像响应 = HTTP 头 + 'A' 分节 + 30 槽记录（槽位 0 = JPEG）。
 *
 * phase: ALBUM → 回专辑响应（含图像引用）→ IMAGE → 回图像响应（可持续
 * 多次，XMB 可能逐槽取图）→ 换碟时 CDDB/BIN 请求重置回 ALBUM。
 */

#define AMG_PHASE_IDLE  0
#define AMG_PHASE_ALBUM 1
#define AMG_PHASE_IMAGE 2

/* 封面 JPEG 上限。front-250 典型 15~80KB；缓冲末位留 NUL。 */
#define COVER_MAX_SIZE (160 * 1024)

static volatile int   amg_phase        = AMG_PHASE_IDLE;

/*
 * 每个 socket 的待回放状态。
 * 旧实现用单个全局 amg_resp_pending：任意连接的 recv 都会消费它，把伪造
 * 响应投递到错误连接。这里按 fd 直接索引（sys_net 的 fd 很小），每个连接
 * 只读写自己的槽，天然隔离；pending 带时间戳，fd 被复用时陈旧标记超时失效。
 */
#define AMG_FD_MAX 512
/* BIN 请求到对应 recv 通常只有毫秒级延迟；5 秒足够，且能快速淘汰
 * fd 复用留下的陈旧标记，避免影响新连接。 */
#define AMG_PENDING_TTL_US (5ULL * 1000 * 1000)

typedef struct {
    volatile int      pending;      /* 该 fd 有 BIN 请求待回放 */
    volatile uint64_t pending_us;   /* 置位时刻（us） */
} AmgFdState;

static AmgFdState amg_fd_state[AMG_FD_MAX];

/* 流式注入缓冲：同一时刻只归一个 socket（amg_stream_fd）所有 */
static unsigned char  amg_resp_buf[AMG_IMAGE_BUF_SIZE];
static volatile int   amg_resp_len = 0;
static volatile int   amg_resp_off = 0;
static int            amg_stream_fd = -1;   /* 缓冲持有者（原子认领） */
static unsigned char  amg_img_scratch[AMG_IMAGE_SCRATCH_SIZE];

/* 封面（worker 唯一写者；下载完成后 __sync_synchronize 发布） */
static unsigned char  cover_buf[COVER_MAX_SIZE];
static volatile int   cover_len   = 0;
static volatile int   cover_state = 0;   /* 0=未开始 1=就绪 2=失败/无 */

/* 封面单槽缓存：mb_cache 已缓存元数据，这里只缓存 JPEG 本体。
 * key 为 worker_discid，value 就在 cover_buf 里。同一张盘重复插入时
 * 命中即跳过 3 跳网络下载；换碟时 discid 不同自然失效，无需显式清除。
 * 只有下载成功才同步更新缓存与 cover_buf，失败不写缓存以便下次重试。 */
static char cached_cover_discid[9] = {0};
static int  cached_cover_len      = 0;

static AmgFdState *amg_fd_slot(int sock) {
    if (sock < 0 || sock >= AMG_FD_MAX) return NULL;
    return &amg_fd_state[sock];
}

/* 该 socket 是否有待回放的 BIN 响应（超过 TTL 视为 fd 复用的陈旧标记） */
static int amg_pending(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    uint64_t now;

    if (!s || !s->pending) return 0;
    now = sysGetSystemTime();
    if (now > s->pending_us && now - s->pending_us > AMG_PENDING_TTL_US) {
        s->pending = 0;
        return 0;
    }
    return 1;
}

static void amg_pending_set(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    if (!s) return;
    s->pending_us = sysGetSystemTime();
    s->pending = 1;
}

static void amg_pending_clear(int sock) {
    AmgFdState *s = amg_fd_slot(sock);
    if (s) s->pending = 0;
}

/* 关闭/出错时回收该 fd 的状态；若是缓冲持有者，一并丢弃未发完的分片 */
static void amg_conn_release(int sock) {
    amg_pending_clear(sock);
    if (amg_stream_fd == sock) {
        amg_resp_len = 0;
        amg_resp_off = 0;
        __sync_lock_test_and_set(&amg_stream_fd, -1);
    }
}

/* ------------------------------------------------------------------ */
/* DNS 重定向                                                             */
/* ------------------------------------------------------------------ */

/*
 * sys_net 的 gethostbyname 被全局 hook：dmr.allmusic.com / dmrdev 的
 * 查询返回重定向 IP（一个仍在线的 HTTP 服务器），其余域名透传。
 * IP 由预取 worker 解析 gnudb.gnudb.org 得到（真正的 DNS 查询会命中
 * 原函数，因为域名不匹配）。
 */
#define AMG_DNS_FAKE_HOST      "dmr.allmusic.com"
#define AMG_DNS_FAKE_HOST_DEV  "dmrdev.allmusic.com"
#define AMG_DNS_REDIRECT_NAME  "gnudb.gnudb.org"

static uint32_t       dns_redirect_ip = 0;      /* network byte order */

/*
 * 注意：PS3 sys_net 的 net_hostent 全部是 32 位指针字段（u32），因此
 * 伪造结构指向的辅助数组/字符串也必须以 32 位地址被访问——插件静态
 * 数据区位于低 32 位地址空间，直接强转即可。
 */
static uint32_t       dns_addr_ptrs[2];          /* {&ip, NULL} */
static uint32_t       dns_alias_ptrs[1];        /* {NULL} */
static char           dns_name_str[] = "dmr.allmusic.com";
static struct net_hostent dns_redirect_he;

static int prefetch_spawn(void);   /* 前置声明：worker 结束时可能补查 */

static void prefetch_worker(void *arg) {
    uint64_t seq = (uint64_t)(uintptr_t)arg;
    CDInfo info;
    int response_len = -1;
    int cover_ready = 0;
    int cover_bytes = 0;

    static unsigned char amg_scratch[AMG_MIN_SCRATCH_SIZE];

    /* 解析重定向目标：任何可连的 80 端口 HTTP 服务都行，这里用 gnudb。
     * 该查询不匹配 dmr.*，会走原 netGetHostByName。 */
    if (dns_redirect_ip == 0) {
        struct net_hostent *he = netGetHostByName(AMG_DNS_REDIRECT_NAME);
        if (he && he->h_addr_list) {
            /* net_hostent 的字段是 32 位指针，按 u32 语义解引用 */
            uint32_t addr_ref = *(uint32_t *)(uintptr_t)he->h_addr_list;
            if (addr_ref) {
                memcpy(&dns_redirect_ip, (void *)(uintptr_t)addr_ref, 4);
                debug_log(DEBUG_LEVEL_INFO, "DNS redirect target resolved");
            }
        }
    }

    /* 查询时快照：记录本次插碟的 discid/TOC 与缓存命中前状态 */
    hook_net_log_status("query");

    if (mb_query(worker_discid, worker_toc, &info) == 0) {
        /* 先构建到 prepared_buf / cover_buf，但暂不发布（见下方作废检查） */
        response_len = format_amg_response(prepared_buf,
                                           sizeof(prepared_buf), &info,
                                           amg_scratch, sizeof(amg_scratch));
        if (response_len <= 0) {
            debug_log(DEBUG_LEVEL_VERBOSE, "AMG build failed, trying CDDB");
            response_len = format_cddb_response(prepared_buf,
                                                sizeof(prepared_buf), &info);
        }

        /* 封面：MBID 就绪才下载；结果在作废检查通过后才发布。
         * 同一张盘重复插入：命中封面缓存直接复用 cover_buf，省掉 3 跳网络。 */
        if (info.mbid[0]) {
            int clen = 0;
            int cover_ok = 0;
            if (cached_cover_len > 0 &&
                memcmp(cached_cover_discid, worker_discid,
                       sizeof(cached_cover_discid)) == 0) {
                /* 命中：单 worker，cover_buf 仍是本盘 JPEG */
                clen = cached_cover_len;
                cover_ok = 1;
                debug_log(DEBUG_LEVEL_INFO, "Cover cache hit for %s (%d bytes)",
                          worker_discid, clen);
                debug_notify("Cover from cache (%d KB)", clen / 1024);
            } else if (mb_fetch_cover(&info, cover_buf,
                                      COVER_MAX_SIZE - 1, &clen) == 0) {
                cover_buf[clen] = 0;        /* 解码器要求 NUL 在场 */
                memcpy(cached_cover_discid, worker_discid,
                       sizeof(cached_cover_discid));
                cached_cover_len = clen;
                cover_ok = 1;
                debug_log(DEBUG_LEVEL_INFO, "Cover cached for %s (%d bytes)",
                          worker_discid, clen);
            }
            if (cover_ok) {
                cover_bytes = clen;
                cover_ready = 1;
            }
        }
    }

    /*
     * 作废检查：查询/下封面期间若插入了新碟，prefetch_spawn 会递增
     * query_seq。旧盘的元数据和封面都不能发布给新盘，直接丢弃；
     * 那次被挡下的请求置了 respawn_pending，这里用最新的 current_discid
     * 立即补查。
     */
    if (seq != query_seq) {
        prepared_len = 0;
        cover_len = 0;
        __sync_synchronize();
        prepared_state = 2;
        cover_state = 2;
        debug_log(DEBUG_LEVEL_INFO, "Prefetch discarded (disc changed)");
        worker_running = 0;
        if (respawn_pending) {
            respawn_pending = 0;
            prefetch_spawn();
        }
        return;
    }

    if (response_len > 0) {
        debug_log(DEBUG_LEVEL_INFO, "MB query success: %s - %s (%d tracks)",
                  info.artist, info.album, info.track_count);
        debug_notify("MB: %s - %s", info.artist, info.album);
    } else {
        debug_log(DEBUG_LEVEL_ERROR, "MusicBrainz query failed for %s",
                  worker_discid);
        debug_notify("CD Info: MB query failed");
    }

    if (cover_ready) {
        cover_len = cover_bytes;
        __sync_synchronize();
        cover_state = 1;
        debug_log(DEBUG_LEVEL_INFO, "Cover fetched: %d bytes", cover_bytes);
        debug_notify("Cover OK (%d KB)", cover_bytes / 1024);
    } else {
        __sync_synchronize();
        cover_state = 2;
        debug_log(DEBUG_LEVEL_INFO, "Cover fetch failed");
    }

    prepared_len = (response_len > 0) ? response_len : 0;
    prepared_seq = seq;
    __sync_synchronize();          /* 确保缓冲写入先于状态发布可见 */
    prepared_state = (prepared_len > 0) ? 1 : 2;

    worker_running = 0;
    if (respawn_pending) {
        respawn_pending = 0;
        prefetch_spawn();
    }
}

static int prefetch_spawn(void) {
    sys_ppu_thread_t tid;

    /*
     * 原子占用单实例位。占不到说明上一次查询仍在跑——期间又插了新碟：
     * 递增 query_seq 作废旧结果，并登记一次补查（worker 结束时会执行）。
     */
    if (__sync_lock_test_and_set(&worker_running, 1)) {
        /*
         * 同一张盘的重复请求（XMB 重试 / AMG 补查）：沿用进行中的查询，
         * 不打断也不作废，recv 的序号校验仍能匹配到它的结果。
         */
        if (current_discid[0] &&
            memcmp(worker_discid, current_discid, sizeof(worker_discid)) == 0) {
            return 0;
        }

        /*
         * 期间插入了另一张碟：递增 query_seq 作废旧盘结果，并登记一次
         * 补查（worker 结束时会用最新的 current_discid 执行）。
         */
        query_seq++;
        prepared_len = 0;
        cover_len = 0;
        __sync_synchronize();
        prepared_state = 2;      /* 让正在等待的 recv 立即放行原始响应 */
        cover_state = 2;
        respawn_pending = 1;
        debug_log(DEBUG_LEVEL_INFO, "Prefetch busy, old result invalidated");

        /* worker 可能恰好在标记前结束：补一次检查，避免补查请求丢失 */
        if (!worker_running) {
            respawn_pending = 0;
            return prefetch_spawn();
        }
        return 0;
    }

    if (!discid_loaded || !current_discid[0]) {
        worker_running = 0;
        return -1;
    }

    memcpy(worker_discid, current_discid, sizeof(worker_discid));
    memcpy(worker_toc, current_toc, sizeof(worker_toc));
    prepared_state = 0;
    prepared_len = 0;
    cover_state = 0;             /* 新碟：旧封面不可再用 */
    cover_len = 0;
    respawn_pending = 0;
    query_seq++;

    /* 低优先级后台线程，64KB 栈（mb_query 内部缓冲较大） */
    if (sysThreadCreate(&tid, prefetch_worker,
                        (void *)(uintptr_t)query_seq,
                        1500, 64 * 1024, 0, "cdinfo-mb") != 0) {
        __sync_synchronize();
        prepared_state = 2;
        cover_state = 2;
        worker_running = 0;
        return -1;
    }
    debug_log(DEBUG_LEVEL_INFO, "Prefetch worker started for %s", worker_discid);
    return 0;
}

static void prefetch_wait(uint64_t seq, int max_wait_ms) {
    int waited = 0;

    while (prepared_state == 0 && waited < max_wait_ms) {
        /* syscall 141 = sys_timer_usleep，20ms 粒度轮询 */
        lv2syscall1(141, 20 * 1000);
        waited += 20;
    }
    (void)seq;
}

/* ------------------------------------------------------------------ */
/* 辅助函数                                                              */
/* ------------------------------------------------------------------ */

/*
 * 判断是否是CDDB请求
 * 格式: "cddb query DISCID NTRACKS ..."
 */
static int is_cddb_request(const void *buf, ssize_t len) {
    static const char lower_query[] = "cddb query ";
    static const char upper_query[] = "CDDB query ";
    const uint8_t *bytes = (const uint8_t *)buf;

    if (!buf || len < (ssize_t)(sizeof(lower_query) - 1)) return 0;

    for (ssize_t i = 0;
         i <= len - (ssize_t)(sizeof(lower_query) - 1);
         i++) {
        if (memcmp(bytes + i, lower_query, sizeof(lower_query) - 1) == 0 ||
            memcmp(bytes + i, upper_query, sizeof(upper_query) - 1) == 0) {
            return 1;
        }
    }

    return 0;
}

/*
 * 从CDDB请求中提取disc ID
 * 格式: "cddb query a50d4a0c 13 150 15000 ..."
 */
int parse_cddb_query(const char *request, char *discid_out,
                             size_t discid_out_size,
                             char *toc_out, size_t toc_out_size) {
    if (!request || !discid_out || discid_out_size < 9 ||
        !toc_out || toc_out_size == 0) {
        return -1;
    }

    const char *p = strstr(request, "cddb query ");
    if (!p) p = strstr(request, "CDDB query ");
    if (!p) return -1;

    p += strlen("cddb query ");
    while (*p == ' ') p++;

    size_t i = 0;
    while (*p && *p != ' ' && *p != '\r' && *p != '\n' && i < discid_out_size - 1) {
        discid_out[i++] = *p++;
    }
    discid_out[i] = '\0';
    if (i != 8) return -1;
    for (size_t j = 0; j < 8; j++) {
        char c = discid_out[j];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
            return -1;
        }
    }

    while (*p == ' ') p++;
    char *endptr;
    long track_count = strtol(p, &endptr, 10);
    if (track_count <= 0 || track_count > MAX_TRACKS) return -1;
    p = endptr;

    uint32_t offsets[MAX_TRACKS] = {0};
    for (int idx = 0; idx < track_count; idx++) {
        while (*p == ' ') p++;
        if (!*p || *p == '\r' || *p == '\n') return -1;
        char *next;
        long offset = strtol(p, &next, 10);
        if (next == p || offset < 0 || (uint64_t)offset > UINT32_MAX) {
            return -1;
        }
        if (idx > 0 && (uint32_t)offset <= offsets[idx - 1]) return -1;
        offsets[idx] = (uint32_t)offset;
        p = next;
    }

    /*
     * CDDB 的最后一个字段是从第一轨到 lead-out 的秒数，不是帧偏移。
     * fuzzy TOC 需要绝对帧，因此按 FreeDB 的 disc length 定义还原。
     */
    while (*p == ' ') p++;
    char *next;
    long total_seconds = strtol(p, &next, 10);
    if (next == p || total_seconds <= 0 ||
        (uint64_t)total_seconds > UINT32_MAX / 75U) {
        return -1;
    }
    uint64_t leadout = ((uint64_t)total_seconds +
                        offsets[0] / 75U) * 75U;
    if (leadout > UINT32_MAX ||
        leadout <= offsets[track_count - 1]) {
        return -1;
    }

    int written = snprintf(toc_out, toc_out_size, "1+%ld+%u",
                           track_count, (uint32_t)leadout);
    if (written < 0 || (size_t)written >= toc_out_size) return -1;

    for (int idx = 0; idx < track_count; idx++) {
        size_t remaining = toc_out_size - (size_t)written;
        int appended = snprintf(toc_out + written, remaining, "+%u",
                                offsets[idx]);
        if (appended < 0 || (size_t)appended >= remaining) return -1;
        written += appended;
    }

    return 0;
}

/*
 * 判断是否是CDDB响应
 */
static int is_cddb_response(const void *buf, ssize_t len) {
    static const char *markers[] = {
        "DTITLE=", "TTITLE0=", "210 ", "211 "
    };
    const uint8_t *bytes = (const uint8_t *)buf;

    if (!buf || len < 4) return 0;
    for (size_t marker = 0; marker < sizeof(markers) / sizeof(markers[0]);
         marker++) {
        size_t marker_len = strlen(markers[marker]);
        for (ssize_t i = 0; i <= len - (ssize_t)marker_len; i++) {
            if (memcmp(bytes + i, markers[marker], marker_len) == 0) return 1;
        }
    }
    return 0;
}

static int buffer_contains(const void *buf, ssize_t len, const char *needle) {
    const uint8_t *bytes = (const uint8_t *)buf;
    size_t needle_len;

    if (!buf || !needle || len <= 0) return 0;
    /*
     * 目标请求都很小（CDDB 查询 ~1KB，BIN 请求含 TOC 条件段也 <16KB），
     * 超过阈值必然不是目标——XMB 的大块数据传输（更新下载等）全部经过
     * send hook，不做全缓冲 O(n×m) 扫描，避免可观的 CPU 开销。
     */
    if (len > 16 * 1024) return 0;
    needle_len = strlen(needle);
    if (needle_len == 0 || (size_t)len < needle_len) return 0;

    for (size_t i = 0; i <= (size_t)len - needle_len; i++) {
        if (memcmp(bytes + i, needle, needle_len) == 0) return 1;
    }
    return 0;
}

/*
 * 判断是否是 XMB 的 AMG BIN 请求（x3_amgsdk sub_7310 构建的特征串）。
 * "POST http://dmr.allmusic.com/sdkrequest HTTP/1.0" —— 绝对 URI 是
 * 强特征，普通 HTTP 客户端不会这样写。
 */
static int is_amg_bin_request(const void *buf, ssize_t len) {
    return buffer_contains(buf, len, "/sdkrequest HTTP/1.0");
}

static int load_disc_query_from_drive(void) {
    CdromToc toc;

    if (toc_read(&toc) < 0) return -1;
    if (toc_format_query(&toc, current_toc, sizeof(current_toc)) < 0) {
        current_toc[0] = '\0';
        return -1;
    }

    toc_discid_str(&toc, current_discid);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Hook函数                                                              */
/* ------------------------------------------------------------------ */

/*
 * 拦截send，提取disc ID
 */
static ssize_t hooked_send(int sock, const void *buf, size_t len, int flags) {
    char request[1280];

    /* 先调用原始send */
    ssize_t ret =
        ((send_func_t)&send_trampoline_descriptor)(sock, buf, len, flags);

    /* 检查是否是CDDB请求 */
    if (ret > 0 && is_cddb_request(buf, ret)) {
        size_t request_size = (size_t)ret;

        /* 新的 CDDB 查询：该 fd 上任何旧的 AMG 回放标记都已失效
         * （PS3 会复用 fd，避免把上一张盘的响应投递给新连接） */
        amg_pending_clear(sock);

        if (request_size >= sizeof(request)) request_size = sizeof(request) - 1;
        memcpy(request, buf, request_size);
        request[request_size] = '\0';

        discid_loaded = 0;
        memset(current_discid, 0, sizeof(current_discid));
        memset(current_toc, 0, sizeof(current_toc));

        debug_log(DEBUG_LEVEL_VERBOSE, "CDDB request intercepted on socket %d", sock);
        debug_notify("CD detected! Reading TOC...");

        /*
         * 优先读取物理光驱；CFW 未开放 sys_storage 或 ATAPI 读取失败时，
         * 回退到 XMB 自己生成的 CDDB 请求参数。
         */
        if (load_disc_query_from_drive() == 0) {
            debug_log(DEBUG_LEVEL_INFO, "TOC read from drive: discid=%s toc=%s",
                      current_discid, current_toc);
            debug_notify("TOC read: %s", current_discid);
            discid_loaded = 1;
            current_cddb_socket = sock;
        } else if (parse_cddb_query(request, current_discid,
                                    sizeof(current_discid), current_toc,
                                    sizeof(current_toc)) == 0) {
            debug_log(DEBUG_LEVEL_INFO, "TOC parsed from CDDB query: discid=%s toc=%s",
                      current_discid, current_toc);
            debug_notify("TOC from query: %s", current_discid);
            discid_loaded = 1;
            current_cddb_socket = sock;
        } else {
            debug_log(DEBUG_LEVEL_ERROR, "Failed to load TOC");
            debug_notify("CD Info: TOC read FAILED!");
        }

        /* discid 就绪立即起后台查询——充分利用 send 到 recv 之间的时间窗 */
        if (discid_loaded) prefetch_spawn();
    }

    /* XMB 的 AMG BIN 请求（封面链路）：只标记本 socket，推进状态机 */
    if (ret > 0 && is_amg_bin_request(buf, ret)) {
        amg_pending_set(sock);   /* 只有该 fd 的下一次 recv 会回放 */
        if (amg_phase == AMG_PHASE_IDLE) {
            /* XMB 未走 CDDB 而直接 AMG：这里补触发预取 */
            amg_phase = AMG_PHASE_ALBUM;
            if (!discid_loaded && load_disc_query_from_drive() == 0) {
                discid_loaded = 1;
            }
            prefetch_spawn();
            debug_log(DEBUG_LEVEL_INFO, "AMG BIN request (album phase), sock=%d", sock);
        } else {
            debug_log(DEBUG_LEVEL_VERBOSE, "AMG BIN request phase=%d, sock=%d",
                      amg_phase, sock);
        }
    }

    return ret;
}

/* ------------------------------------------------------------------ */
/* DNS 重定向 hook                                                        */
/* ------------------------------------------------------------------ */

/*
 * sys_net 的 netGetHostByName 是 PS3 唯一的 DNS 入口（没有 BSD 风格的
 * gethostbyname 原生导出），XMB 与本插件共用，全局 hook 只此一处：
 * 仅对 dmr.allmusic.com / dmrdev 返回重定向 hostent，其余域名透传原始
 * 实现。dmr.allmusic.com 已停运，没有这一步 XMB 的取图请求在 DNS 层就
 * 失败，封面链路无从谈起。
 */
static struct net_hostent *hooked_gethostbyname(const char *name) {
    typedef struct net_hostent *(*ghbn_func_t)(const char *name);

    if (name && (strcmp(name, AMG_DNS_FAKE_HOST) == 0 ||
                 strcmp(name, AMG_DNS_FAKE_HOST_DEV) == 0)) {
        if (dns_redirect_ip != 0) {
            debug_log(DEBUG_LEVEL_VERBOSE, "DNS redirect %s", name);
            return &dns_redirect_he;
        }
        /* 重定向 IP 未就绪：透传（必然失败，XMB 走无封面路径，安全） */
    }
    return ((ghbn_func_t)&ghbn_trampoline_descriptor)(name);
}

/*
 * hostent 是插件侧静态构造的：IP 指向 dns_redirect_ip（worker 写入后
 * __sync 发布），结构字段本身只读，无并发问题。
 */
static void dns_redirect_hostent_init(void) {
    dns_addr_ptrs[0] = (uint32_t)(uintptr_t)&dns_redirect_ip;
    dns_addr_ptrs[1] = 0;
    dns_alias_ptrs[0] = 0;
    dns_redirect_he.h_name      = (u32)(uintptr_t)dns_name_str;
    dns_redirect_he.h_aliases   = (u32)(uintptr_t)dns_alias_ptrs;
    dns_redirect_he.h_addrtype  = AF_INET;
    dns_redirect_he.h_length    = 4;
    dns_redirect_he.h_addr_list = (u32)(uintptr_t)dns_addr_ptrs;
}

/* ------------------------------------------------------------------ */
/* AMG 响应流式回放                                                        */
/* ------------------------------------------------------------------ */

/*
 * 每次 BIN 请求（send hook 命中）只给该 socket 置 pending；下一次同一
 * socket 的 recv 开始回放，超出调用方缓冲的部分在后续 recv 里分片给出。
 * 共享缓冲同一时刻只归一个 socket（amg_stream_fd）；其他连接即使也带
 * pending，也只放行原始响应，既不消费也不覆盖别人的分片。
 * 失败一律放行原始响应，让 XMB 走正常失败路径。
 */
static ssize_t amg_stream_response(int sock, void *buf, size_t len,
                                   ssize_t orig_ret) {
    /* 继续给本 socket 的分片（只有缓冲持有者能读） */
    if (amg_stream_fd == sock && amg_resp_len > 0 && amg_resp_off < amg_resp_len) {
        int avail = amg_resp_len - amg_resp_off;
        int n = ((int)len < avail) ? (int)len : avail;
        memcpy(buf, amg_resp_buf + amg_resp_off, (size_t)n);
        amg_resp_off += n;
        if (amg_resp_off >= amg_resp_len) {
            amg_resp_len = 0;
            amg_resp_off = 0;
            __sync_lock_test_and_set(&amg_stream_fd, -1);
        }
        return (ssize_t)n;
    }

    /* 别的连接正在回放：绝不读取/覆盖它的缓冲，放行原始数据 */
    if (amg_stream_fd != -1) return orig_ret;

    /* 原子认领缓冲，避免两个连接同时构建 */
    if (__sync_val_compare_and_swap(&amg_stream_fd, -1, sock) != -1)
        return orig_ret;

    if (!amg_pending(sock)) {
        amg_conn_release(sock);
        return orig_ret;
    }
    amg_pending_clear(sock);

    if (amg_phase == AMG_PHASE_ALBUM) {
        uint64_t want_seq = query_seq;
        prefetch_wait(want_seq, PREFETCH_MAX_WAIT_MS);
        if (prepared_state != 1 || prepared_seq != want_seq ||
            prepared_len <= 0) {
            amg_phase = AMG_PHASE_IDLE;
            debug_log(DEBUG_LEVEL_ERROR, "AMG album response not ready");
            amg_conn_release(sock);
            return orig_ret;
        }
        /* x3_amgsdk 自带 HTTP 解析（sub_72A4 找 \r\n\r\n），需要包头 */
        int header_len = snprintf((char *)amg_resp_buf, AMG_HTTP_HEADER_MAX,
                                  "HTTP/1.0 200 OK\r\n"
                                  "Content-Type: application/octet-stream\r\n"
                                  "Content-Length: %d\r\n"
                                  "Connection: close\r\n\r\n",
                                  prepared_len);
        if (header_len < 0 || header_len >= AMG_HTTP_HEADER_MAX ||
            header_len + prepared_len > (int)sizeof(amg_resp_buf)) {
            amg_phase = AMG_PHASE_IDLE;
            amg_conn_release(sock);
            return orig_ret;
        }
        memcpy(amg_resp_buf + header_len, prepared_buf, (size_t)prepared_len);
        amg_resp_len = header_len + prepared_len;
        amg_resp_off = 0;
        __sync_synchronize();
        amg_phase = AMG_PHASE_IMAGE;   /* 专辑回完，等待取图请求 */
    } else if (amg_phase == AMG_PHASE_IMAGE) {
        int waited = 0;
        while (cover_state == 0 && waited < PREFETCH_MAX_WAIT_MS) {
            lv2syscall1(141, 20 * 1000);
            waited += 20;
        }
        if (cover_state != 1 || cover_len <= 0) {
            debug_log(DEBUG_LEVEL_ERROR, "Cover not ready (state=%d)",
                      cover_state);
            amg_conn_release(sock);
            return orig_ret;   /* 保持 IMAGE：XMB 可能逐槽多次请求 */
        }
        int total = format_amg_image_response(
            (char *)amg_resp_buf, sizeof(amg_resp_buf),
            cover_buf, cover_len, amg_img_scratch, sizeof(amg_img_scratch));
        if (total <= 0) {
            debug_log(DEBUG_LEVEL_ERROR, "Image response build failed");
            amg_conn_release(sock);
            return orig_ret;
        }
        amg_resp_len = total;
        amg_resp_off = 0;
    } else {
        amg_conn_release(sock);
        return orig_ret;
    }

    /* 给出第一片 */
    {
        int avail = amg_resp_len - amg_resp_off;
        int n = ((int)len < avail) ? (int)len : avail;
        memcpy(buf, amg_resp_buf + amg_resp_off, (size_t)n);
        amg_resp_off += n;
        if (amg_resp_off >= amg_resp_len) {
            amg_resp_len = 0;
            amg_resp_off = 0;
            __sync_lock_test_and_set(&amg_stream_fd, -1);
        }
        debug_log(DEBUG_LEVEL_VERBOSE, "AMG response %d bytes (first %d)",
                  amg_resp_len, n);
        return (ssize_t)n;
    }
}

/*
 * 拦截recv，替换CDDB响应
 */
static ssize_t hooked_recv(int sock, void *buf, size_t len, int flags) {
    /* 先调用原始recv */
    ssize_t ret =
        ((recv_func_t)&recv_trampoline_descriptor)(sock, buf, len, flags);

    if (ret <= 0) {
        /*
         * 只在对端关闭（ret==0）时回收该 fd 的 AMG 状态。
         * 负值通常是超时/EAGAIN（XMB 可能用非阻塞或 SO_RCVTIMEO 轮询）：
         * 此时回收会吞掉已置位的 BIN pending 和进行中的分片，导致封面
         * 响应丢失。陈旧状态由 pending 的 5 秒 TTL 兜底过期。
         */
        if (ret == 0) amg_conn_release(sock);
        return ret;
    }

    /* AMG BIN 通道（封面链路）：只响应本 socket 自己的请求/分片 */
    if (sock == amg_stream_fd || amg_pending(sock)) {
        return amg_stream_response(sock, buf, len, ret);
    }

    if (sock != current_cddb_socket) return ret;
    if (!is_cddb_response(buf, ret)) return ret;
    if (!buffer_contains(buf, ret, ".\r\n")) return ret;

    /* 检查是否已获取disc ID */
    if (!discid_loaded || !current_discid[0]) {
        return ret;  /* 没有disc ID，返回原始数据 */
    }

    /*
     * 查询已由 send hook 交给后台 worker；这里只等结果。
     * 典型情况下 send→recv 的时间窗足够 worker 完成（DNS/TLS 已并行），
     * 等待接近 0；最坏情况受 mb_http_get 的 10 秒超时保护，不会无限卡住。
     * 等待超时或 worker 失败时放行原始 CDDB 响应，不破坏 XMB 行为。
     */
    uint64_t want_seq = query_seq;
    prefetch_wait(want_seq, PREFETCH_MAX_WAIT_MS);
    if (prepared_state != 1 || prepared_seq != want_seq) {
        debug_log(DEBUG_LEVEL_ERROR, "Prefetch not ready (state=%d), passing through",
                  prepared_state);
        return ret;
    }
    int response_len = prepared_len;
    if (response_len <= 0 || response_len > (int)len) {
        debug_log(DEBUG_LEVEL_ERROR, "Prepared response too large: %d > %d",
                  response_len, (int)len);
        return ret;
    }

    /* 用预取结果替换原始响应 */
    memcpy(buf, prepared_buf, response_len);

    /* 本轮结果已消费，重置 disc 状态等待下一张盘 */
    prepared_state = 0;
    discid_loaded = 0;
    current_cddb_socket = -1;
    current_discid[0] = '\0';
    current_toc[0] = '\0';

    /*
     * 专辑响应（含封面图像引用）已交给 XMB：接下来它会向
     * dmr.allmusic.com 发 BIN 取图请求（send hook 负责置 pending）。
     */
    __sync_synchronize();
    amg_phase = AMG_PHASE_IMAGE;

    return (ssize_t)response_len;
}

/* ------------------------------------------------------------------ */
/* PowerPC指令编码                                                        */
/* ------------------------------------------------------------------ */

/*
 * 生成加载立即数到寄存器并跳转的指令序列
 * lis r12, hi
 * ori r12, r12, lo
 * mtctr r12
 * bctr
 */
static void ppc_load_and_jump(uint32_t *code, void *target) {
    uint64_t addr = (uint64_t)target;
    uint32_t hi = (addr >> 16) & 0xFFFF;
    uint32_t lo = addr & 0xFFFF;
    
    code[0] = 0x3D800000 | hi;        /* lis r12, hi */
    code[1] = 0x618C0000 | lo;        /* ori r12, r12, lo */
    code[2] = 0x7D8903A6;             /* mtctr r12 */
    code[3] = 0x4E800420;             /* bctr */
}

/*
 * 从共享 sys_net 导出跳入本插件时，r2 仍是 sys_net 的 TOC。
 * 先切换到 hooked_* 所属模块的 TOC，再跳转到其真实代码地址。
 */
static void ppc_load_toc_and_jump(uint32_t *code, void *target,
                                  uint64_t toc) {
    uint64_t addr = (uint64_t)target;

    code[0] = 0x3C400000 | ((toc >> 16) & 0xFFFF);  /* lis r2, toc@h */
    code[1] = 0x60420000 | (toc & 0xFFFF);          /* ori r2,r2,toc@l */
    code[2] = 0x3D800000 | ((addr >> 16) & 0xFFFF); /* lis r12, fn@h */
    code[3] = 0x618C0000 | (addr & 0xFFFF);         /* ori r12,r12,fn@l */
    code[4] = 0x7D8903A6;                           /* mtctr r12 */
    code[5] = 0x4E800420;                           /* bctr */
}

static void flush_instruction_cache(void *address, size_t size) {
#ifndef HOST_TEST
    uint8_t *p = (uint8_t *)address;

    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("dcbst 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("sync" : : : "memory");
    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        __asm__ __volatile__("icbi 0, %0" : : "r"(p + offset) : "memory");
    }
    __asm__ __volatile__("isync" : : : "memory");
#else
    (void)address;
    (void)size;
#endif
}

/*
 * 解析 sys_net 导入桩 -> 真实函数入口。
 *
 * PSL1GHT：netRecv_stub 符号直接指向 OPD {entry,toc,0}，直接解引用即可。
 *
 * PS3DK：recv_stub 符号指向 .sceStub.text 里的桩函数代码（NOTYPE, size=0）：
 *     lis   r12, HI       (0x3d80HHHH)
 *     lwz   r12, LO(r12)  (0x818cLLLL)   -> r12 = *(HI:LO) = OPD 地址
 *     lwz   r0,  0(r12)   -> entry
 *     lwz   r2,  4(r12)   -> toc
 *     mtctr r0; bctr
 * LV2 加载 PRX 时把 HI:LO 处填成真实 sys_net 函数的 OPD（vsh/sys_net 共享），
 * 因此必须模拟 lis/lwz 解出 OPD，再从 OPD 取 entry/toc。
 * 之前错误地把桩函数头 4 字节机器码当 OPD 读，得到 0x1d674 这种假地址。
 */
static int resolve_net_export(uint32_t stub,
                              void **entry_out, uint64_t *toc_out) {
    const FunctionDescriptor32 *descriptor;

    if (!stub || !entry_out || !toc_out) return -1;
    descriptor = (const FunctionDescriptor32 *)(uintptr_t)stub;
    if (!descriptor->entry || !descriptor->toc) return -1;

    *entry_out = (void *)(uintptr_t)descriptor->entry;
    *toc_out = descriptor->toc;

#ifdef PS3DK_BUILD
    /* 探针：打印解析出的 entry/toc 及 entry 处前 2 条指令，验证地址合法性。
     * recv_stub 实测指向 OPD {entry,toc,0}（entry=0x1d674, toc=0x705648）。 */
    {
        char m[160];
        int n = 0;
        const char *p = "resolve: entry=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(uintptr_t)*entry_out;
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " toc=0x";
        while (*p) m[n++] = *p++;
        v = *toc_out;
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " insn=";
        while (*p) m[n++] = *p++;
        const uint32_t *insn = (const uint32_t *)(uintptr_t)*entry_out;
        for (int w = 0; w < 2; ++w) {
            uint32_t iv = insn[w];
            for (int s = 28; s >= 0; s -= 4) {
                unsigned nib = (unsigned)((iv >> s) & 0xF);
                m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
            }
            m[n++] = ' ';
        }
        m[n] = 0;
        debug_trace(m);
    }
#endif
    return 0;
}

static int write_process_memory(void *address, const void *data, size_t size) {
    s32 result;
    debug_trace("wpm: enter");

    /*
     * Cobra/Mamba 等 CFW 的 PS3MAPI set-process-memory 能写 RX 页面。
     * PS3HEN 虽也提供该 opcode，但其运行时 vsh 补丁可能使 hook 目标与
     * 本插件假设不符，故 HEN 不在支持范围内（见 README）。
     * boot_plugins.txt 本身也依赖这类 payload，因此不可用时直接拒绝
     * 安装 hook，避免普通 memcpy 触发 VSH 崩溃。
     */
    lv2syscall6(8,
                SYSCALL8_OPCODE_PS3MAPI,
                PS3MAPI_OPCODE_SET_PROCESS_MEM,
                (u64)(u32)sysProcessGetPid(),
                (u64)address,
                (u64)data,
                (u64)size);
    result = (s32)p1;
    {
        char m[96];
        int n = 0;
        const char *p = "wpm: sc8 rc=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(u32)result;
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        m[n] = 0;
        debug_trace(m);
    }
    /* 不信任 SET 返回值（PS3MAPI 成功时可能非 0）；用 GET_PROC_MEM 读回验证。 */
    debug_trace("wpm: verify via GET_PROC_MEM");
    {
        uint8_t check[64];
        size_t csize = size > sizeof(check) ? sizeof(check) : size;
        memset(check, 0, sizeof(check));
        lv2syscall6(8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_PROCESS_MEM,
                    (u64)(u32)sysProcessGetPid(), (u64)address,
                    (u64)(uintptr_t)check, (u64)csize);
        debug_trace("wpm: GET returned");
        if (memcmp(check, data, csize) != 0) {
            debug_trace("wpm: readback MISMATCH");
            return -1;
        }
        debug_trace("wpm: readback OK");
    }
    debug_trace("wpm: before icache flush");
    flush_instruction_cache(address, size);
    debug_trace("wpm: done");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Hook安装/卸载                                                          */
/* ------------------------------------------------------------------ */

/*
 * 安装hook
 */
/*
 * 运行状态快照（诊断用）：一次日志里打全 hook 安装状态、DNS 重定向 IP、
 * 当前 discid、元数据/封面缓存。tag 区分启动与查询时机。DNS IP 是网络
 * 字节序（network byte order），按字节拆开打印成人可读的点分十进制。
 */
void hook_net_log_status(const char *tag) {
    const unsigned char *ipb = (const unsigned char *)&dns_redirect_ip;
    debug_log(DEBUG_LEVEL_INFO,
              "=== status[%s]: hooks recv=%s send=%s dns=%s, dns_ip=%u.%u.%u.%u, "
              "discid=%s, toc=%s, mb_cache=%d/%d, cover_cache=%s ===",
              tag ? tag : "?",
              original_recv_entry ? "OK" : "FAIL",
              original_send_entry ? "OK" : "FAIL",
              dns_hook_active ? "OK" : "FAIL",
              ipb[0], ipb[1], ipb[2], ipb[3],
              current_discid[0] ? current_discid : "(none)",
              current_toc[0] ? current_toc : "(none)",
              mb_cache_count(), CACHE_SIZE,
              cached_cover_len > 0 ? "yes" : "no");
}

int hook_net_init(void) {
    const FunctionDescriptor *hooked_recv_descriptor =
        (const FunctionDescriptor *)(void *)hooked_recv;
    const FunctionDescriptor *hooked_send_descriptor =
        (const FunctionDescriptor *)(void *)hooked_send;
    uint64_t recv_toc;
    uint64_t send_toc;
    uint32_t recv_hook_jump[6];
    uint32_t send_hook_jump[6];

    debug_trace("hook: enter");

    if (resolve_net_export(netRecv_stub, &original_recv_entry, &recv_toc) < 0 ||
        resolve_net_export(netSend_stub, &original_send_entry, &send_toc) < 0) {
        debug_trace("hook: resolve_net_export FAILED");
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /* 探针：打印解析出的入口地址与 PID，确认后再启用写内存。
     * 只观察、不写、不读原指令，避免地址错误导致 XMB 崩溃。 */
    {
        char m[128];
        int n = 0;
        const char *p = "hook: recv_entry=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(uintptr_t)original_recv_entry;
        for (int s = 60; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        p = " send_entry=0x";
        while (*p) m[n++] = *p++;
        v = (uint64_t)(uintptr_t)original_send_entry;
        for (int s = 60; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        m[n] = 0;
        debug_trace(m);
    }
    {
        char m[96];
        int n = 0;
        const char *p = "hook: pid=0x";
        while (*p) m[n++] = *p++;
        uint64_t v = (uint64_t)(u32)sysProcessGetPid();
        for (int s = 28; s >= 0; s -= 4) {
            unsigned nib = (unsigned)((v >> s) & 0xF);
            m[n++] = nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10);
        }
        m[n] = 0;
        debug_trace(m);
    }
    debug_trace("hook: addresses OK, proceed to patch");
    /* PSL1GHT 下这几个描述符是 32 位值；PS3DK gcc16 里符号地址可能是
     * 64 位（高 32 位非零），但 PPC 实际只用低 32 位构造跳转，故只检查非零。 */
    if (!hooked_recv_descriptor->entry || !hooked_recv_descriptor->toc ||
        !hooked_send_descriptor->entry || !hooked_send_descriptor->toc) {
        debug_trace("hook: hooked descriptor invalid");
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /* ===== Hook recv ===== */
    debug_trace("hook: stage recv trampoline");

    /* 保存recv原始指令 */
    memcpy(recv_original_instructions, original_recv_entry,
           sizeof(recv_original_instructions));
    
    /* 构造recv trampoline */
    uint32_t recv_trampoline_code[10];
    uint32_t send_trampoline_code[10];

    memcpy(recv_trampoline_code, recv_original_instructions,
           sizeof(recv_original_instructions));
    ppc_load_and_jump(&recv_trampoline_code[6],
                      (char *)original_recv_entry +
                      sizeof(recv_original_instructions));
    if (write_process_memory(recv_trampoline, recv_trampoline_code,
                             sizeof(recv_trampoline_code)) < 0) {
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }
    recv_trampoline_descriptor.entry = (uint64_t)recv_trampoline;
    recv_trampoline_descriptor.toc = recv_toc;
    recv_trampoline_descriptor.environment = 0;
    
    /* 修改recv开头跳转到hooked_recv —— 写 vsh text，最高危 */
    debug_trace("hook: stage recv entry patch (vsh text)");
    ppc_load_toc_and_jump(recv_hook_jump,
                          (void *)(uintptr_t)hooked_recv_descriptor->entry,
                          hooked_recv_descriptor->toc);
    if (write_process_memory(original_recv_entry, recv_hook_jump,
                             sizeof(recv_hook_jump)) < 0) {
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /* ===== Hook send ===== */
    debug_trace("hook: stage send");

    /* 保存send原始指令 */
    memcpy(send_original_instructions, original_send_entry,
           sizeof(send_original_instructions));
    
    /* 构造send trampoline */
    memcpy(send_trampoline_code, send_original_instructions,
           sizeof(send_original_instructions));
    ppc_load_and_jump(&send_trampoline_code[6],
                      (char *)original_send_entry +
                      sizeof(send_original_instructions));
    if (write_process_memory(send_trampoline, send_trampoline_code,
                             sizeof(send_trampoline_code)) < 0) {
        write_process_memory(original_recv_entry, recv_original_instructions,
                             sizeof(recv_original_instructions));
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }
    send_trampoline_descriptor.entry = (uint64_t)send_trampoline;
    send_trampoline_descriptor.toc = send_toc;
    send_trampoline_descriptor.environment = 0;
    
    /* 修改send开头跳转到hooked_send */
    ppc_load_toc_and_jump(send_hook_jump,
                          (void *)(uintptr_t)hooked_send_descriptor->entry,
                          hooked_send_descriptor->toc);
    if (write_process_memory(original_send_entry, send_hook_jump,
                             sizeof(send_hook_jump)) < 0) {
        write_process_memory(original_recv_entry, recv_original_instructions,
                             sizeof(recv_original_instructions));
        original_recv_entry = NULL;
        original_send_entry = NULL;
        return -1;
    }

    /* ===== Hook gethostbyname（DNS 重定向，封面链路必需；失败可降级） ===== */
    {
        const FunctionDescriptor *hooked_ghbn_descriptor =
            (const FunctionDescriptor *)(void *)hooked_gethostbyname;
        uint64_t ghbn_toc;
        uint32_t ghbn_hook_jump[6];
        uint32_t ghbn_trampoline_code[10];

        dns_redirect_hostent_init();

        if (resolve_net_export(netGetHostByName_stub,
                               &original_ghbn_entry, &ghbn_toc) == 0 &&
            (hooked_ghbn_descriptor->entry >> 32) == 0 &&
            (hooked_ghbn_descriptor->toc >> 32) == 0) {
            memcpy(ghbn_original_instructions, original_ghbn_entry,
                   sizeof(ghbn_original_instructions));
            memcpy(ghbn_trampoline_code, ghbn_original_instructions,
                   sizeof(ghbn_original_instructions));
            ppc_load_and_jump(&ghbn_trampoline_code[6],
                              (char *)original_ghbn_entry +
                              sizeof(ghbn_original_instructions));
            if (write_process_memory(ghbn_trampoline, ghbn_trampoline_code,
                                     sizeof(ghbn_trampoline_code)) == 0) {
                ghbn_trampoline_descriptor.entry =
                    (uint64_t)ghbn_trampoline;
                ghbn_trampoline_descriptor.toc = ghbn_toc;
                ghbn_trampoline_descriptor.environment = 0;

                ppc_load_toc_and_jump(ghbn_hook_jump,
                                      (void *)(uintptr_t)hooked_ghbn_descriptor->entry,
                                      hooked_ghbn_descriptor->toc);
                if (write_process_memory(original_ghbn_entry, ghbn_hook_jump,
                                         sizeof(ghbn_hook_jump)) == 0) {
                    dns_hook_active = 1;
                    debug_log(DEBUG_LEVEL_INFO, "DNS hook installed");
                } else {
                    original_ghbn_entry = NULL;
                }
            } else {
                original_ghbn_entry = NULL;
            }
        } else {
            original_ghbn_entry = NULL;
        }
        if (!dns_hook_active) {
            debug_log(DEBUG_LEVEL_ERROR, "DNS hook failed, cover disabled");
        }
    }

    return 0;
}

/*
 * 卸载hook
 */
void hook_net_cleanup(void) {
    if (original_recv_entry) {
        /* 恢复recv */
        write_process_memory(original_recv_entry, recv_original_instructions,
                             sizeof(recv_original_instructions));
        original_recv_entry = NULL;
    }
    
    if (original_send_entry) {
        /* 恢复send */
        write_process_memory(original_send_entry, send_original_instructions,
                             sizeof(send_original_instructions));
        original_send_entry = NULL;
    }

    if (original_ghbn_entry) {
        /* 恢复gethostbyname */
        write_process_memory(original_ghbn_entry, ghbn_original_instructions,
                             sizeof(ghbn_original_instructions));
        original_ghbn_entry = NULL;
    }
    dns_hook_active = 0;

    discid_loaded = 0;
    current_cddb_socket = -1;
    memset(current_discid, 0, sizeof(current_discid));
    memset(current_toc, 0, sizeof(current_toc));

    /* AMG 封面链路状态复位 */
    amg_phase = AMG_PHASE_IDLE;
    amg_resp_len = 0;
    amg_resp_off = 0;
    __sync_lock_test_and_set(&amg_stream_fd, -1);
    for (int i = 0; i < AMG_FD_MAX; i++) {
        amg_fd_state[i].pending = 0;
        amg_fd_state[i].pending_us = 0;
    }
    cover_state = 0;
    cover_len = 0;
    dns_redirect_ip = 0;

    /* 作废任何未消费的预取结果（worker 若在跑，其结果会因序号不匹配被丢弃） */
    query_seq++;
    prepared_state = 0;
    prepared_len = 0;
    respawn_pending = 0;
}
