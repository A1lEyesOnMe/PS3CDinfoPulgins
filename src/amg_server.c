#ifndef HOST_TEST
#include "official_compat.h"
#endif
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#ifndef AMG_LOOKUP_MODE
#define AMG_LOOKUP_MODE 0
#endif

/* lv2syscall 宏在严格 C99 下仍使用 GNU asm 拼写 */
#if defined(__STRICT_ANSI__)
#define asm __asm__
#endif

     /* SYS_O_* */
      /* sysLv2Fs* */

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <sys/timer.h>       /* sys_timer_usleep */
#include <sys/ppu_thread.h>  /* sys_ppu_thread_create / _detach */
#include <sys/select.h>      /* select 带超时（真机实证：SO_NBIO 是空操作） */
/* cellHttp probe and self-built TLS probe are diagnostics for the live path
 * (mode 0) only. Modes 1/2/3 must not pull cellHttp into the artifact, so a
 * pure-local build can be proven to contain no outbound code at all. */
#include <cell/http.h>       /* r19 开机 cellHttp 净探针（见 accept loop 前） */

#include "amg_server.h"
#include "amg_patch.h"
#include "toc_reader.h"
#include "musicbrainz.h"
#include "amg_response.h"
#include "debug.h"
#include "vsh_ready.h"

extern void raw_trace(const char *msg);
extern void raw_trace_u32(const char *prefix, unsigned int v);

/* ------------------------------------------------------------------ */
/* 常量与缓冲                                                            */
/* ------------------------------------------------------------------ */

#define AMG_LISTEN_PORT       8790   /* 与 amg_patch_port 写入的端口一致 */
#define AMG_XMB_SETTLE_US     (15ULL * 1000 * 1000)  /* 开机后先等 XMB 稳定 */
#define AMG_PATCH_TRIES       30     /* r35：对齐上游 simple-cd-info 的 30 次 × 2s = 60s 窗口。
                                      * r34 实测开机时只有 26 个模块、x3_amgsdk 不在其中，
                                      * 而原来只重试 2 次（4 秒），大概率只是等得太短。 */
#define AMG_PATCH_LATE_TRIES  120    /* 进 accept 循环后仍可按 5s 节奏继续等（最多约 10 分钟） */
#define AMG_RETRY_US          (2ULL * 1000 * 1000)
#define AMG_LISTEN_RETRIES    30
#define AMG_REQUEST_MAX       4096   /* 2KB 曾把落在 2KB 之后的 BIN magic 截掉 */

/* 补丁 = 持久化 opt-in。真机教训：/dev_hdd0/tmp 重启即清空，上一代把关闭
 * 开关放在 tmp/cdinfo_nopatch，一次重启后补丁裸跑，Cobra 在开机阶段挂死。
 * 现在必须显式创建 /dev_hdd0/cdinfo_patch.txt 才打补丁，默认永远安全启动。 */
#define AMG_PATCH_FLAG        "/dev_hdd0/cdinfo_patch.txt"
/* 测试用开关：存在时监听 0.0.0.0（局域网），否则只监听回环。
 * 也放持久路径，重启后仍可从 PC 直探 8790。 */
#define AMG_LAN_FLAG          "/dev_hdd0/cdinfo_lan.txt"
/* 二分开关：跳过写原语自检 / 跳过监听 */
#define AMG_NOSELFTEST_FLAG   "/dev_hdd0/tmp/cdinfo_noselftest"
#define AMG_NOLISTEN_FLAG     "/dev_hdd0/tmp/cdinfo_nolisten"
/* 总开关（与 main.c 一致）：线程由 loader 创建、无法在创建前判断，
 * 改为线程入口自查，缺失即退出，保持 M1 惰性语义。 */
#define CDINFO_ENABLE_FLAG    "/dev_hdd0/cdinfo_enable.txt"
/* r19 开机 cellHttp 净探针开关（诊断用，见 accept loop 前的探针段） */
/* 一次性护栏标记（持久路径，重启不清）：写出后下次开机不再跑 TLS 探测。
 * 用途见 accept loop 前的探测段注释——探测若挂死，靠"再重启一次"即可恢复。 */
/* r31：补丁一次性护栏。存在 cdinfo_patch_once.txt 时才生效——
 * 先写 done 标记再打补丁，补丁若挂死整机，重启后自动跳过，机器可恢复。
 * 正式版不带 once 开关，行为不变（每次开机都打补丁）。 */
#define AMG_PATCH_ONCE_FLAG   "/dev_hdd0/cdinfo_patch_once.txt"
#define AMG_PATCH_DONE_MARK   "/dev_hdd0/cdinfo_patch_done.txt"
/* r42：手动强制重打补丁。存在时忽略一次性护栏（调试用；正式版不放这个文件）。 */
#define AMG_PATCH_FORCE_FLAG  "/dev_hdd0/cdinfo_patch_force.txt"
/* r43：运行期手动重打。存在时空闲检查会立刻重打一遍并落日志。 */
#define AMG_PATCH_NOW_FLAG    "/dev_hdd0/cdinfo_patch_now.txt"
/* r46：只读扫描开关。存在则在补丁完成后列出段 0 里所有端口常量。 */
/* r50：只读取证开关。存在时扫一遍 vsh 的设置库，把
 * /setting/music/cddaEula 与 cddaServer 的值打出来。
 * 逆向：sub_18F8 读 cddaEula，**只有值 == 1 才放行** CDDB 查询。 */
/*
 * r54：图像应答开关。**默认关闭**。
 *
 * r41 实机教训：BIN 取图应答会让 XMB 硬件卡死（80/21 全断，需物理断电）。
 * 而 r41 报告里两次 "BIN image request" 都是 **486 字节**，跟文字请求一样大——
 * 很可能是文字请求里碰巧含了 "BIN " 字符串，被我们误判成取图，
 * 于是拿图像字节回了一个期待 AMG 文本记录的请求 → XMB 解析出错 → 卡死。
 *
 * 所以默认**只记录不应答图像**（回空 200，与一直以来的行为一致，
 * 不会卡死）。确认请求确实是取图、且已定位卡死原因后，才放
 * cdinfo_cover_bin.txt 手动开启。
 */
#if AMG_ENABLE_COVER
#define AMG_COVER_BIN_FLAG    "/dev_hdd0/cdinfo_cover_bin.txt"
#endif /* AMG_ENABLE_COVER */
/*
 * r56：封面引用槽开关。**默认关闭**。
 *
 * r55 实测：修好误分类后文字信息完全正常（全部 TEXT、MB 命中、缓存 2554B），
 * 但用户第二次按 △ 仍然卡死。
 * 与 r36（不卡）的唯一代码差异：AMG_ENABLE_COVER 开着时 coverRefId>0，
 * 会把图像引用槽 10/16/17/24 填上，体积 2438 -> 2554（+116B）。
 * XMB 看到图像引用后会去取图，而我们的图像应答还被安全开关挡着 -> 可能就卡在这里。
 *
 * 所以默认**不发图像引用**（行为回到 r36，文字正常且不卡）；
 * 放 cdinfo_cover_ref.txt 才把引用槽打开（有卡死风险，需备物理断电）。
 */
#if AMG_ENABLE_COVER
#define AMG_COVER_REF_FLAG    "/dev_hdd0/cdinfo_cover_ref.txt"
#endif /* AMG_ENABLE_COVER */
#define AMG_REG_FILE          "/dev_flash2/etc/xRegistry.sys"
/* r46：已移除 alt80 副监听。r45 实测它把 webMAN 的 HTTP 挤按下了（封 80 导致 80=000），
 * 代价远大于试验收益；而且该假设可以用只读方式验证，不再需要占用 80。 */
/* r32：写原语自检结果缓存（单字符文件）。
 *   '?' = 已开始但没跑完（挂死过）  '1' = 可用  '0' = 三档全失败
 * 预写 '?' 是关键：即使自检把线程弄死，盘上也留下了痕迹，
 * 下次开机不会重复赌同一件事。删掉即重测。 */
#define AMG_WRITE_RESULT      "/dev_hdd0/cdinfo_write_result.txt"
/* r34：只定位不写。用于把"PRX 枚举(494/495)"与"扫描/写入"分开验证。
 * 存在时 patch 分支只调用 amg_patch_locate() 并落日志，一个字节都不写。 */
#define AMG_PATCH_LOCATE_ONLY "/dev_hdd0/tmp/cdinfo_patch_locate_only"
/* r38：封面独立探针（不插碟、不打补丁也能跑），用来把"网络/DNS/跳转"
 * 与"XMB 的 BIN 取图"两件事分开验证。 */

int amg_flag_exists(const char *path);
int amg_create_flag(const char *path);
int amg_write_flag_char(const char *path, char value);
char amg_read_flag_char(const char *path);

/* 构建缓冲全部静态：监听线程栈只有 64KB，AMG 构建的 arena 峰值可达 256KB */
static unsigned char amg_scratch[AMG_MIN_SCRATCH_SIZE];
static unsigned char amg_body[AMG_RECOMMENDED_BUF_SIZE];
static AmgTrack      amg_tracks[AMG_MAX_TRACKS];

/*
 * 封面链路（AMG_ENABLE_COVER，默认关）：
 * 文字刷新阶段预下载 JPEG 到 cover_buf，XMB 二次 BIN 取图请求到达时
 * 直接裸发图像记录。使用独立小缓冲作图像应答（同一时刻只处理
 * 一个请求，且图像应答在文字应答之后），不额外占 160KB。
 */
#if AMG_ENABLE_COVER
#include "cover_limits.h"
#define AMG_COVER_MAX CDINFO_COVER_CAP
/* 只留 JPEG 缓存；应答头 130 字节按需构建，不再为整张图再开一块缓冲
 * （VSH 的 .bss 预算已被实测卡死过，24KB×2 会吃掉一个瘦身档位）。 */
static unsigned char cover_head[AMG_IMAGE_HEADER_SIZE];
static unsigned char cover_buf[AMG_COVER_MAX];   /* JPEG + 末尾 NUL */
static int           cover_len = 0;              /* JPEG 字节数（不含 NUL） */
static uint32_t      cover_discid = 0;           /* 对应哪张盘（8 位 FreeDB key） */
#endif

/* ------------------------------------------------------------------ */
/* 工具函数                                                              */
/* ------------------------------------------------------------------ */

/* 睡 us 微秒（sys_timer_usleep 是进程级睡眠，不忙等） */
static void amg_sleep_us(uint64_t us) {
    sys_timer_usleep(us);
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

/*
 * r55\uff1a\u4e25\u683c\u5224\u5b9a\uff1a**\u8bf7\u6c42 body \u7684\u7b2c\u4e00\u4e2a\u5b57\u8282\u8d77\u5c31\u662f "BIN "** \u624d\u7b97\u53d6\u56fe\u3002
 *
 * r54 \u5b9e\u6d4b\u94c1\u8bc1\uff1a\u56fa\u4ef6\u7684\u6b63\u5e38 CD \u4fe1\u606f\u67e5\u8be2\u662f
 *   POST /sdkrequest + Content-Type: multipart/form-data
 *   body \u91cc\u7684 name="data" \u90e8\u5206\u5e26 "BIN \x02\x03\xfe\x0b..."\uff08TOC \u67e5\u8be2\u6570\u636e\uff09\uff0c
 *   \u800c\u8fd9\u4e2a "BIN " \u51fa\u73b0\u5728 **body \u7684 +304** \u4f4d\u7f6e\u3002
 * \u65e7\u5224\u5b9a\u7528\u201c\u4efb\u610f\u4f4d\u7f6e\u542b BIN \u5c31\u7b97\u53d6\u56fe\u201d\uff0c\u4e8e\u662f\u628a**\u6587\u5b57\u67e5\u8be2**\u5f53\u6210\u53d6\u56fe\uff0c
 * \u56de\u4e86 JPEG \u7ed9\u4e00\u4e2a\u671f\u5f85 AMG \u6587\u672c\u7684\u8bf7\u6c42 -> XMB \u89e3\u6790\u51fa\u9519 -> \u786c\u4ef6\u5361\u6b7b\u3002
 */
static int amg_body_starts_with_bin(const char *req, int len) {
    int i;
    if (!req || len < 8) return 0;
    for (i = 0; i + 4 <= len; i++) {
        if (req[i] == '\r' && req[i+1] == '\n' &&
            req[i+2] == '\r' && req[i+3] == '\n') {
            int b = i + 4;              /* body \u8d77\u70b9 */
            if (b + 4 > len) return 0;
            return memcmp(req + b, "BIN ", 4) == 0;
        }
    }
    return 0;                           /* \u6ca1\u6709 header \u5206\u9694\u7b26 -> \u4e0d\u662f\u5408\u6cd5\u8bf7\u6c42 */
}


/*
 * 真机实证（2026-12-05 M3 轮）：SO_NBIO 设置返回成功但 recv 依旧永久阻塞
 * （对端已关闭的连接有界循环 50 秒都走不出来）；SO_RCVTIMEO 则被解析成 0。
 * LV2 net 栈的超时机制只有 select() 可靠——读写一律 select 驱动。
 * 返回 >0 就绪、0 超时、<0 出错。
 */
static int amg_wait_io(int fd, int writable, int timeout_us) {
    fd_set set;
    struct timeval tv;

    FD_ZERO(&set);
    FD_SET(fd, &set);
    tv.tv_sec  = timeout_us / 1000000;
    tv.tv_usec = timeout_us % 1000000;
    /* SDK 注释：nfds 接受带 SOCKET_FD_MASK 的 tagged 值（fd+1 直接传） */
    if (writable) return select(fd + 1, NULL, &set, NULL, &tv);
    return select(fd + 1, &set, NULL, NULL, &tv);
}

/* serve 线程监听的 fd（accept loop 里赋值），冷却/drain 共用 */
static int amg_listen_fd = -1;
volatile int amg_stop = 0;



/* 读 /dev_hdd0/cdinfo_stage.txt 的一位数字；读不到就返回 99（完整行为）。
 * 用 raw syscall 801/802/804，不依赖任何日志设施。 */
int amg_read_stage(void)
{
    char buf[8];
    int fd = -1, rc;
    unsigned long done = 0;
    const char *path = "/dev_hdd0/cdinfo_stage.txt";

    rc = sysLv2FsOpen(path, SYS_O_RDONLY, &fd, 0, 0, 0);
    if (rc != 0 || fd < 0) return 99;
    sysLv2FsRead(fd, buf, sizeof buf - 1, &done);
    sysLv2FsClose(fd);
    if (done == 0) return 99;
    buf[done] = 0;
    if (buf[0] >= '1' && buf[0] <= '6') return buf[0] - '0';
    return 99;
}

void amg_close_listener(void)
{
    if (amg_listen_fd >= 0) {
        socketclose(amg_listen_fd);
        amg_listen_fd = -1;
    }
}

/* r16：冷却改分片阻塞 select（r15 真机定案：r14 的 TB 纯忙等饿死 VSH——
 * worker prio=2000 高于多数 VSH 线程，15s 自旋只在 drain 的短暂 syscall
 * 里让出 CPU，VSH 插碟线程断续挣扎推进、插碟窗口不静默：XMB 5s 即卡，
 * 冷却后 mb_http_get 的 flush fsOpen 撞上 VSH 间歇持的 FS 锁而死，
 * 但冷却 begin/done 两轮日志均落盘、竞态理论主体成立）。
 * select(listen, timeout) 睡眠期把 CPU 完整让给 VSH；有 pending 连接
 * 立刻返回并 drain，响应延迟比 100ms 轮询更低。select+fd、drain 均为
 * 每轮 recv/send 实证安全的形态。 */
static void amg_cooldown_us(uint64_t us) {
    uint64_t tb0, tb;

    __asm__ __volatile__("mfspr %0, 268" : "=r"(tb0));
    for (;;) {
        uint64_t left;
        int slice_us;

        __asm__ __volatile__("mfspr %0, 268" : "=r"(tb));
        if (tb - tb0 >= us * 64ULL) break;
        left = us * 64ULL - (tb - tb0);
        slice_us = (left > 6400000ULL) ? 100000 : (int)(left / 64ULL);
        if (amg_listen_fd >= 0) {
            amg_wait_io(amg_listen_fd, 0, slice_us);
            amg_drain_pending();
        }
    }
}

/*
 * 裸发送：只 select+send，绝不 debug_log、绝不碰存储/文件系统。
 * 真机实证（2026-12-06）：VSH 换碟时同步持有存储/FS 锁并发 AMG 请求阻塞等响应；
 * 若我们先 debug_log（sysLv2FsOpen 抢同一把锁）或 toc_read（sys_storage_open），
 * 就与 VSH 互相死锁，整机挂（80/21 全死、ping 仍通）。因此对 sdkrequest 一律
 * 先用本函数把响应裸发出去解除 VSH 阻塞，之后才允许落日志。
 */
static void amg_send_raw(int fd, const void *data, int len) {
    const char *p = (const char *)data;
    int off = 0;
    int spins = 0;

    while (off < len && spins < 200) {
        ssize_t sent;
        int w = amg_wait_io(fd, 1, 100 * 1000);

        if (w < 0) break;
        if (w == 0) { spins++; continue; }

        sent = send(fd, p + off, (size_t)(len - off), 0);
        if (sent > 0) { off += (int)sent; spins = 0; continue; }
        if (sent == 0) break;
        spins++;
    }
}

/* r19 探针：SSL 校验回调全收（等价旧 VERIFY_NONE，元数据只读可接受） */
static int hp_ssl_callback(uint32_t verifyErr, const CellSslCert sslCerts[],
                           int certNum, const char *hostname,
                           CellHttpSslId id, void *userArg) {
    (void)verifyErr; (void)sslCerts; (void)certNum;
    (void)hostname;  (void)id;      (void)userArg;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 响应构建                                                              */
/* ------------------------------------------------------------------ */

/*
 * AMG_LOOKUP_MODE is the on-device query isolation level:
 *   0 = live TOC + MusicBrainz TCP/TLS + AMG response
 *   1 = read/log TOC only, then return empty 200
 *   2 = skip TOC and network, then return empty 200
 *   3 = fixed b40f180d AMG fixture only; no TOC or outbound network
 *
 * Mode 3 is for validating AMG construction/XMB decoding independently from
 * drive access and MusicBrainz transport. It responds with the previous cache
 * first, then builds the fixture after releasing the XMB request lock.
 */

/* 缓存状态。amg_body 缓冲早已 static，这里只加长度/有效性元数据。 */
static int      amg_body_len   = 0;
static CdromToc amg_cached_toc;
static int      amg_have_cache = 0;
static char     amg_head[128];   /* 缓存体的 HTTP 头（手工拼，见 amg_build_head） */

static int amg_toc_same(const CdromToc *a, const CdromToc *b);  /* 定义在观察线程节 */
static void amg_handle_client(int client);

/* 刷新期间状态（第三轮死锁修复用） */
static int amg_in_refresh  = 0;  /* 防 drain 递归触发刷新 */

/*
 * 刷新碟片缓存：读 TOC -> discid/fuzzy 查询串 -> MusicBrainz -> 本项目
 * 逆向出的槽位映射 -> AMG 体（写入 amg_body）。
 * 只允许在裸发响应之后调用（存储锁时序，见上方注释）。
 *
 * 死锁定案（2026-12-06 第三轮）：VSH 收到空 200 后随即再发下一个
 * sdkrequest 并持 FS 锁同步等响应；刷新是多秒长流程，期间任何
 * debug_log 的 sysLv2FsOpen 都与 VSH 互等 → 整机挂（实证：日志停在
 * "querying MB discid"，mb: dns 探针一行未出——死在探针自己的 fsOpen）。
 * 双保险：① 全程 debug_log 走内存缓冲，刷新结束才落盘；② 每个阻塞
 * 步骤前先 amg_drain_pending 把积压连接裸发应答，解除 VSH 持锁。
 */
static void amg_cache_refresh(void) {
    /* static 化（2026-12-06 第七轮，同 musicbrainz.c ssl_context 死因）：
     * worker 栈仅 0x4000，info≈6.9KB + query 1KB 与后续 mb 调用链叠加
     * 逼近上限。本函数只在 worker 单线程里跑，静态化安全。 */
    static CdromToc toc;
    static CDInfo   info;
    AmgAlbum album;
    static char     discid[9];
    static char     mb_discid[29];   /* MusicBrainz 28 字符 DiscID */
    static char     query[1024];
    int      body_len;

    amg_in_refresh = 1;
    debug_buffer_begin();
    amg_drain_pending();

    if (toc_read(&toc) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_cache: toc_read failed (no disc?)");
        goto out;
    }
    if (amg_have_cache && amg_toc_same(&toc, &amg_cached_toc)) {
        debug_log(DEBUG_LEVEL_INFO, "amg_cache: TOC unchanged, cache kept");
        goto out;
    }
    debug_log(DEBUG_LEVEL_INFO, "amg_cache: TOC first=%u last=%u leadout=%u",
              (unsigned)toc.first_track, (unsigned)toc.last_track,
              (unsigned)toc.leadout);

    toc_discid_str(&toc, discid);            /* FreeDB id，仅作缓存 key */
    toc_mb_discid(&toc, mb_discid);          /* MusicBrainz 28 字符 DiscID */
    debug_log(DEBUG_LEVEL_INFO, "amg_cache: MB discid=%s", mb_discid);
    if (toc_format_query(&toc, query, sizeof query) < 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_cache: toc_format_query failed");
        goto out;
    }

    amg_drain_pending();   /* MB 多秒流程前再放一次 VSH */
    debug_log(DEBUG_LEVEL_INFO, "amg_cache: querying MB discid=%s", discid);
    debug_log(DEBUG_LEVEL_INFO, "amg_cache: cooldown 15s begin");
    /* r15（2026-12-06 r14 挂死复盘）：盘上最后一条 = `querying MB`，
     * `cooldown 15s begin` 未出 → r14 死在第二次 flush 的 sysLv2FsOpen：
     * VSH 收到空 200 后再发第二个 sdkrequest 并持 FS 锁同步等响应，
     * 我们的 fsOpen 在等锁，而唯一能解除 VSH 持锁的 drain 还没开始跑
     * （冷却在下一个 flush 之后才进入）。定规：**插碟窗口内只允许一次
     * flush**（r14 实证该位置安全——TOC/querying 两次都落盘了），落盘后
     * 到冷却结束全程保持缓冲模式——drain 里 handle_client 的 debug_log
     * 走内存，窗口内 FS 调用数 = 0。 */
    amg_drain_pending();
    debug_buffer_flush();
    debug_buffer_begin();
    /* r14 统一理论（r15 复盘后仍成立）：不是 syscall 本身坏，而是**插碟
     * 进行中**调 sys_net/被 hook 的 syscall 与 VSH 插碟处理流竞态——同一
     * socket() 开机建 listen 好使（每轮实证），插碟期建客户端就挂（r13）；
     * r9 开机死 cellHttpInit = 与 VSH 启动竞态；r7b/r8 sysGetSystemTime
     * 死 = 与插碟处理竞态。修复：先冷却 15s 让插碟风暴过去，冷却期间每
     * 100ms drain 一次保持 VSH 的后续 sdkrequest 有响应（不持锁）。忙等
     * 用 TB 寄存器（select(0) 无 fd 形态未实证，不用）。 */
    amg_cooldown_us(15000000ULL);
    debug_log(DEBUG_LEVEL_INFO, "amg_cache: cooldown done, querying");
    amg_drain_pending();   /* 先放净积压请求，确认 VSH 不再持锁等响应才 flush */
    debug_buffer_flush();
    debug_buffer_begin();
    if (mb_query(discid, query, &info, mb_discid) != 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_cache: MB query failed for %s", discid);
        goto out;
    }
    debug_log(DEBUG_LEVEL_INFO, "MB query success: %s - %s",
              info.artist, info.album);

    cdinfo_to_amg_album(&info, &album, amg_tracks);
    /* 封面开关不在这里决定：cdinfo_to_amg_album 已按 AMG_SCI_COMPAT 定好
     * （默认 0 = 不发图像引用槽），避免两处真相。 */

#if AMG_ENABLE_COVER
    /*
     * 预下载封面：必须在文字刷新阶段做（此时 drain 保护完备、VSH 已放手），
     * 不能等 BIN 请求到达才下载——那会阻塞 respond-first 时序。
     * 只在 MBID 变化时重下；同盘复用 cover_buf。下载失败不写缓存，
     * 让文字信息照常发布（封面是可选增强，不能拖垮文字链路）。
     */
    if (album.coverRefId > 0) {
        uint32_t id = (uint32_t)strtoul(discid, NULL, 16);
        if (cover_len <= 0 || cover_discid != id) {
            amg_drain_pending();
            debug_log(DEBUG_LEVEL_INFO, "cover: fetching for %s", discid);
            int clen = 0;
            if (mb_fetch_cover(&info, cover_buf, AMG_COVER_MAX - 1, &clen) == 0
                && clen > 0 && clen < AMG_COVER_MAX) {
                cover_buf[clen] = 0;   /* buildAmgImageResponse 要求 jpeg[len]==0 */
                cover_len = clen;
                cover_discid = id;
                debug_log(DEBUG_LEVEL_INFO, "cover: cached %d bytes", clen);
            } else {
                cover_len = 0;         /* 失败不发布，下次刷新重试 */
                debug_log(DEBUG_LEVEL_ERROR,
                          "cover: fetch failed status=0x%x where=%s (no image)",
                          (unsigned)mb_cover_last_status(),
                          mb_cover_last_where());
            }
        }
    }
#endif

    /*
     * r56：默认不发图像引用。album 本身保留 coverRefId（封面该下载还是下载），
     * 只在**构造响应体**时用一份副本把它清零——这样响应体与 r36 逐字节一致，
     * 而封面仍然会被下载到 cover_buf，供后续取图实验使用。
     */
#if AMG_ENABLE_COVER   /* r58：封面引用槽仅封面档位编译 */
    {
        AmgAlbum alb_for_body = album;
        if (!amg_flag_exists(AMG_COVER_REF_FLAG)) {
            alb_for_body.coverRefId = 0;
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_cache: image refs OFF (cover_ref flag absent) - body stays r36-compatible");
        } else {
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_cache: image refs ON (cover_ref flag present) - body will carry refs 10/16/17/24");
        }
        body_len = buildAmgResponse(&alb_for_body, amg_scratch, (int)sizeof amg_scratch,
                                    amg_body, (int)sizeof amg_body);
    }
#endif /* AMG_ENABLE_COVER */
    if (body_len <= 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_cache: AMG build failed (%s)", discid);
        goto out;
    }

    amg_cached_toc = toc;
    amg_body_len   = body_len;
    amg_have_cache = 1;
    debug_log(DEBUG_LEVEL_INFO,
              "amg_cache: ready %s -> %s - %s (%d tracks, %d bytes)",
              discid, info.artist, info.album, info.track_count, body_len);

out:
    amg_drain_pending();
    debug_buffer_flush();
    amg_in_refresh = 0;
}

/*
 * 手工拼 "HTTP/1.0 200 OK ... Content-Length: N\r\n\r\n" 到 amg_head。
 * 绝不用 snprintf：newlib stdio 锁在本类线程上是真机实证死锁
 * （见 amg_dump_request 头注）。返回头长度。
 */
static int amg_build_head(int body_len) {
    static const char pre[]  = "HTTP/1.0 200 OK\r\n"
                               "Content-Type: application/octet-stream\r\n"
                               "Content-Length: ";
    static const char post[] = "\r\n\r\n";
    char digits[12];
    int  n = 0, i = 0, v = body_len;

    memcpy(amg_head, pre, sizeof pre - 1);
    n = (int)sizeof pre - 1;
    if (v <= 0) digits[i++] = '0';   /* 非正长度也要给出一个数字 */
    while (v > 0) { digits[i++] = (char)('0' + v % 10); v /= 10; }
    while (i > 0) amg_head[n++] = digits[--i];
    memcpy(amg_head + n, post, sizeof post - 1);
    n += (int)sizeof post - 1;
    amg_head[n] = '\0';
    return n;
}


/*
 * 诊断用：把收到的请求按可打印形式逐段 dump（40 字节/行，非打印转义）。
 * 真机实证（2026-12-06）：本函数初版用 snprintf 拼行，serve 线程当场卡死、
 * 80/21 全挂（LAN 探测已收到裸发 200，死在发响应之后的第一行 dump）——
 * 与 debug.c 头部记录的同一条教训：VSH 裸线程无 TLS，newlib stdio 锁必死锁。
 * 这里全部手工拼字符，绝不调用任何 stdio 格式化函数。
 */
static void amg_dump_request(const char *buf, int len) {
    static const char hex[] = "0123456789abcdef";
    char line[256];
    int off;

    for (off = 0; off < len; off += 40) {
        int n = len - off;
        int i, w;
        if (off >= 512) {                 /* 只 dump 前 512 字节，防刷屏 */
            debug_log(DEBUG_LEVEL_INFO, "amg_server: req ... (%d bytes total)", len);
            break;
        }
        if (n > 40) n = 40;

        w = 0;
        line[w++] = 'r'; line[w++] = 'e'; line[w++] = 'q';
        line[w++] = ' '; line[w++] = '@';
        line[w++] = (char)('0' + (off / 100) % 10);
        line[w++] = (char)('0' + (off / 10) % 10);
        line[w++] = (char)('0' + off % 10);
        line[w++] = ':';
        for (i = 0; i < n && w < (int)sizeof line - 6; i++) {
            unsigned char c = (unsigned char)buf[off + i];
            if (c >= 0x20 && c < 0x7f && c != '\\') {
                line[w++] = (char)c;
            } else if (c == '\r') {
                line[w++] = '\\'; line[w++] = 'r';
            } else if (c == '\n') {
                line[w++] = '\\'; line[w++] = 'n';
            } else {
                line[w++] = '\\'; line[w++] = 'x';
                line[w++] = hex[c >> 4]; line[w++] = hex[c & 15];
            }
        }
        line[w] = '\0';
        debug_log(DEBUG_LEVEL_INFO, "amg_server: %s", line);
    }
}

static void amg_handle_client(int client) {
    static const char empty_ok[] =
        "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
    /* static（第七轮栈审计）：本函数帧 2544B 是调用链根部，request 占 2KB；
     * 只被 worker 单线程（accept/drain）调用，静态化安全。 */
    static char request[AMG_REQUEST_MAX];
    int  request_len = 0;
    int  is_sdk;
    int  is_bin;
    int  idle;

    /*
     * recv 一律 select 驱动：每 10ms 等一次可读，累计 100 次空闲即放弃
     * （够收完一个回环请求）。对端关闭时 select 判可读、recv 返回 0，
     * 立刻跳出——不再有任何路径能无限阻塞 serve 线程。
     */
    debug_log(DEBUG_LEVEL_INFO, "amg_server: client fd=%d, recv loop begin", client);

    for (idle = 0; idle < 100 && request_len < AMG_REQUEST_MAX; ) {
        ssize_t got;
        int r = amg_wait_io(client, 0, 10 * 1000);

        if (r < 0) break;
        if (r == 0) { idle++; continue; }   /* 超时计入空闲预算 */

        got = recv(client, request + request_len,
                   (size_t)(AMG_REQUEST_MAX - request_len), 0);

        if (got > 0) {
            request_len += (int)got;
            idle = 0;   /* 有数据就重新计时 */
            /* 诊断轮（2026-12-06）：不再提前 break，读完整包（含 body），
             * 才能 dump 出 XMB 携带的碟片信息。靠 idle 预算有界退出。 */
            continue;
        }
        break;   /* got==0 对端关闭；got<0 已判可读仍出错，放弃 */
    }

    /*
     * 真机实证（2026-12-06）：VSH 换碟时同步持有存储/FS 锁并发 AMG 请求、阻塞等
     * 响应。所以必须先用 amg_send_raw 裸发响应（不碰存储/日志）解除 VSH 阻塞，
     * 之后才允许 debug_log / dump——否则 debug_log 的 sysLv2FsOpen 与 VSH 抢同一把
     * 锁直接死锁（80/21 全挂、ping 仍通）。M6 定稿（2026-12-06）：裸发的是
     * **上一轮缓存**的 AMG 体（纯内存，无存储调用），本轮 TOC/MB 刷新放在
     * 响应之后——换碟首请求回空 200，重进音乐列的下一请求回真实数据。
     */
    /*
     * r52：空连接专项记录。
     * 对端连上来一个字节没发就断开，这在本项目里反复出现却从未解释。
     * 如果它来自 127.0.0.1，很可能就是固件的 CDDA 查询——
     * 它连上了但没发请求，那问题就不在“发不发”，而在“为什么不发”。
     */
    if (request_len == 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "!!! EMPTY CONNECT: peer connected then sent 0 bytes (see 'from' line above)");
    }

    is_sdk = amg_contains(request, request_len, "sdkrequest");



    /*
     * BIN 取图请求识别（x3_amgsdk sub_7BB8）：body 以 "BIN " magic 开头，
     * 后跟 52 字节头（+0x2F=图像集ID、+0x31=类型码）。文字请求同为
     * /sdkrequest 但没有 BIN magic——必须在 sdkrequest 之前先判，否则
     * 会被当文字请求发回 AMG 专辑体。
     * 注意：magic 在 HTTP body（头 \r\n\r\n 之后），但直接全串搜 "BIN "
     * 即可，正常文字请求体不含该串（含则误判概率极低）。
     */
#if AMG_ENABLE_COVER
    /*
     * r55：严格化。必须同时满足：
     *   ① 不是 multipart（multipart 就是文字/TOC 查询）
     *   ② body 第一字节就是 "BIN "
     */
    {
        int is_multipart = amg_contains(request, request_len, "multipart/form-data");
        int bin_at_body   = amg_body_starts_with_bin(request, request_len);
        is_bin = is_sdk && !is_multipart && bin_at_body;

        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: req class: sdk=%d multipart=%d bin_at_body0=%d -> %s",
                  is_sdk, is_multipart, bin_at_body,
                  is_bin ? "IMAGE" : (is_sdk ? "TEXT" : "OTHER"));
    }
#else
    is_bin = 0;
    debug_log(DEBUG_LEVEL_INFO, "amg_server: req class: cover disabled -> TEXT/OTHER");
#endif

    if (is_bin) {
        /* 二次取图：有预下载的 JPEG 就裸发图像记录，否则空 200。
         * 绝不在这里下载——下载只在 amg_cache_refresh 的 drain 保护下做。 */
#if AMG_ENABLE_COVER
        /*
         * r54\uff1a\u628a BIN \u53d6\u56fe\u8bf7\u6c42\u7684\u5173\u952e\u5b57\u6bb5\u6253\u51fa\u6765\u3002
         *
         * \u4ece\u9006\u5411 x3_amgsdk sub_7BB8 \u5f97\u77e5\uff1abody \u4ee5 "BIN " magic \u5f00\u5934\uff0c\u540e\u8ddf 52 \u5b57\u8282\u5934\uff0c
         *   +0x2F = \u56fe\u50cf\u69fd ID\uff08\u8981\u54ea\u4e00\u5f20\uff09
         *   +0x31 = \u7c7b\u578b\u7801
         * \u628a\u5b83\u4eec\u6253\u51fa\u6765\uff0c\u5c31\u80fd\u77e5\u9053 XMB \u6709\u6ca1\u6709\u771f\u7684\u6765\u8981\u5c01\u9762\u3001\u8981\u7684\u662f\u54ea\u5f00\u3002
         */
        {
            int boff = -1, i;
            for (i = 0; i + 4 <= request_len; i++) {
                if (memcmp(request + i, "BIN ", 4) == 0) { boff = i; break; }
            }
            if (boff >= 0 && boff + 0x34 <= request_len) {
                const unsigned char *b = (const unsigned char *)request + boff;
                debug_log(DEBUG_LEVEL_INFO,
                          "amg_server: BIN hdr @+%d magic=%02x%02x%02x%02x "
                          "slot(+0x2F)=%02x type(+0x31)=%02x",
                          boff, b[0], b[1], b[2], b[3], b[0x2F], b[0x31]);
                debug_log(DEBUG_LEVEL_INFO,
                          "amg_server: BIN body[00..15]=%02x %02x %02x %02x %02x %02x %02x %02x "
                          "%02x %02x %02x %02x %02x %02x %02x %02x",
                          b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                          b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
            } else {
                debug_log(DEBUG_LEVEL_ERROR,
                          "amg_server: BIN request too short/unparsable (%d bytes, magic@%d)",
                          request_len, boff);
            }
            amg_dump_request(request, request_len);
        }
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: BIN cover available len=%d -> %s",
                  cover_len, (cover_len > 0) ? "send image" : "empty 200");

        if (!amg_flag_exists(AMG_COVER_BIN_FLAG)) {
            /*
             * 安全默认：只记录，不发图。这与一直以来的行为一致（空 200），不会卡死。
             */
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_server: BIN reply suppressed (cover_bin flag absent) - safe mode");
        } else if (cover_len > 0 && cover_len < AMG_COVER_MAX && cover_buf[cover_len] == 0) {
            /* 头 130B 与 JPEG 分两次裸发：不复制整图，也不占用 amg_body。 */
            int total = cover_len + 1;
            int ilen = buildAmgImageHeader(total - 1, cover_head,
                                           (int)sizeof cover_head);
            if (ilen > 0) {
                char head[AMG_HTTP_HEADER_MAX];
                static const char pre[] = "HTTP/1.0 200 OK\r\n"
                    "Content-Type: application/octet-stream\r\n"
                    "Content-Length: ";
                static const char post[] = "\r\n\r\n";
                char digits[12];
                int n = 0, i = 0, v = AMG_IMAGE_HEADER_SIZE + total;
                memcpy(head, pre, sizeof pre - 1);
                n = (int)sizeof pre - 1;
                while (v > 0) { digits[i++] = (char)('0' + v % 10); v /= 10; }
                while (i > 0) head[n++] = digits[--i];
                memcpy(head + n, post, sizeof post - 1);
                n += (int)sizeof post - 1;
                amg_send_raw(client, head, n);
                amg_send_raw(client, cover_head, ilen);
                amg_send_raw(client, cover_buf, total);
            } else {
                amg_send_raw(client, empty_ok, (int)sizeof empty_ok - 1);
            }
        } else
#endif
        {
            amg_send_raw(client, empty_ok, (int)sizeof empty_ok - 1);
        }
    } else if (is_sdk && amg_have_cache) {
        int hlen = amg_build_head(amg_body_len);
        amg_send_raw(client, amg_head, hlen);
        amg_send_raw(client, amg_body, amg_body_len);
    } else {
        amg_send_raw(client, empty_ok, (int)sizeof empty_ok - 1);
    }
    debug_log(DEBUG_LEVEL_INFO, "amg_server: connection, %d bytes, replied-first",
              request_len);

    if (is_bin) {
        /* BIN image: reply already sent; do not trigger a text refresh */
        debug_log(DEBUG_LEVEL_INFO, "amg_server: BIN image request (%d bytes)", request_len);
    } else if (is_sdk) {
        amg_dump_request(request, request_len);
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: sdkrequest (%d bytes) -> %s, refreshing cache",
                  request_len,
                  amg_have_cache ? "cached body" : "empty 200");
        /* only answer during drain; the running refresh advances TOC */
        if (!amg_in_refresh) amg_cache_refresh();
    } else {
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: other request (%d bytes) -> empty 200 (respond-first)",
                  request_len);
    }

    /* 真机实证（2026-12-05 M3 两轮）：
     * - 垃圾响应不是我们的 send 发的：诊断版首连（栈 send）收真空 200，
     *   close 挂死后 app 未 accept 的二连收到指针表垃圾 → 未处理连接的
     *   数据由 sys_net 栈自造。唯一真 bug = close() 挂住调用线程。
     * - SO_LINGER{on,0} 实测无效（b882d106/734432：日志仍停在 close begin，
     *   二连照旧垃圾）——sys_net 多半不支持该选项，挂点在 close 等 net
     *   管理器应答，不在 TCP 挥手本身。
     * 本轮单变量：彻底不调 close——泄漏 client fd 换 serve 线程存活。
     * 测试期每次插碟只有有限几个请求，fd 空间（0x40000000 基址）够用。
     * 判据：二连、三连都收到真空 200 且日志有对应 accepted 行。 */
    /* 收尾：先落一行日志，再 shutdown + socketclose。
     * M3 那次挂死是 newlib close() 的实证，socketclose 是 libnet 原语（上游同款）。
     * 日志写在关闭之前，万一 socketclose 也挂，盘上最后一行就能指认。 */
    debug_log(DEBUG_LEVEL_INFO, "amg_server: client fd=%d closing", client);
    shutdown(client, SHUT_RDWR);
    socketclose(client);
}

/*
 * 排空积压连接：非阻塞轮询 listen fd，有 pending 就 accept +
 * amg_handle_client（裸发空 200/缓存体，解除 VSH 持锁等待）。
 * 只在刷新期间被调用——此时 debug_log 处于缓冲模式，handle_client
 * 全程不碰 FS，不会与 VSH 的存储锁互等。guard 上限防异常循环。
 */
void amg_drain_pending(void) {
    int guard = 0;

    while (guard++ < 8 && amg_listen_fd >= 0 &&
           amg_wait_io(amg_listen_fd, 0, 0) > 0) {
        struct sockaddr_in remote;
        socklen_t remote_len = sizeof remote;
        int client = accept(amg_listen_fd, (struct sockaddr *)&remote, &remote_len);

        if (client < 0) break;
        amg_handle_client(client);
    }
}

/* ------------------------------------------------------------------ */
/* TOC 观察线程（2026-12-06 诊断轮）                                     */
/* ------------------------------------------------------------------ */

/*
 * 真机证据链（2026-12-06）：
 * 1. 三次换碟挂死均为 snprintf 的 newlib stdio 锁死锁（dump 已改手工拼串）；
 * 2. 换碟时 VSH 阻塞等 HTTP 响应且持有存储锁——响应前任何 sysLv2FsOpen /
 *    storage_open 都会陪葬（旧 mode2 轮 debug_log 探针实测挂死）；
 * 3. sdkrequest 里的碟片标识是 32B+16B 单向哈希，反查不了 MusicBrainz，
 *    正式版必须自己读 TOC。
 * 结论：TOC 读取挪到独立观察线程——轮询碟片变化并缓存，serve 线程只从
 * 内存取、裸发。本轮单变量：验证 ATAPI TOC 真机能读通（此前 mode0/1 的
 * "挂"全是 stdio 锁，storage_open 本身从未被证明失败），且换碟时观察
 * 线程不与 VSH 互锁拖死整机。cdinfo_nowatch 存在则跳过整个线程（二分用）。
 */

static int amg_toc_same(const CdromToc *a, const CdromToc *b) {
    int t;

    if (a->first_track != b->first_track ||
        a->last_track != b->last_track ||
        a->leadout != b->leadout) return 0;
    for (t = a->first_track; t <= a->last_track; t++) {
        if (a->tracks[t].offset != b->tracks[t].offset) return 0;
    }
    return 1;
}


/* ------------------------------------------------------------------ */
/* 监听                                                                */
/* ------------------------------------------------------------------ */

/* 开关文件是否存在（0 字节即可）；不存在返回 0。 */
int amg_flag_exists(const char *path) {
    s32 fd = -1;

    if (sysLv2FsOpen(path, SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) return 0;
    sysLv2FsClose(fd);
    return 1;
}

/*
 * 创建一个空标记文件。用于"探测前先落地护栏"——必须在真正的探测动作之前
 * 成功返回，否则调用方应放弃探测（宁可这轮不测，也不能盲跑挂死整机）。
 * 返回 0 成功，-1 失败。
 */
int amg_create_flag(const char *path) {
    s32 fd = -1;

    if (!path) return -1;
    if (sysLv2FsOpen(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC,
                     &fd, 0666, NULL, 0) != 0) return -1;
    sysLv2FsClose(fd);
    return 0;
}


/*
 * r32：写一个单字符标记文件并落盘。用于"自检结果缓存"——
 * 必须在真正动手之前写成功，否则调用方应当放弃，绝不盲跑。
 */
int amg_write_flag_char(const char *path, char value) {
    s32 fd = -1;
    u64 written = 0;

    if (!path) return -1;
    if (sysLv2FsOpen(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC,
                     &fd, 0666, NULL, 0) != 0) return -1;
    sysLv2FsWrite(fd, &value, 1, &written);
    sysLv2FsFsync(fd);
    sysLv2FsClose(fd);
    return (written == 1) ? 0 : -1;
}

/* 读回单字符标记；文件不存在或读失败返回 0。 */
char amg_read_flag_char(const char *path) {
    s32 fd = -1;
    u64 got = 0;
    char c = 0;

    if (!path) return 0;
    if (sysLv2FsOpen(path, SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) return 0;
    sysLv2FsRead(fd, &c, 1, &got);
    sysLv2FsClose(fd);
    return (got == 1) ? c : 0;
}

/*
 * 只绑回环：固件经 127.0.0.1 过来，没有理由接受局域网连接。
 * any=1 时绑 0.0.0.0，仅用于从 PC 直接验证应答链路（/dev_hdd0/cdinfo_lan.txt）。
 */
/*
 * 2026-12-09 实机（r3）：本环境绑 127.0.0.1 稳定返回 EADDRNOTAVAIL，
 * 必须退到 0.0.0.0 才能绑成功。所以 any=0 时先试 loopback，失败再退通配，
 * 并在日志里区分（addr=1 回环 / addr=0 通配）。
 */
static int amg_listen_on(uint16_t port, int any)
{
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
        socketclose(fd);
        return -1;
    }
    if (listen(fd, 4) < 0) {
        socketclose(fd);
        return -1;
    }
    return fd;
}

static int amg_open_listener(uint16_t port, int any)
{
    int fd;

    /*
     * 2026-12-09 实机（r8/r9/r10）：绑 127.0.0.1 成功之后，VSH 会在十几秒内出现
     * XMB 只剩彩带的挂起；而 r2/r3 的探针绑 0.0.0.0:8790 全程没挂过。
     * r11 把这个当成唯一变量：**优先绑 0.0.0.0**，回环只作退路。
     * （AMG 客户端连 127.0.0.1 也能命中 0.0.0.0 的监听口，不影响功能。）
     */
    if (any) {
        fd = amg_listen_on(port, 1);
        if (fd >= 0) debug_log(DEBUG_LEVEL_INFO, "amg_server: bound 0.0.0.0 (lan flag)");
        return fd;
    }
    fd = amg_listen_on(port, 1);
    if (fd >= 0) {
        debug_log(DEBUG_LEVEL_INFO, "amg_server: bound 0.0.0.0 (default for r11 test)");
        return fd;
    }
    fd = amg_listen_on(port, 0);
    if (fd >= 0) debug_log(DEBUG_LEVEL_INFO,
                           "amg_server: any bind failed, fell back to 127.0.0.1");
    return fd;
}

/*
 * r35：把"打一次完整补丁"抽成函数，供开机窗口和 accept 循环里的迟到重试共用。
 *
 * 返回： 1 = 端口与主机名两处都成功（PATCH COMPLETE）
 *        0 = 模块还没加载（AMG_MODULE_NOT_LOADED），值得继续等
 *       -1 = 其它失败（有端口没常量、写入失败等），不再重试
 *
 * 为什么需要"迟到重试"：r34 实测开机时只有 26 个模块、x3_amgsdk 不在其中。
 * 上游 simple-cd-info 用 30 次 × 2s 等它，我们原来只等 4 秒。如果它其实要等到
 * XMB 打开音乐列/插碟时才加载，光加长开机窗口仍然等不到——所以 accept 循环里
 * 也要能继续补。
 */
static int amg_try_full_patch(void)
{
    int port_rc = amg_patch_port(AMG_LISTEN_PORT);
    int host_rc = AMG_MODULE_NOT_LOADED;

    debug_log(DEBUG_LEVEL_INFO, "amg_server: patch_port rc=%d", port_rc);

    if (port_rc == AMG_MODULE_NOT_LOADED || port_rc == AMG_WRITE_FAILED) {
        return 0;   /* 还值得等 */
    }
    if (port_rc < 0) {
        debug_log(DEBUG_LEVEL_ERROR, "amg_server: patch_port hard failure rc=%d", port_rc);
        return -1;
    }

    debug_log(DEBUG_LEVEL_INFO, "amg_server: patch begin (host)");
    host_rc = amg_patch_host();
    debug_log(DEBUG_LEVEL_INFO, "amg_server: patch_host rc=%d", host_rc);

    debug_log(DEBUG_LEVEL_INFO, "amg_server: port patch rc=%d, host rc=%d",
              port_rc, host_rc);
    if (host_rc < 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_server: patch incomplete, lookup may stay on port 80");
        return (host_rc == AMG_MODULE_NOT_LOADED || host_rc == AMG_WRITE_FAILED) ? 0 : -1;
    }

    debug_log(DEBUG_LEVEL_INFO,
              "amg_server: PATCH COMPLETE, firmware now targets 127.0.0.1:%d "
              "(port_sites=%d host_sites=%d)",
              AMG_LISTEN_PORT, port_rc, host_rc);
    return 1;
}

void amg_serve_thread(uint64_t arg) {
    int listen_fd = -1;
    int port_rc = AMG_MODULE_NOT_LOADED;
    int host_rc = AMG_MODULE_NOT_LOADED;
    int can_write;
    int patch_done = 0;      /* r35：补丁是否已完成（供 accept 循环判断要不要迟到重试） */
    int patch_wanted = 0;    /* 本轮是否本就该打补丁（flag 允许且写原语可用） */
    int patch_late_tries = 0;
    int guard_last = -1;

    (void)arg;
    if (!amg_flag_exists(CDINFO_ENABLE_FLAG)) {         /* 总开关缺失：惰性退出 */
        debug_log(DEBUG_LEVEL_INFO, "amg_serve: disabled (no %s)", CDINFO_ENABLE_FLAG);
        return;
    }

    /*
     * 1) 等 XMB 启动稳定后再动任何内存。
     *    真机教训：开机早期调用写入 syscall（尤其是无 PS3MAPI 时的
     *    syscall8）会让整机卡死，所以先把时间窗拉开。
     */
        /* r16：与上游 serveThread 一致——等 XMB 真正就绪（vshmain_EB757101()==0），
         * 最多 60 秒，而不是盲等固定 15 秒。 */
        int ticks = 0;
        debug_log(DEBUG_LEVEL_INFO, "amg_serve: waiting XMB ready (max 60 s)");
        while (!cdinfo_xmb_ready()) {
            sys_timer_usleep(1000 * 1000);
            if (++ticks > 60) break;
        }
        debug_log(DEBUG_LEVEL_INFO, "amg_serve: xmb ready after %d s", ticks);

    /* 2) 写原语自检：只在插件自己的 .text canary 上验证，失败就绝不碰 vsh。
     *    cdinfo_noselftest 用于二分：完全跳过任何 syscall 写。 */
    /* 2026-12-09 实机：写原语自检要发 syscall8 写内存，官方构建下曾让整个 serve 线程
     * 静默消失（r4/r5/r6 三次都是止步于此）。6.1 的目标只是"能监听"，
     * 因此改成 opt-in：只有显式放 /dev_hdd0/tmp/cdinfo_selftest 才执行。 */
    if (!amg_flag_exists("/dev_hdd0/tmp/cdinfo_selftest")) {
        can_write = 0;
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: selftest skipped (opt-in, need /dev_hdd0/tmp/cdinfo_selftest)");
    } else if (!amg_flag_exists(AMG_NOSELFTEST_FLAG)) {
        /*
         * r32：结果持久化 + 预先落笔的一次性护栏。
         *
         * r31 实测：selftest begin 之后 serve 线程静默死亡，整机没挂但线程没了，
         * 而且**它没有护栏**——每次开机都会再试一遍同一件危险事。
         *
         * 改成"先写 '?'，再跑自检，最后覆盖成结果"：
         *   - 自检挂死/线程死 → 盘上留下 '?' → 下次开机直接判定 can_write=0，
         *     不再重复尝试，机器永远能靠重启恢复
         *   - 自检成功 → 写 '1'，后续开机直接复用（省掉重复的风险）
         *   - 自检失败 → 写 '0'，同样不再重试
         * 想重测就删 /dev_hdd0/cdinfo_write_result.txt
         */
        char cached = amg_read_flag_char(AMG_WRITE_RESULT);
        if (cached == '1') {
            can_write = 1;
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_serve: selftest cached result=1 (skip re-run)");
        } else if (cached == '0') {
            can_write = 0;
            debug_log(DEBUG_LEVEL_INFO,
                      "amg_serve: selftest cached result=0 (known unavailable)");
        } else if (cached == '?') {
            can_write = 0;
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_serve: selftest attempted before and did not finish "
                      "(marker '%c') -> assuming no write primitive, not retrying",
                      cached);
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: delete %s to retry", AMG_WRITE_RESULT);
        } else {
            if (amg_write_flag_char(AMG_WRITE_RESULT, '?') != 0) {
                can_write = 0;
                debug_log(DEBUG_LEVEL_ERROR,
                          "amg_serve: cannot write %s, selftest skipped (will not run blind)",
                          AMG_WRITE_RESULT);
            } else {
                debug_log(DEBUG_LEVEL_INFO, "amg_serve: selftest begin");
                can_write = amg_mem_selftest();
                debug_log(DEBUG_LEVEL_INFO, "amg_serve: selftest rc=%d", can_write);
                amg_write_flag_char(AMG_WRITE_RESULT, can_write ? '1' : '0');
                if (!can_write) {
                    debug_log(DEBUG_LEVEL_ERROR,
                              "amg_server: write primitive unavailable, vsh untouched");
                }
            }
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

        debug_log(DEBUG_LEVEL_INFO, "amg_serve: listen begin, retries=%d", AMG_LISTEN_RETRIES);
        for (int retry = 0; retry < AMG_LISTEN_RETRIES; retry++) {
            listen_fd = amg_open_listener(AMG_LISTEN_PORT, any);
            debug_log(DEBUG_LEVEL_INFO, "amg_serve: listen try %d fd=%d", retry, listen_fd);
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
        amg_listen_fd = listen_fd;   /* drain_pending 依赖 */
    }


    /* 4) 自检通过、监听在跑：只有持久 flag /dev_hdd0/cdinfo_patch.txt 存在
     * 才打补丁，默认跳过。安全构建（make ENABLE_SAFE_MODE=1 / 探针 4、5 级）
     * 编译期就钉死为永不打补丁。每步前后落日志：真机若再挂，日志能指认死点。 */
    {
#ifdef PS3DK_SAFE_MODE
        int patch_enabled = 0;
#else
        int patch_enabled = amg_flag_exists(AMG_PATCH_FLAG);
#endif
    if (!can_write) {
        /* 什么都不做：没有可靠写原语时，绝不能动 vsh。
         * r26 起补一行日志：安全模式/自检跳过时此处原本静默，现场看起来
         * 像"卡在监听之后"，掩盖了"补丁本来就被禁用"这一事实。 */
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: patch skipped (no write primitive: selftest opt-in or failed)");
    } else if (listen_fd < 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_server: patch skipped, no listener to answer");
    } else if (!patch_enabled) {
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: patch disabled (no %s)", AMG_PATCH_FLAG);
    } else if (amg_flag_exists(AMG_PATCH_ONCE_FLAG) &&
               amg_read_flag_char(AMG_PATCH_DONE_MARK) == 'D' &&
               !amg_flag_exists(AMG_PATCH_FORCE_FLAG)) {
        /*
         * r31 一次性护栏（只在 cdinfo_patch_once.txt 存在时生效）。
         *
         * 写 vsh 内存是整个项目风险最高的一步：错了会挂整机，而那一挂就
         * 没法 FTP 删 cdinfo_patch.txt，只能进恢复模式救机。
         * 所以带上 once 开关时，先把"已尝试"标记落到持久路径，再动手：
         *   - 补丁挂死 → 断电重启 → 标记还在 → 本次开机直接跳过补丁 → 机器能回来
         *   - 想重试 → 删 cdinfo_patch_done.txt
         * 不带 once 开关时行为不变（每次开机都打补丁，供正式版使用）。
         */
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: patch skipped (once-guard: already attempted, %s)",
                  AMG_PATCH_DONE_MARK);
    } else if (amg_flag_exists(AMG_PATCH_ONCE_FLAG) &&
               amg_write_flag_char(AMG_PATCH_DONE_MARK, 'D') != 0) {
        debug_log(DEBUG_LEVEL_ERROR,
                  "amg_server: patch skipped (cannot write once-guard %s)",
                  AMG_PATCH_DONE_MARK);
    } else if (amg_flag_exists(AMG_PATCH_LOCATE_ONLY)) {
        /*
         * r34：只定位、不写。
         *
         * r33 死在 amg_patch_port 里、连 "x3_amgsdk base=..." 都没打出来，
         * 死点在 find_amg_segment() 的 syscall 494/495（从未在真机验证过的
         * PRX 枚举）。这条分支把"定位"与"扫描/写入"彻底分开：
         * 只调用 amg_patch_locate()，成功与否都只落日志，一个字节都不写。
         */
        uint32_t lbase = 0, lsize = 0;
        int lrc = amg_patch_locate(&lbase, &lsize);
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: locate-only rc=%d base=0x%x size=0x%x (no write performed)",
                  lrc, (unsigned)lbase, (unsigned)lsize);
        if (lrc != 0) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: locate-only failed, module not found or enum unavailable");
        }
    } else {
        debug_log(DEBUG_LEVEL_INFO,
                  "amg_server: patch enabled, once-guard=%s",
                  amg_flag_exists(AMG_PATCH_ONCE_FLAG) ? "armed" : "off");
        /* r36：原写法用了 %.0f，而我们的 debug_log 是自写的迷你格式化器，
         * 不支持 %f —— r35 日志里直接原样打出 "%.0fs"，看着像参数错乱。
         * 改成整数秒，不依赖浮点。 */
        debug_log(DEBUG_LEVEL_INFO, "amg_server: patch window begin (tries=%d, %ds)",
                  AMG_PATCH_TRIES,
                  (int)((AMG_PATCH_TRIES * AMG_RETRY_US) / 1000000ULL));
        patch_wanted = 1;
        for (int retry = 0; retry < AMG_PATCH_TRIES; retry++) {
            int r = amg_try_full_patch();
            if (r == 1) { patch_done = 1; break; }
            if (r < 0) { break; }                 /* 硬失败，不再等 */
            if (retry + 1 < AMG_PATCH_TRIES) {
                debug_log(DEBUG_LEVEL_INFO,
                          "amg_server: module not loaded yet, retry %d/%d",
                          retry + 1, AMG_PATCH_TRIES);
                amg_sleep_us(AMG_RETRY_US);
            }
        }
        if (!patch_done) {
            debug_log(DEBUG_LEVEL_ERROR,
                      "amg_server: patch not applied in boot window; will retry "
                      "in accept loop every 5s (module may load on disc/XMB use)");
        }

        /*
         * r42：补丁成功后把 once 标记从 'D' 改成 'C'。
         * 语义：'D' = 动手了但未知结果（下次跳过，防卡死），
         *       'C' = 已完成（下次照常重打）。
         */
        if (patch_done && amg_flag_exists(AMG_PATCH_ONCE_FLAG)) {
            char mark = amg_read_flag_char(AMG_PATCH_DONE_MARK);
            if (mark == 'D') {
                if (amg_write_flag_char(AMG_PATCH_DONE_MARK, 'C') != 0) {
                    debug_log(DEBUG_LEVEL_ERROR,
                              "amg_server: patch succeeded but cannot clear %s; "
                              "next boot will skip the patch", AMG_PATCH_DONE_MARK);
                }
            }
        }


        port_rc = patch_done ? 1 : AMG_MODULE_NOT_LOADED;
        host_rc = patch_done ? 1 : AMG_MODULE_NOT_LOADED;
    }
    }


    if (listen_fd < 0) {
        /* 不监听时线程无事可做，直接退出（模块仍由 worker 常驻） */
        return;
    }



#if AMG_ENABLE_COVER
#endif /* AMG_ENABLE_COVER */

    /* 5) 常驻 accept：同一时刻只处理一个连接（固件一次只发一个查询） */
    debug_log(DEBUG_LEVEL_INFO, "amg_server: entering accept loop");
    /*
     * 2026-12-09 实机（r8）：进入无超时的阻塞 accept 之后，出现过 XMB 只剩彩带
     * 的 VSH 挂起（r5 同特征）。改为 select 带 1 秒超时驱动 + 每 10 秒心跳日志：
     * 线程每秒必定让出一次，盘上也能看到"还活着"的脉冲，便于把"挂起"与"没请求"分开。
     */
    {
        int idle_ticks = 0;
        for (;;) {
            fd_set rfds;
            struct timeval tv;
            int ready;
            struct sockaddr_in remote;
            socklen_t remote_len = sizeof remote;

            if (amg_stop) {
                debug_log(DEBUG_LEVEL_INFO, "amg_server: stop requested, leaving accept loop");
                return;
            }
            FD_ZERO(&rfds);
            FD_SET(listen_fd, &rfds);
            tv.tv_sec  = 1;
            tv.tv_usec = 0;

            ready = select(listen_fd + 1, &rfds, NULL, NULL, &tv);
            if (ready < 0) {
                debug_log(DEBUG_LEVEL_ERROR, "amg_server: accept select errno=%d",
                          (int)sys_net_errno);
                amg_sleep_us(200 * 1000);
                continue;
            }
            if (ready == 0) {
                idle_ticks++;
                if ((idle_ticks % 10) == 0) {
                    /*
                     * r43：心跳里带上补丁状态。
                     *
                     * r41 现场最难判断的一件事就是"按 △ 的时候补丁还在不在"。
                     * 光有心跳只能证明线程活着；把补丁状态并进来，盘上就能
                     * 直接看到"此刻补丁是否生效"，不用再靠外部工具读内存。
                     */
                    debug_log(DEBUG_LEVEL_INFO,
                              "amg_server: accept heartbeat %d s (patch: %s)",
                              idle_ticks,
                              patch_done ? "applied"
                                         : (patch_wanted ? "pending" : "off"));
                }
                /*
                 * r35：迟到重试。
                 *
                 * r34 实测开机时只有 26 个模块、x3_amgsdk 不在其中。如果它
                 * 其实要等 XMB 打开音乐列/插碟时才被加载，光加长开机窗口
                 * 永远等不到——所以空闲期每 10 秒再看一次：
                 *   - 还没打完补丁才看
                 *   - 一旦成功就永久停止（patch_done）
                 *   - 只在 idle 分支做，不阻塞请求处理
                 */
                if (patch_wanted && !patch_done && can_write &&
                    patch_late_tries < AMG_PATCH_LATE_TRIES &&
                    (idle_ticks % 10) == 0) {
                    int r;
                    patch_late_tries++;
                    debug_log(DEBUG_LEVEL_INFO,
                              "amg_server: late patch attempt %d (idle %ds)",
                              patch_late_tries, idle_ticks);
                    r = amg_try_full_patch();
                    if (r == 1) {
                        patch_done = 1;
                        debug_log(DEBUG_LEVEL_INFO,
                                  "amg_server: late patch succeeded after %d tries",
                                  patch_late_tries);
                    } else if (r < 0) {
                        debug_log(DEBUG_LEVEL_ERROR,
                                  "amg_server: late patch hard failure, giving up");
                        patch_late_tries = AMG_PATCH_LATE_TRIES;
                    }
                }
                /*
                 * r43：补丁持久化守护。
                 *
                 * r36 现场记录 x3_amgsdk 段 0 基址 = 0x17d0000；
                 * r41 用 PS3MAPI 直读到的补丁点在 0x17e1114 —— 高了 0x10000。
                 * 说明这个模块**每次加载拿到的地址不一样**，而且会话中途可能被
                 * 卸载重载（clearcache / 换碟 / XMB 内部回收都可能触发）。
                 *
                 * 我们的补丁写在"当时那个地址"上：模块一旦被重载，补丁就落在
                 * 旧地址，新副本又是原始值 —— 固件照旧连 dmr.allmusic.com:80，
                 * XMB 按 △ 也不会连到我们。这能完整解释"补丁直读在位、却零请求"
                 * 这种矛盾现场。
                 *
                 * 所以打完补丁后每 10 秒复查一次。amg_patch_port / amg_patch_host
                 * 都是幂等的（已经是目标值就跳过、不重复写），复查本身没有副作用；
                 * 只有真的被回滚了才会重新写，并落一行醒目日志。
                 */
                if (patch_wanted && patch_done && can_write &&
                    (idle_ticks % 10) == 0) {
                    uint32_t pbase = 0;
                    int pok = 0, hok = 0;
                    int st = amg_patch_state(AMG_LISTEN_PORT, &pbase, &pok, &hok);

                    if (st == 1) {
                        if (guard_last != 1) {
                            debug_log(DEBUG_LEVEL_INFO,
                                      "amg_server: patch verified base=0x%x "
                                      "(port ok, host ok) at idle %ds",
                                      (unsigned)pbase, idle_ticks);
                            guard_last = 1;
                        }
                    } else if (st == AMG_MODULE_NOT_LOADED) {
                        debug_log(DEBUG_LEVEL_ERROR,
                                  "amg_server: module GONE at idle %ds - "
                                  "x3_amgsdk unloaded; will re-patch when reloaded",
                                  idle_ticks);
                        guard_last = 0;
                        patch_done = 0;
                        patch_late_tries = 0;
                    } else {
                        debug_log(DEBUG_LEVEL_ERROR,
                                  "amg_server: PATCH LOST at idle %ds "
                                  "(base=0x%x port_ok=%d host_ok=%d) - re-applying",
                                  idle_ticks, (unsigned)pbase, pok, hok);
                        guard_last = 0;
                        patch_done = 0;
                        patch_late_tries = 0;
                    }
                }
                /*
                 * r43：现场手动重打。放 /dev_hdd0/cdinfo_patch_now.txt，
                 * 下一次空闲检查立刻定位并重打一遍，日志给出结果。
                 * 用途：按 △ 之前把补丁“新鲜度”拉到最高——如果 x3_amgsdk 是
                 * 按需加载、地址每次都不同，这一下能把最近的实例补上，
                 * 也顺带验证“模块到底有没有被重载”。
                 */
                if (can_write && (idle_ticks % 5) == 0 &&
                    amg_flag_exists(AMG_PATCH_NOW_FLAG)) {
                    int pr = amg_try_full_patch();
                    debug_log(DEBUG_LEVEL_INFO,
                              "amg_server: manual patch-now rc=%d (idle %ds)",
                              pr, idle_ticks);
                    if (pr == 1) patch_done = 1;
                }
                continue;
            }
            {
                int client = accept(listen_fd, (struct sockaddr *)&remote, &remote_len);
                if (client < 0) {
                    debug_log(DEBUG_LEVEL_ERROR, "amg_server: accept errno=%d",
                              (int)sys_net_errno);
                    amg_sleep_us(100 * 1000);
                    continue;
                }
                /*
                 * r52：记下对端地址。
                 * 之前只记 fd，而每轮都会出现“空连接”（连上了但 0 字节），
                 * 分不清是 PC 探活还是**固件自己连上来又不说话**。
                 * 如果来自 127.0.0.1，那就是固件，整个问题性质就变了。
                 */
                {
                    const unsigned char *ra =
                        (const unsigned char *)&remote.sin_addr.s_addr;
                    unsigned rport = (unsigned)((remote.sin_port >> 8) & 0xFF) |
                                     (unsigned)((remote.sin_port & 0xFF) << 8);
                    debug_log(DEBUG_LEVEL_INFO,
                              "amg_server: accepted client fd=%d from %u.%u.%u.%u:%u",
                              client, ra[0], ra[1], ra[2], ra[3], rport);
                }
                amg_handle_client(client);
            }
        }
    }
}

/*
 * amg_server_start 已删除（2026-12-06）。真机全部开机历史实证：worker
 * （由 sys_ppu_thread_create 创建）再调 sys_ppu_thread_create 永不返回，
 * 无论 flags=JOINABLE 还是 0（serve 线程本身都正常跑到了 accept loop）。
 * 线程创建移到 main.c 的 module_start——loader 裸线程建 worker 能返回，
 * 是当前唯一被证明可用的创建上下文。
 */
